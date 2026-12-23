#include "updates.hpp"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <unistd.h>
#include "app.hpp"
#include "control.hpp"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.hpp"
#include "psa/crypto.h"
#include "storage.hpp"
#include "zip.hpp"

static const char *TAG = "update";

// The v3 units ask GitHub for the "latest" release and share this repository.
// v4 looks through the list instead, and only at tags and files of its own.
static const char *const RELEASES = "https://api.github.com/repos/JorgeS15/AquaSensys/releases?per_page=15";
static const char *const TAG_PREFIX = "v4.";
static const char *const FIRMWARE_PREFIX = "aquasensys-v4-m-";
static const char *const UI_ASSET = "sd-assets-v4.zip";
static const char *const UI_ZIP = SD_ROOT "/update-ui.zip";
static const char *const PROJECT = "aquasensys-m";

static constexpr uint32_t kFirstCheckMs = 2 * 60 * 1000;
static constexpr uint32_t kRetryMs = 60 * 60 * 1000;
static constexpr uint32_t kUiSyncDelayMs = 30 * 1000;
static constexpr uint32_t kConfirmMs = 30 * 1000;
static constexpr uint32_t kRollbackMs = 10 * 60 * 1000;
static constexpr uint32_t kMinHeap = 60000;     // TLS needs about 45 KB
static constexpr int kNetTimeoutMs = 30000;

enum class Phase { Idle, Checking, DownloadingUi, Installing, ApplyingUi, Rebooting };
struct Release {
    std::string version, tag, page;
    std::string fw_url, fw_sha, ui_url, ui_sha;
    uint32_t fw_size = 0, ui_size = 0;
};

static std::mutex lock;             // guards the next four
static Release latest;
static bool have_latest;
static std::string last_error, ui_version;

static std::atomic<Phase> phase{Phase::Idle};
static std::atomic<int> progress{-1};
static std::atomic<bool> check_requested{false}, install_requested{false}, changed{false};
static std::atomic<bool> checked_once{false}, check_failed{false}, writing{false};
static std::atomic<uint32_t> last_check{0};
static bool on_trial, rolled_back;

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

// To the serial port and to update.log on the card, readable after a restart
static void note(const char *fmt, ...)
{
    char text[200], line[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    ESP_LOGI(TAG, "%s", text);
    snprintf(line, sizeof line, "[%lu s, %lu KB free] %s", (unsigned long)app_uptime_s(),
             (unsigned long)(esp_get_free_heap_size() / 1024), text);
    storage_append("update.log", line);
}

static void set_phase(Phase p, int pct = -1)
{
    phase = p;
    progress = pct;
    changed = true;
}
static void set_error(const std::string &e)
{
    {
        std::lock_guard<std::mutex> g(lock);
        last_error = e;
    }
    if (!e.empty()) note("%s", e.c_str());
    changed = true;
}

static bool parse_version(const std::string &s, int v[3])
{
    return sscanf(s.c_str() + (s[0] == 'v'), "%d.%d.%d", &v[0], &v[1], &v[2]) == 3;
}
static bool newer(const std::string &a, const std::string &b)
{
    int x[3], y[3];
    return parse_version(a, x) && parse_version(b, y) && std::lexicographical_compare(y, y + 3, x, x + 3);
}

// ---- Writing a firmware image --------------------------------------------------
std::string FirmwareWriter::begin(uint32_t size)
{
    if (writing.exchange(true)) return "an update is already running";
    open_ = true;
    if (on_trial) return "this firmware is still on trial; try again in a minute";
    slot_ = esp_ota_get_next_update_partition(nullptr);
    if (!slot_ || size > slot_->size) return "the file is larger than the space for the firmware";
    // The flash can't be written while the pump needs the processor
    holding_ = true;
    if (!control_hold(true)) return "the pump did not stop";
    const esp_err_t e = esp_ota_begin(slot_, OTA_WITH_SEQUENTIAL_WRITES, &handle_);
    if (e != ESP_OK) { handle_ = 0; return std::string("the flash can't be written: ") + esp_err_to_name(e); }
    return "";
}

// The description every ESP-IDF firmware carries, right after the first headers
std::string FirmwareWriter::check_header()
{
    esp_app_desc_t d;
    memcpy(&d, head_.data() + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof d);
    if ((uint8_t)head_[0] != ESP_IMAGE_HEADER_MAGIC || d.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(d.project_name, PROJECT, sizeof d.project_name) != 0)
        return "this is not a firmware for the AquaSensys v4 Monitor Board";
    note("Receiving firmware %.31s", d.version);
    return "";
}

std::string FirmwareWriter::write(const uint8_t *data, size_t len)
{
    if (!handle_) return "not started";
    if (!checked_) {
        constexpr size_t need = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);
        const size_t n = std::min(len, need - head_.size());
        head_.append((const char *)data, n);
        data += n;
        len -= n;
        if (head_.size() < need) return "";
        const std::string e = check_header();
        if (!e.empty()) return e;
        checked_ = true;
        if (esp_ota_write(handle_, head_.data(), head_.size()) != ESP_OK) return "writing the flash failed";
    }
    return !len || esp_ota_write(handle_, data, len) == ESP_OK ? "" : "writing the flash failed";
}

std::string FirmwareWriter::finish()
{
    if (!checked_) return "the file is too short";
    esp_err_t e = esp_ota_end(handle_);
    handle_ = 0;
    if (e == ESP_OK) e = esp_ota_set_boot_partition(slot_);
    if (e != ESP_OK) return std::string("the firmware was not accepted: ") + esp_err_to_name(e);
    holding_ = false;               // the pump stays off until the restart
    abort();
    return "";
}

void FirmwareWriter::abort()
{
    if (handle_) esp_ota_abort(handle_);
    handle_ = 0;
    if (holding_) control_hold(false);
    holding_ = false;
    if (open_) writing = false;
    open_ = false;
}

std::string updates_from_card()
{
    FILE *f = fopen(SD_ROOT "/update.bin", "rb");
    if (!f) return "there is no update.bin on the card";
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    rewind(f);
    FirmwareWriter w;
    std::string e = w.begin((uint32_t)size);
    std::unique_ptr<uint8_t[]> buf(new uint8_t[2048]);
    for (size_t n; e.empty() && (n = fread(buf.get(), 1, 2048, f)) > 0;) e = w.write(buf.get(), n);
    fclose(f);
    if (e.empty()) e = w.finish();
    if (e.empty()) {
        storage_replace(SD_ROOT "/update.bin", SD_ROOT "/update.done");     // not again at the next start
        note("Firmware installed from the card");
    }
    return e;
}

// ---- GitHub ----------------------------------------------------------------------
class Download {
public:
    std::string open(const std::string &url, const char *accept)
    {
        esp_http_client_config_t c = {};
        c.url = url.c_str();
        c.crt_bundle_attach = esp_crt_bundle_attach;
        c.timeout_ms = kNetTimeoutMs;
        c.buffer_size = 4096;           // GitHub redirects to very long addresses
        c.buffer_size_tx = 4096;
        c.user_agent = "AquaSensys";
        client_ = esp_http_client_init(&c);
        if (!client_) return "not enough memory";
        esp_http_client_set_header(client_, "Accept", accept);
        for (int hop = 0; hop < 5; hop++) {
            const esp_err_t e = esp_http_client_open(client_, 0);
            if (e != ESP_OK) return std::string("GitHub can't be reached: ") + esp_err_to_name(e);
            length_ = esp_http_client_fetch_headers(client_);
            const int code = esp_http_client_get_status_code(client_);
            if (code == 200) return "";
            if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
                esp_http_client_set_redirection(client_);
                esp_http_client_close(client_);
                continue;
            }
            if (code == 403 || code == 429) return "GitHub's request limit was reached; it will try again later";
            return "GitHub answered " + std::to_string(code);
        }
        return "too many redirections";
    }
    ~Download() { if (client_) esp_http_client_cleanup(client_); }
    int64_t length() const { return length_; }
    int receive(uint8_t *b, int n) { return esp_http_client_read(client_, (char *)b, n); }

    // For ArduinoJson
    int read()
    {
        if (at_ >= have_) {
            have_ = receive(buf_, sizeof buf_);
            at_ = 0;
            if (have_ <= 0) { have_ = 0; return -1; }
        }
        return buf_[at_++];
    }
    size_t readBytes(char *out, size_t n)
    {
        size_t i = 0;
        for (int c; i < n && (c = read()) >= 0;) out[i++] = (char)c;
        return i;
    }

private:
    esp_http_client_handle_t client_ = nullptr;
    int64_t length_ = 0;
    uint8_t buf_[512];
    int at_ = 0, have_ = 0;
};

// The newest v4 release, or with a version the release of exactly that one
static std::string find_release(Release &out, const char *version = nullptr)
{
    if (esp_get_free_heap_size() < kMinHeap) return "not enough free memory now";
    auto d = std::make_unique<Download>();
    const std::string e = d->open(RELEASES, "application/vnd.github+json");
    if (!e.empty()) return e;

    JsonDocument filter, doc;
    JsonObject f = filter.add<JsonObject>();
    f["tag_name"] = f["html_url"] = f["draft"] = true;
    JsonObject a = f["assets"].add<JsonObject>();
    a["name"] = a["browser_download_url"] = a["size"] = a["digest"] = true;
    if (deserializeJson(doc, *d, DeserializationOption::Filter(filter)) != DeserializationError::Ok)
        return "GitHub's answer can't be read";

    out = Release();
    for (JsonObjectConst r : doc.as<JsonArrayConst>()) {
        const std::string tag = r["tag_name"] | "";
        int v[3];
        if (tag.rfind(TAG_PREFIX, 0) != 0 || r["draft"].as<bool>() || !parse_version(tag, v)) continue;
        Release c;
        c.tag = tag;
        c.version = std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]);
        c.page = r["html_url"] | "";
        for (JsonObjectConst x : r["assets"].as<JsonArrayConst>()) {
            const std::string name = x["name"] | "", digest = x["digest"] | "";
            const std::string sha = digest.rfind("sha256:", 0) == 0 ? digest.substr(7) : "";
            if (name.rfind(FIRMWARE_PREFIX, 0) == 0 && name.size() > 4 && name.substr(name.size() - 4) == ".bin") {
                c.fw_url = x["browser_download_url"] | "";
                c.fw_size = x["size"] | 0u;
                c.fw_sha = sha;
            } else if (name == UI_ASSET) {
                c.ui_url = x["browser_download_url"] | "";
                c.ui_size = x["size"] | 0u;
                c.ui_sha = sha;
            }
        }
        if (c.fw_url.empty()) continue;
        if (version ? c.version == version : (out.tag.empty() || newer(c.version, out.version))) out = c;
    }
    return "";
}

using Sink = std::function<std::string(const uint8_t *, size_t)>;
static std::string download(const char *what, const std::string &url, uint32_t size, const std::string &sha, const Sink &sink)
{
    auto d = std::make_unique<Download>();
    std::string e = d->open(url, "application/octet-stream");
    if (!e.empty()) return e;
    std::unique_ptr<uint8_t[]> buf(new uint8_t[2048]);
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    psa_hash_setup(&hash, PSA_ALG_SHA_256);
    uint32_t got = 0;
    while (e.empty()) {
        const int n = d->receive(buf.get(), 2048);
        if (n <= 0) break;
        psa_hash_update(&hash, buf.get(), (size_t)n);
        got += (uint32_t)n;
        if (got > size) { e = std::string(what) + " is larger than announced"; break; }
        e = sink(buf.get(), (size_t)n);
        const int pct = (int)((uint64_t)got * 100 / size);
        if (pct / 5 != progress / 5) changed = true;
        progress = pct;
    }
    uint8_t digest[32];
    size_t digest_len = 0;
    psa_hash_finish(&hash, digest, sizeof digest, &digest_len);
    psa_hash_abort(&hash);
    if (!e.empty()) return e;
    if (got != size) return std::string(what) + ": the download was cut short";
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    // GitHub states it for every file; without it there is nothing to trust
    if (sha != hex) return std::string(what) + ": the download is damaged";
    note("%s: %lu bytes, checked", what, (unsigned long)got);
    return "";
}

static std::string download_ui(const Release &r)
{
    set_phase(Phase::DownloadingUi, 0);
    FILE *f = fopen(UI_ZIP, "wb");
    if (!f) return "the microSD card can't be written";
    std::string e = download("Web UI", r.ui_url, r.ui_size, r.ui_sha, [&](const uint8_t *d, size_t n) {
        return fwrite(d, 1, n, f) == n ? std::string() : std::string("the microSD card can't be written");
    });
    if (fclose(f) != 0 && e.empty()) e = "the microSD card can't be written";
    if (!e.empty()) unlink(UI_ZIP);
    return e;
}

static void read_ui_version()
{
    std::string v = storage_read("ui_version.txt", 32);
    while (!v.empty() && isspace((unsigned char)v.back())) v.pop_back();
    std::lock_guard<std::mutex> g(lock);
    ui_version = v;
}

static std::string apply_ui()
{
    set_phase(Phase::ApplyingUi);
    std::vector<std::string> files;
    const std::string e = zip_install(UI_ZIP, files);
    unlink(UI_ZIP);
    read_ui_version();
    note(e.empty() ? "Web UI replaced, %u files" : "Web UI not replaced (%u files)", (unsigned)files.size());
    return e;
}

static void run_check()
{
    set_phase(Phase::Checking);
    Release r;
    const std::string e = find_release(r);
    last_check = now_ms();
    checked_once = true;
    check_failed = !e.empty();
    if (e.empty()) {
        std::lock_guard<std::mutex> g(lock);
        latest = r;
        have_latest = !r.tag.empty();
    }
    set_error(e);
    set_phase(Phase::Idle);
}

static std::string install(const Release &r)
{
    if (!r.ui_url.empty()) {
        const std::string e = download_ui(r);
        if (!e.empty()) return e;
    }
    set_phase(Phase::Installing, 0);
    {
        FirmwareWriter w;
        std::string e = w.begin(r.fw_size);
        if (e.empty()) e = download("Firmware", r.fw_url, r.fw_size, r.fw_sha,
                                    [&](const uint8_t *d, size_t n) { return w.write(d, n); });
        if (e.empty()) e = w.finish();
        if (!e.empty()) {
            unlink(UI_ZIP);
            return e;
        }
    }
    // The new firmware fetches its pages again if this fails
    if (!r.ui_url.empty()) apply_ui();
    return "";
}

static void run_install()
{
    Release r;
    {
        std::lock_guard<std::mutex> g(lock);
        r = latest;
    }
    note("Installing %s", r.tag.c_str());
    set_error("");
    const std::string e = install(r);
    if (!e.empty()) {
        set_error(e);
        set_phase(Phase::Idle);
        return;
    }
    note("%s installed, restarting", r.tag.c_str());
    set_phase(Phase::Rebooting);
    app_restart();
}

// Pages of another version on the card: fetch the ones this firmware came with.
// Returns false to try again later.
static bool sync_ui()
{
    Release r;
    std::string e = find_release(r, app_version());
    if (e.empty() && (r.tag.empty() || r.ui_url.empty())) {
        note("No web UI published for %s; left as it is", app_version());
        return true;
    }
    if (e.empty()) e = download_ui(r);
    if (e.empty()) e = apply_ui();
    set_phase(Phase::Idle);
    if (!e.empty()) set_error("The web UI was not updated: " + e);
    return e.empty();
}

// A new firmware is kept once it has shown that it can be reached; else the
// bootloader goes back to the one before
static void trial()
{
    if (!on_trial) return;
    const NetState n = net_state();
    if (net_connected_for_ms() >= kConfirmMs || (n.ap && now_ms() >= kConfirmMs)) {
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) note("Firmware %s confirmed", app_version());
        on_trial = false;
        changed = true;
    } else if (now_ms() >= kRollbackMs) {
        note("No Wi-Fi 10 minutes after an update: going back to the previous firmware");
        control_hold(true);
        esp_ota_mark_app_invalid_rollback_and_reboot();
        control_hold(false);        // there was nothing to go back to
        on_trial = false;
    }
}

static void task(void *)
{
    bool ui_wrong;
    {
        std::lock_guard<std::mutex> g(lock);
        ui_wrong = app_build() != 0 && ui_version != app_version() && storage_info().mounted;
    }
    uint32_t ui_tried = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (phase == Phase::Rebooting) continue;
        trial();
        if (!net_connected() || writing) continue;
        if (install_requested.exchange(false)) { run_install(); continue; }
        if (ui_wrong && net_connected_for_ms() > kUiSyncDelayMs && (!ui_tried || now_ms() - ui_tried > kRetryMs)) {
            ui_tried = now_ms();
            ui_wrong = !sync_ui();
            continue;
        }
        const int hours = config_get().update_check_hours;
        bool due = check_requested.exchange(false);
        if (!due && hours > 0) {
            uint32_t every = (uint32_t)hours * 3600000u;
            if (check_failed) every = std::min(every, kRetryMs);
            due = checked_once ? now_ms() - last_check >= every : net_connected_for_ms() > kFirstCheckMs;
        }
        if (due) run_check();
    }
}

void updates_begin()
{
    psa_crypto_init();
    esp_ota_img_states_t st;
    on_trial = esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
    rolled_back = esp_ota_get_last_invalid_partition() != nullptr;
    if (storage_read("update.log", 100000).empty() && storage_exists("update.log"))
        storage_replace(SD_ROOT "/update.log", SD_ROOT "/update.old.log");
    note("Started %s (build %d), reset reason: %s%s", app_version(), app_build(), app_reset_reason(),
         on_trial ? ", new firmware on trial" : rolled_back ? ", an update was undone" : "");
    read_ui_version();
    xTaskCreatePinnedToCore(task, "updates", 12288, nullptr, 2, nullptr, 0);
}

bool updates_busy() { return phase != Phase::Idle || install_requested || writing; }
void updates_request_check() { check_requested = true; }

bool updates_request_install(std::string &why)
{
    std::lock_guard<std::mutex> g(lock);
    if (phase != Phase::Idle || install_requested || writing) why = "An update is already running";
    else if (on_trial) why = "This firmware is still on trial; try again in a minute";
    else if (!net_connected()) why = "No internet connection";
    else if (!have_latest || !newer(latest.version, app_version())) why = "No newer version known; check for updates first";
    else {
        install_requested = true;
        changed = true;
        return true;
    }
    return false;
}

static const char *phase_name(Phase p)
{
    switch (p) {
    case Phase::Checking:      return "checking";
    case Phase::DownloadingUi: return "downloading_ui";
    case Phase::Installing:    return "installing";
    case Phase::ApplyingUi:    return "applying_ui";
    case Phase::Rebooting:     return "rebooting";
    default:                   return "idle";
    }
}

void updates_status(JsonDocument &d)
{
    const Phase p = install_requested && phase == Phase::Idle ? Phase::DownloadingUi : phase.load();
    d["current"] = app_version();
    d["build"] = app_build();
    d["state"] = phase_name(p);
    d["progress"] = nullptr;
    if (progress >= 0 && p != Phase::Idle) d["progress"] = progress.load();
    d["check_hours"] = config_get().update_check_hours;
    d["checked_ago_s"] = nullptr;
    if (checked_once) d["checked_ago_s"] = (now_ms() - last_check) / 1000;
    std::lock_guard<std::mutex> g(lock);
    d["latest"] = nullptr;
    d["available"] = false;
    d["usb_flash_required"] = false;
    if (have_latest) {
        d["latest"] = latest.version;
        d["tag"] = latest.tag;
        d["release_url"] = latest.page;
        d["firmware_size"] = latest.fw_size;
        d["available"] = newer(latest.version, app_version());
    }
    d["error"] = nullptr;
    if (!last_error.empty()) d["error"] = last_error;
    d["rolled_back"] = rolled_back;
    d["on_trial"] = on_trial;
    d["ui_version"] = nullptr;
    if (!ui_version.empty()) d["ui_version"] = ui_version;
}

void updates_mqtt(JsonDocument &d)
{
    const Phase p = phase;
    const bool installing = install_requested || (p != Phase::Idle && p != Phase::Checking);
    std::lock_guard<std::mutex> g(lock);
    d["installed_version"] = app_version();
    d["latest_version"] = have_latest ? latest.version : std::string(app_version());
    d["title"] = "AquaSensys firmware";
    if (have_latest) d["release_url"] = latest.page;
    d["in_progress"] = installing;
    d["update_percentage"] = nullptr;
    if (installing && progress >= 0) d["update_percentage"] = progress.load();
}

bool updates_take_changed() { return changed.exchange(false); }
