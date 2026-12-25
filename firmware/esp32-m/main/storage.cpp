#include "storage.hpp"

#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include "board.hpp"
#include "control.hpp"
#include "driver/sdspi_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

static const char *TAG = "storage";
static SdInfo sd;

static std::mutex config_lock;      // guards the three below
static Config current;
static bool usable;
static const char *problem = "not loaded yet";
static std::mutex write_lock;       // one writer of config.json and small files at a time

void storage_begin()
{
    spi_bus_config_t bus = {};
    bus.mosi_io_num = PIN_MOSI;
    bus.miso_io_num = PIN_MISO;
    bus.sclk_io_num = PIN_SCK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 4096;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI_BUS, &bus, SPI_DMA_CH_AUTO));

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI_BUS;
    host.max_freq_khz = 10000;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SPI_BUS;
    slot.gpio_cs = PIN_SD_CS;
    esp_vfs_fat_mount_config_t mount = {};
    mount.format_if_mount_failed = false;       // never: it may hold someone's settings
    mount.max_files = 8;
    sdmmc_card_t *card = nullptr;
    const esp_err_t e = esp_vfs_fat_sdspi_mount(SD_ROOT, &host, &slot, &mount, &card);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "no usable card: %s", esp_err_to_name(e));
        return;
    }
    sd.mounted = true;
    sd.bytes = (uint64_t)card->csd.capacity * card->csd.sector_size;
    sd.type = card->is_mmc ? "MMC" : (card->ocr & (1u << 30)) ? "SDHC" : "SD";
    ESP_LOGI(TAG, "%s card, %llu MB", sd.type, (unsigned long long)(sd.bytes >> 20));
}

const SdInfo &storage_info() { return sd; }

bool storage_path(const std::string &raw, std::string &path)
{
    std::string name = raw;
    while (!name.empty() && name[0] == '/') name.erase(0, 1);
    if (name.empty() || name.size() > 100 || name[0] == '.') return false;
    for (char ch : name)
        if ((unsigned char)ch < 32 || strchr("/\\:*?\"<>|", ch)) return false;
    path = std::string(SD_ROOT "/") + name;
    return true;
}

static std::string full(const char *name) { return std::string(SD_ROOT "/") + name; }

bool storage_exists(const char *name)
{
    struct stat st;
    return sd.mounted && stat(full(name).c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string storage_read(const char *name, size_t max)
{
    std::string out;
    FILE *f = sd.mounted ? fopen(full(name).c_str(), "rb") : nullptr;
    if (!f) return out;
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        out.append(buf, n);
        if (out.size() > max) { out.clear(); break; }
    }
    fclose(f);
    return out;
}

bool storage_replace(const std::string &from, const std::string &to)
{
    unlink(to.c_str());             // FAT can't rename over a file
    return rename(from.c_str(), to.c_str()) == 0;
}

bool storage_write(const char *name, const std::string &data)
{
    if (!sd.mounted) return false;
    std::lock_guard<std::mutex> g(write_lock);
    const std::string path = full(name), tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    ok = fflush(f) == 0 && fsync(fileno(f)) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    if (ok) ok = storage_replace(tmp, path);
    if (!ok) ESP_LOGE(TAG, "could not write %s", name);
    return ok;
}

void storage_append(const char *name, const std::string &line, const char *header)
{
    if (!sd.mounted) return;
    std::lock_guard<std::mutex> g(write_lock);
    FILE *f = fopen(full(name).c_str(), "ab");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    if (header && ftell(f) == 0) fprintf(f, "%s\n", header);
    fprintf(f, "%s\n", line.c_str());
    fclose(f);
}

std::vector<SdFile> storage_list()
{
    std::vector<SdFile> out;
    DIR *dir = sd.mounted ? opendir(SD_ROOT) : nullptr;
    if (!dir) return out;
    while (dirent *e = readdir(dir)) {
        struct stat st;
        if (e->d_type != DT_DIR && stat(full(e->d_name).c_str(), &st) == 0) out.push_back({ e->d_name, (long)st.st_size });
    }
    closedir(dir);
    return out;
}

// ---- Configuration -----------------------------------------------------------
Config config_get()
{
    std::lock_guard<std::mutex> g(config_lock);
    return current;
}
bool config_usable()
{
    std::lock_guard<std::mutex> g(config_lock);
    return usable;
}
const char *config_problem()
{
    std::lock_guard<std::mutex> g(config_lock);
    return usable ? "" : problem;
}

static void set_current(const Config &c, bool ok, const char *why)
{
    std::lock_guard<std::mutex> g(config_lock);
    current = c;
    usable = ok;
    problem = why;
}

bool config_store(const Config &c)
{
    JsonDocument doc;
    config_to_json(c, doc, true);
    std::string s;
    serializeJsonPretty(doc, s);
    if (!storage_write("config.json", s)) return false;
    set_current(c, true, "");
    control_config_changed();
    return true;
}

void config_load()
{
    Config c;
    if (!sd.mounted) {
        set_current(c, false, "no microSD card");
        return;
    }
    // A power cut between removing the old file and renaming the new one
    // leaves only the new one (config.tmp is v3's name for it)
    for (const char *left : { "config.json.tmp", "config.tmp" })
        if (!storage_exists("config.json") && storage_exists(left))
            storage_replace(full(left), full("config.json"));

    if (!storage_exists("config.json")) {
        ESP_LOGW(TAG, "no config.json: writing the defaults");
        const bool ok = config_store(c);
        set_current(c, ok, "config.json can't be written");
        return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, storage_read("config.json", 8192)) != DeserializationError::Ok) {
        ESP_LOGE(TAG, "config.json is not valid JSON");     // left as it is, to be looked at
        set_current(c, false, "config.json can't be read");
        return;
    }
    const std::string wrong = config_merge(c, doc, false);
    if (!wrong.empty()) {
        ESP_LOGE(TAG, "config.json refused: %s", wrong.c_str());
        // Keep the unit reachable, with the pump off
        JsonDocument net;
        for (const char *k : { "wifi_ssid", "wifi_password", "mqtt_server", "mqtt_port", "mqtt_user",
                               "mqtt_password", "device_type", "device_id", "device_name", "units" })
            if (!doc[k].isNull()) net[k] = doc[k];
        config_merge(c, net, false);
        set_current(c, false, "config.json has values out of range; check and save the settings");
        return;
    }
    const bool changed = config_migrate(c, doc);
    set_current(c, true, "");
    if (changed) config_store(c);
}

std::string config_apply(JsonVariantConst doc)
{
    Config c = config_get();
    const std::string wrong = config_merge(c, doc, true, control_state().info.board);
    if (!wrong.empty()) return wrong;
    c.config_version = CONFIG_SCHEMA_VERSION;
    return config_store(c) ? "" : "the settings could not be written to the microSD card";
}

void config_reset() { config_store(Config{}); }
