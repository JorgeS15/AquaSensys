#include "update_manager.h"
#include "config_manager.h"
#include "file_manager.h"
#include "ota_handler.h"
#include <WiFi.h>
#include <SD.h>
#include <NetworkClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <functional>
#include <stdarg.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>
#include <esp_heap_caps.h>

extern const char* DEVICE_VERSION;
extern bool wifiConnected;
extern volatile bool rebootRequested;
extern const char* lastResetReason;   // code.ino, set before updateManagerBegin()

// The root certificates ESP-IDF ships with (the full Mozilla set, stored as
// subject + public key only), already compiled into the core's mbedTLS library.
// GitHub serves the API and the release files from different hosts and CAs;
// with the whole set, a change of CA on their side doesn't break updates.
extern const uint8_t crtBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t crtBundleEnd[]   asm("_binary_x509_crt_bundle_end");

static const char* RELEASES_API   = "https://api.github.com/repos/JorgeS15/AquaSensys/releases/latest";
static const char* RELEASE_BY_TAG = "https://api.github.com/repos/JorgeS15/AquaSensys/releases/tags/";
// Written into sd-assets.zip by CI: the firmware version the web UI belongs to
static const char* UI_VERSION_PATH = "/ui_version.txt";

// The CI run number, passed in by the build (-DAQS_BUILD_NUMBER=36). Together
// with DEVICE_VERSION it names this firmware's own release, v3.6.2-build37,
// whose sd-assets.zip is the web UI that belongs to it. 0 in a local build,
// which has no release.
#ifndef AQS_BUILD_NUMBER
#define AQS_BUILD_NUMBER 0
#endif
static const char* FIRMWARE_PREFIX = "aquasensys-firmware-";
static const char* UI_ASSET_NAME  = "sd-assets.zip";
static const char* UI_ZIP_PATH    = "/update-ui.zip";

// First check this long after WiFi comes up, so a boot isn't slowed by it.
static const uint32_t FIRST_CHECK_DELAY_MS = 2UL * 60UL * 1000UL;
// After a failed check (no internet, GitHub rate limit), retry sooner.
static const uint32_t RETRY_AFTER_FAILURE_MS = 60UL * 60UL * 1000UL;
// How long to wait for GitHub to answer or send more data. Generous: each
// download makes two TLS connections (github.com, then the file host it
// redirects to) and a release's files can be slow to start right after it is
// published.
static const uint32_t NET_TIMEOUT_MS = 30000;
// A failed download is tried once more, after this pause
static const uint32_t RETRY_PAUSE_MS = 3000;

// TLS needs ~45 KB of heap on top of what the unit already uses.
static const uint32_t MIN_FREE_HEAP = 60000;

enum UpdatePhase {
    PHASE_IDLE,
    PHASE_CHECKING,
    PHASE_DOWNLOADING_UI,
    PHASE_INSTALLING_FW,
    PHASE_APPLYING_UI,
    PHASE_REBOOTING
};

static const char* phaseName(UpdatePhase p);

struct ReleaseInfo {
    String version;     // "3.6.1"
    String tag;         // "v3.6.1-build37"
    String pageUrl;     // the release page, for the notes
    String fwUrl;
    String fwSha256;    // hex, from the asset's "sha256:..." digest
    uint32_t fwSize = 0;
    String uiUrl;
    String uiSha256;
    uint32_t uiSize = 0;
};

volatile bool updateStatePending = false;

static SemaphoreHandle_t stateLock = nullptr;
// Guarded by stateLock
static ReleaseInfo latest;
static bool haveLatest = false;
static String lastError;

static volatile UpdatePhase phase = PHASE_IDLE;
static volatile int progressPct = -1;           // -1 = not known
static volatile bool checkRequested = false;
static volatile bool installRequested = false;
static volatile bool lastCheckFailed = false;
static volatile bool checkedOnce = false;
static volatile uint32_t lastCheckMs = 0;

// Web UI / firmware match, read from UI_VERSION_PATH at boot. Guarded by stateLock.
static String uiVersion;
static volatile bool uiSyncNeeded = false;      // the SD card holds another version's pages
static volatile bool uiSyncFailed = false;      // last attempt failed; retry later
static volatile uint32_t uiSyncLastTry = 0;
// Wait this long after WiFi comes up before fetching the matching web UI
static const uint32_t UI_SYNC_DELAY_MS = 30UL * 1000UL;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// "v3.6.0-build36" or "3.6.0" -> {3, 6, 0}
static bool parseVersion(const char* s, int out[3]) {
    if (*s == 'v' || *s == 'V') s++;
    for (int i = 0; i < 3; i++) {
        if (!isdigit((unsigned char)*s)) return false;
        char* end;
        out[i] = (int)strtol(s, &end, 10);
        s = end;
        if (i < 2) {
            if (*s != '.') return false;
            s++;
        }
    }
    return true;
}

// <0, 0, >0 like strcmp; an unparseable version never counts as newer
static int compareVersions(const char* a, const char* b) {
    int va[3], vb[3];
    if (!parseVersion(a, va) || !parseVersion(b, vb)) return 0;
    for (int i = 0; i < 3; i++) {
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    }
    return 0;
}

// The update log: every step of a check, a download or an install, with the
// uptime and the free heap (total / largest block), on the serial port and
// appended to UPDATE_LOG_PATH on the SD card, which the web server serves. It
// survives a restart, so a failure can be read without a USB cable. Once over
// UPDATE_LOG_MAX it moves to UPDATE_LOG_OLD and a new one starts.
static const char* UPDATE_LOG_PATH = "/update.log";
static const char* UPDATE_LOG_OLD  = "/update.old.log";
static const size_t UPDATE_LOG_MAX = 16384;

static void updateLog(const char* fmt, ...) {
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char line[260];
    snprintf(line, sizeof(line), "[%lu s, heap %u/%u] %s", (unsigned long)(millis() / 1000),
             (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), msg);
    Serial.printf("[Update] %s\n", line);

    File f = SD.open(UPDATE_LOG_PATH, FILE_APPEND);
    if (!f) return;
    if (f.size() > UPDATE_LOG_MAX) {
        f.close();
        SD.remove(UPDATE_LOG_OLD);
        SD.rename(UPDATE_LOG_PATH, UPDATE_LOG_OLD);
        f = SD.open(UPDATE_LOG_PATH, FILE_APPEND);
        if (!f) return;
    }
    f.println(line);
    f.close();
}

// The phase as the last restart found it, kept in RTC memory (survives
// esp_restart(), not a power cut), so the log can say whether a loop watchdog
// restart or a crash happened in the middle of an update
static const uint32_t PHASE_MARK = 0x55504400;   // "UPD", phase in the low byte
RTC_NOINIT_ATTR static uint32_t phaseAtRestart;

static void setPhase(UpdatePhase p, int pct = -1) {
    phase = p;
    progressPct = pct;
    updateStatePending = true;
    phaseAtRestart = PHASE_MARK | (uint32_t)p;
}

static void setProgress(int pct) {
    // Only every 5 %, so Home Assistant isn't flooded
    if (pct / 5 != progressPct / 5) updateStatePending = true;
    progressPct = pct;
}

static void setError(const String& msg) {
    xSemaphoreTake(stateLock, portMAX_DELAY);
    lastError = msg;
    xSemaphoreGive(stateLock);
    updateLog("%s", msg.c_str());
}

static String userAgent() {
    return String("AquaSensys/") + DEVICE_VERSION;
}

static void secureClient(NetworkClientSecure& client) {
    client.setCACertBundle(crtBundleStart, crtBundleEnd - crtBundleStart);
}

static String hex(const uint8_t* data, size_t len) {
    static const char digits[] = "0123456789abcdef";
    String s;
    s.reserve(len * 2);
    for (size_t i = 0; i < len; i++) {
        s += digits[data[i] >> 4];
        s += digits[data[i] & 0x0f];
    }
    return s;
}

static size_t nextSlotSize() {
    const esp_partition_t* next = esp_ota_get_next_update_partition(NULL);
    return next ? next->size : 0;
}

// ---------------------------------------------------------------------------
// Checking
// ---------------------------------------------------------------------------

// Feeds ArduinoJson from a TLS connection, waiting for data as it arrives.
//
// Parsing straight off the client does not work: ArduinoJson reads a Stream
// through NetworkClient::readBytes(), which gives up the moment read() returns
// -1, and NetworkClientSecure::read() returns -1 whenever the next TLS record
// has not fully arrived yet (the socket is non-blocking). A release's JSON is
// ~18 KB, more than one record, so the parse saw the answer end half-way and
// failed with "IncompleteInput". This waits instead, up to timeoutMs per byte,
// and only reports the end once the connection is closed and drained.
class WaitingReader {
public:
    WaitingReader(NetworkClient& client, uint32_t timeoutMs) : _client(client), _timeoutMs(timeoutMs) {}

    int read() {
        uint32_t start = millis();
        for (;;) {
            int c = _client.read();
            if (c >= 0) return c;
            if (!_client.connected()) return -1;          // closed, nothing left
            if (millis() - start >= _timeoutMs) return -1;
            delay(2);
        }
    }

    size_t readBytes(char* buffer, size_t length) {
        size_t n = 0;
        while (n < length) {
            int c = read();
            if (c < 0) break;
            buffer[n++] = (char)c;
        }
        return n;
    }

private:
    NetworkClient& _client;
    uint32_t _timeoutMs;
};

// HTTP status of the last fetchRelease() (negative: no answer)
static int lastFetchCode = 0;

// Read one release (the latest, or one tag) from the GitHub API
static bool fetchRelease(const String& url, ReleaseInfo& out, String& err) {
    NetworkClientSecure client;
    secureClient(client);

    HTTPClient http;
    // HTTP/1.0: no chunked encoding, so the body can be parsed straight off the stream
    http.useHTTP10(true);
    http.setTimeout(NET_TIMEOUT_MS);
    if (!http.begin(client, url)) {
        err = "Could not start the request to GitHub";
        return false;
    }
    http.setUserAgent(userAgent());
    http.addHeader("Accept", "application/vnd.github+json");

    int code = http.GET();
    lastFetchCode = code;
    if (code != HTTP_CODE_OK) {
        if (code < 0)                     err = "GitHub unreachable: " + HTTPClient::errorToString(code);
        else if (code == 403 || code == 429) err = "GitHub rate limit reached; will retry later";
        else if (code == 404)             err = "No release published yet";
        else                              err = "GitHub answered HTTP " + String(code);
        http.end();
        return false;
    }

    // The full response is ~10 KB, mostly release notes and uploader details;
    // keep only what is needed
    StaticJsonDocument<384> filter;
    filter["tag_name"] = true;
    filter["html_url"] = true;
    filter["assets"][0]["name"] = true;
    filter["assets"][0]["browser_download_url"] = true;
    filter["assets"][0]["size"] = true;
    filter["assets"][0]["digest"] = true;

    DynamicJsonDocument doc(4096);
    WaitingReader reader(*http.getStreamPtr(), NET_TIMEOUT_MS);
    DeserializationError jerr = deserializeJson(doc, reader, DeserializationOption::Filter(filter));
    http.end();
    if (jerr) {
        err = String("Unreadable answer from GitHub: ") + jerr.c_str();
        return false;
    }

    const char* tag = doc["tag_name"] | "";
    int v[3];
    if (!parseVersion(tag, v)) {
        err = String("Unrecognised release tag: ") + tag;
        return false;
    }
    out = ReleaseInfo();
    out.tag     = tag;
    out.version = String(v[0]) + "." + v[1] + "." + v[2];
    out.pageUrl = doc["html_url"] | "";

    for (JsonObject a : doc["assets"].as<JsonArray>()) {
        String name   = a["name"] | "";
        String digest = a["digest"] | "";
        String sha    = digest.startsWith("sha256:") ? digest.substring(7) : "";
        if (name.startsWith(FIRMWARE_PREFIX) && name.endsWith(".bin")) {
            out.fwUrl    = a["browser_download_url"] | "";
            out.fwSize   = a["size"] | 0;
            out.fwSha256 = sha;
        } else if (name == UI_ASSET_NAME) {
            out.uiUrl    = a["browser_download_url"] | "";
            out.uiSize   = a["size"] | 0;
            out.uiSha256 = sha;
        }
    }
    if (out.fwUrl.isEmpty()) {
        err = "Release " + out.tag + " has no firmware file";
        return false;
    }
    return true;
}

static void runCheck() {
    setPhase(PHASE_CHECKING);
    checkedOnce = true;
    lastCheckMs = millis();

    ReleaseInfo info;
    String err;
    bool ok = ESP.getFreeHeap() >= MIN_FREE_HEAP;
    if (!ok) err = "Not enough free memory to check now";
    else     ok = fetchRelease(RELEASES_API, info, err);

    lastCheckFailed = !ok;
    if (ok) {
        bool newer = compareVersions(info.version.c_str(), DEVICE_VERSION) > 0;
        xSemaphoreTake(stateLock, portMAX_DELAY);
        latest = info;
        haveLatest = true;
        lastError = "";
        xSemaphoreGive(stateLock);
        updateLog("Latest release %s (%s); running %s%s",
                  info.version.c_str(), info.tag.c_str(), DEVICE_VERSION,
                  newer ? " — update available" : " — up to date");
    } else {
        setError(err);
    }
    setPhase(PHASE_IDLE);
}

// ---------------------------------------------------------------------------
// Installing
// ---------------------------------------------------------------------------

// Fetch `url` (following GitHub's redirect to its file host) and hand the body
// to `sink` as it arrives, after `begin` was told its size. Checks the size and
// SHA-256 the release declared. The web UI archive and the firmware both come
// this way: until 3.6.9 the firmware went through the core's HTTPUpdate, which
// failed in the field with "read Timeout" on every attempt while this same
// download of sd-assets.zip, from the same hosts, moments earlier, worked.
using DownloadBegin = std::function<bool(uint32_t size, String& err)>;
using DownloadSink  = std::function<bool(const uint8_t* data, size_t len, String& err)>;

static bool streamDownload(const char* what, const String& url, uint32_t expectedSize,
                           const String& expectedSha, DownloadBegin begin, DownloadSink sink,
                           String& err) {
    uint32_t t0 = millis();
    NetworkClientSecure client;
    secureClient(client);

    HTTPClient http;
    http.useHTTP10(true);   // a plain byte stream: no chunk markers mixed into the data
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);   // GitHub redirects to its file host
    http.setTimeout(NET_TIMEOUT_MS);
    if (!http.begin(client, url)) {
        err = String("Could not start the ") + what + " download";
        return false;
    }
    http.setUserAgent(userAgent());
    updateLog("%s: requesting", what);
    int code = http.GET();
    updateLog("%s: answer %d after %lu ms", what, code, (unsigned long)(millis() - t0));
    if (code != HTTP_CODE_OK) {
        err = String(what) + " download failed: " +
              (code < 0 ? "HTTP error: " + HTTPClient::errorToString(code) : "HTTP " + String(code));
        http.end();
        return false;
    }

    int declared = http.getSize();   // -1 if the server didn't say
    if (declared > 0 && expectedSize && (uint32_t)declared != expectedSize) {
        err = String(what) + " on GitHub is " + declared + " bytes, the release says " + expectedSize;
        http.end();
        return false;
    }
    uint32_t total = declared > 0 ? (uint32_t)declared : expectedSize;
    if (!begin(total, err)) {
        http.end();
        return false;
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    NetworkClient* stream = http.getStreamPtr();
    uint8_t buf[1024];
    uint32_t got = 0;
    uint32_t lastData = millis();
    bool sinkFailed = false;

    while (declared < 0 || got < (uint32_t)declared) {
        size_t avail = stream->available();
        if (!avail) {
            if (!http.connected() || millis() - lastData > NET_TIMEOUT_MS) break;
            delay(5);
            continue;
        }
        int n = stream->read(buf, avail < sizeof(buf) ? avail : sizeof(buf));
        if (n <= 0) continue;
        if (!sink(buf, n, err)) {
            sinkFailed = true;
            break;
        }
        mbedtls_sha256_update(&sha, buf, n);
        got += n;
        lastData = millis();
        if (total) setProgress((int)((uint64_t)got * 100 / total));
        // This task runs on core 0, whose idle task the watchdog checks: with
        // data always waiting, the loop would otherwise never let it run
        vTaskDelay(1);
    }
    http.end();

    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    updateLog("%s: %lu of %lu bytes in %lu ms", what, (unsigned long)got, (unsigned long)total,
              (unsigned long)(millis() - t0));

    if (sinkFailed) return false;   // the sink said why
    if ((expectedSize && got != expectedSize) || (declared > 0 && got != (uint32_t)declared)) {
        err = String(what) + " download incomplete (" + got + " of " + total + " bytes)";
        return false;
    }
    if (expectedSha.length() == 64 && hex(digest, sizeof(digest)) != expectedSha) {
        err = String(what) + " download corrupted (SHA-256 mismatch)";
        return false;
    }
    return true;
}

// Download `url` to `path` on the SD card, via `<path>.part`. On failure
// nothing is left behind.
static bool downloadToSd(const String& url, const char* path, uint32_t expectedSize,
                         const String& expectedSha, String& err) {
    String part = String(path) + ".part";
    File f;
    auto begin = [&](uint32_t, String& e) {
        if (SD.exists(part)) SD.remove(part);
        f = SD.open(part, FILE_WRITE);
        if (!f) e = "Could not create " + part + " on the SD card";
        return (bool)f;
    };
    auto sink = [&](const uint8_t* data, size_t len, String& e) {
        if (f.write(data, len) == len) return true;
        e = "Writing the web UI to the SD card failed";
        return false;
    };
    bool ok = streamDownload("Web UI", url, expectedSize, expectedSha, begin, sink, err);
    if (f) f.close();
    if (!ok) {
        SD.remove(part);
        return false;
    }
    if (SD.exists(path)) SD.remove(path);
    if (!SD.rename(part, path)) {
        SD.remove(part);
        err = "Could not move the web UI archive into place";
        return false;
    }
    return true;
}

// Download the firmware into the inactive OTA slot. The slot is made the boot
// one only once the whole image is in and matches the release's SHA-256.
static bool flashFirmwareOnce(const ReleaseInfo& r, String& err) {
    auto begin = [&](uint32_t size, String& e) {
        if (!size) { e = "Firmware size unknown"; return false; }
        if (Update.begin(size, U_FLASH)) return true;
        e = String("Could not start writing the firmware: ") + Update.errorString();
        return false;
    };
    auto sink = [&](const uint8_t* data, size_t len, String& e) {
        if (Update.write((uint8_t*)data, len) == len) return true;
        e = String("Writing the firmware failed: ") + Update.errorString();
        return false;
    };
    bool ok = streamDownload("Firmware", r.fwUrl, r.fwSize, r.fwSha256, begin, sink, err);
    if (ok && !Update.end()) {
        err = String("Firmware not accepted: ") + Update.errorString();
        ok = false;
    }
    if (!ok && Update.isRunning()) Update.abort();
    return ok;
}

static bool flashFirmware(const ReleaseInfo& r, String& err) {
    if (flashFirmwareOnce(r, err)) return true;
    updateLog("%s; trying once more", err.c_str());
    err = "";
    setProgress(0);
    delay(RETRY_PAUSE_MS);
    return flashFirmwareOnce(r, err);
}

static void runInstall() {
    xSemaphoreTake(stateLock, portMAX_DELAY);
    ReleaseInfo r = latest;
    bool known = haveLatest;
    lastError = "";
    xSemaphoreGive(stateLock);

    String err;
    if (!known || compareVersions(r.version.c_str(), DEVICE_VERSION) <= 0) {
        setError("Nothing to install");
        return;
    }
    size_t slot = nextSlotSize();
    if (r.fwSize > slot) {
        setError("This unit's flash layout is too small for v" + r.version +
                 " — flash it once over USB (see the release notes)");
        return;
    }
    if (ESP.getFreeHeap() < MIN_FREE_HEAP) {
        setError("Not enough free memory to update now");
        return;
    }

    updateLog("Installing %s", r.tag.c_str());

    // 1. The web UI archive, to the SD card. Nothing live changes yet.
    bool haveUi = r.uiUrl.length() > 0;
    if (haveUi) {
        setPhase(PHASE_DOWNLOADING_UI, 0);
        bool ok = downloadToSd(r.uiUrl, UI_ZIP_PATH, r.uiSize, r.uiSha256, err);
        if (!ok) {
            updateLog("%s; trying once more", err.c_str());
            err = "";
            setProgress(0);
            delay(RETRY_PAUSE_MS);
            ok = downloadToSd(r.uiUrl, UI_ZIP_PATH, r.uiSize, r.uiSha256, err);
        }
        if (!ok) {
            setError(err);
            setPhase(PHASE_IDLE);
            return;
        }
    }

    // 2. The firmware, into the inactive slot. Until the reboot, this one keeps running.
    setPhase(PHASE_INSTALLING_FW, 0);
    if (!flashFirmware(r, err)) {
        if (haveUi) SD.remove(UI_ZIP_PATH);
        setError(err);
        setPhase(PHASE_IDLE);
        return;
    }

    // 3. Only now replace the web UI, from the archive verified in step 1. Should
    // this fail, the files already on the card are kept and the new firmware
    // still starts; sd-assets.zip can then be uploaded through /upload.
    if (haveUi) {
        setPhase(PHASE_APPLYING_UI);
        String zipErr;
        int files = 0;
        if (applyZipFile(UI_ZIP_PATH, zipErr, files)) {
            updateLog("Web UI updated, %d file(s)", files);
        } else {
            updateLog("Web UI NOT updated: %s — upload sd-assets.zip through /upload", zipErr.c_str());
        }
        SD.remove(UI_ZIP_PATH);
    }

    updateLog("%s installed, rebooting", r.tag.c_str());
    setPhase(PHASE_REBOOTING);
    delay(1500);   // let the web UI and Home Assistant see it
    rebootRequested = true;
}

// ---------------------------------------------------------------------------
// Keeping the web UI in step with the firmware
// ---------------------------------------------------------------------------

static String readUiVersion() {
    File f = SD.open(UI_VERSION_PATH, FILE_READ);
    if (!f) return String();
    String v = f.readString();
    f.close();
    v.trim();
    return v;
}

static String thisReleaseTag() {
    return String("v") + DEVICE_VERSION + "-build" + String(AQS_BUILD_NUMBER);
}

// The SD card holds another version's web UI (or none that says which): fetch
// sd-assets.zip from this firmware's own release and put it in place. Happens
// when an update replaced the firmware but not the pages, after a USB flash, or
// when a card from another unit is put in.
static void runUiSync() {
    uiSyncLastTry = millis();
    String tag = thisReleaseTag();
    updateLog("Web UI on the SD card is %s; fetching the one from %s",
              uiVersion.length() ? uiVersion.c_str() : "unversioned", tag.c_str());

    setPhase(PHASE_DOWNLOADING_UI, 0);
    ReleaseInfo r;
    String err;
    lastFetchCode = 0;   // a 404 from an earlier request must not count here
    bool ok = ESP.getFreeHeap() >= MIN_FREE_HEAP;
    if (!ok) err = "Not enough free memory to fetch the web UI now";
    else     ok = fetchRelease(String(RELEASE_BY_TAG) + tag, r, err);

    if (ok && r.uiUrl.isEmpty()) {
        // Nothing to fetch, and asking again won't change that
        updateLog("Release %s has no web UI archive", tag.c_str());
        uiSyncNeeded = false;
        setPhase(PHASE_IDLE);
        return;
    }
    if (ok) ok = downloadToSd(r.uiUrl, UI_ZIP_PATH, r.uiSize, r.uiSha256, err);
    if (ok) {
        setPhase(PHASE_APPLYING_UI);
        int files = 0;
        ok = applyZipFile(UI_ZIP_PATH, err, files);
        SD.remove(UI_ZIP_PATH);
        if (ok) updateLog("Web UI replaced with %s's, %d file(s)", tag.c_str(), files);
    }

    if (ok) {
        String v = readUiVersion();
        xSemaphoreTake(stateLock, portMAX_DELAY);
        uiVersion = v;
        xSemaphoreGive(stateLock);
        // An archive without the version file (an old release) is not retried
        uiSyncNeeded = false;
        uiSyncFailed = false;
    } else if (lastFetchCode == 404) {
        // No release for this build (deleted, or built by hand): nothing to retry
        updateLog("No release %s on GitHub; web UI left as it is", tag.c_str());
        uiSyncNeeded = false;
    } else {
        uiSyncFailed = true;
        setError("Web UI not updated: " + err);
    }
    setPhase(PHASE_IDLE);
}

// ---------------------------------------------------------------------------
// Rollback of an update that doesn't come up
// ---------------------------------------------------------------------------
//
// The bootloader (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE) starts a freshly
// written firmware in the "pending verify" state. By default the Arduino core
// confirms it at once; verifyRollbackLater() below tells it not to, so the
// firmware has to prove itself first: connected to WiFi and running for
// CONFIRM_AFTER_MS. Until then any restart (a crash, the loop watchdog, a
// power cut) makes the bootloader go back to the previous firmware, and so
// does going ROLLBACK_AFTER_MS without WiFi. A firmware flashed over USB, or
// one already confirmed, is never pending and none of this applies.

extern "C" bool verifyRollbackLater() { return true; }

static const uint32_t CONFIRM_AFTER_MS  = 30UL * 1000UL;
static const uint32_t ROLLBACK_AFTER_MS = 10UL * 60UL * 1000UL;
static bool pendingVerify = false;   // this firmware still has to prove itself
static bool rolledBack = false;      // an update before this boot was undone

static void checkImageAtBoot() {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK) {
        pendingVerify = state == ESP_OTA_IMG_PENDING_VERIFY;
    }
    // The other slot holds a firmware that was started and failed to confirm
    rolledBack = esp_ota_get_last_invalid_partition() != nullptr;
    if (pendingVerify) {
        updateLog("New firmware on trial: confirmed once WiFi has been up for 30 s, "
                  "rolled back after 10 min without it or on any restart before");
    } else if (rolledBack) {
        updateLog("The last update did not come up and was rolled back");
    }
}

// Called every pass of the update task, connected or not
static void serviceImageTrial(uint32_t wifiSince) {
    if (!pendingVerify) return;
    if (wifiSince && millis() - wifiSince >= CONFIRM_AFTER_MS) {
        if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
            updateLog("Firmware %s confirmed", DEVICE_VERSION);
        }
        pendingVerify = false;
    } else if (millis() >= ROLLBACK_AFTER_MS) {
        updateLog("No WiFi 10 min after an update: rolling back to the previous firmware");
        delay(100);
        esp_ota_mark_app_invalid_rollback_and_reboot();   // does not return if there is one to go back to
        pendingVerify = false;
    }
}

// ---------------------------------------------------------------------------
// Task
// ---------------------------------------------------------------------------

static void updateTask(void*) {
    uint32_t wifiSince = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (phase == PHASE_REBOOTING) continue;

        if (!wifiConnected) {
            wifiSince = 0;
            serviceImageTrial(0);
            continue;
        }
        if (!wifiSince) wifiSince = millis();
        serviceImageTrial(wifiSince);

        if (installRequested) {
            installRequested = false;
            runInstall();
            continue;
        }

        if (uiSyncNeeded && !OTA.isUpdating() && millis() - wifiSince >= UI_SYNC_DELAY_MS &&
            (!uiSyncFailed || millis() - uiSyncLastTry >= RETRY_AFTER_FAILURE_MS)) {
            runUiSync();
            continue;
        }

        bool due = false;
        if (checkRequested) {
            checkRequested = false;
            due = true;
        } else if (config.update_check_hours > 0) {
            if (!checkedOnce) {
                due = millis() - wifiSince >= FIRST_CHECK_DELAY_MS;
            } else {
                uint32_t interval = (uint32_t)config.update_check_hours * 3600000UL;
                if (lastCheckFailed && interval > RETRY_AFTER_FAILURE_MS) interval = RETRY_AFTER_FAILURE_MS;
                due = millis() - lastCheckMs >= interval;
            }
        }
        if (due && !OTA.isUpdating()) runCheck();
    }
}

void updateManagerBegin() {
    if (stateLock) return;
    stateLock = xSemaphoreCreateMutex();

    bool phaseKnown = (phaseAtRestart & 0xFFFFFF00) == PHASE_MARK &&
                      (phaseAtRestart & 0xFF) <= PHASE_REBOOTING;
    updateLog("Started %s (build %d), reset reason: %s%s%s", DEVICE_VERSION, AQS_BUILD_NUMBER,
              lastResetReason,
              phaseKnown && (phaseAtRestart & 0xFF) != PHASE_IDLE ? ", update phase then: " : "",
              phaseKnown && (phaseAtRestart & 0xFF) != PHASE_IDLE
                  ? phaseName((UpdatePhase)(phaseAtRestart & 0xFF)) : "");
    phaseAtRestart = PHASE_MARK | PHASE_IDLE;

    checkImageAtBoot();

    uiVersion = readUiVersion();
    if (uiVersion == DEVICE_VERSION) {
        updateLog("Web UI matches the firmware (%s)", DEVICE_VERSION);
    } else if (AQS_BUILD_NUMBER == 0) {
        updateLog("Web UI is %s, firmware %s; a local build has no release to fetch it from",
                  uiVersion.length() ? uiVersion.c_str() : "unversioned", DEVICE_VERSION);
    } else {
        uiSyncNeeded = true;
    }

    // TLS handshakes and the SD/flash writes need a deeper stack than the MQTT task
    xTaskCreatePinnedToCore(updateTask, "update", 16384, NULL, 1, NULL, 0);
}

// ---------------------------------------------------------------------------
// Requests and status
// ---------------------------------------------------------------------------

void updateRequestCheck() {
    if (phase == PHASE_IDLE) checkRequested = true;
}

bool updateBusy() {
    return phase != PHASE_IDLE || installRequested || checkRequested;
}

bool updateRequestInstall(String& why) {
    if (phase != PHASE_IDLE || installRequested) { why = "An update is already running"; return false; }
    if (OTA.isUpdating())                        { why = "A firmware upload is in progress"; return false; }
    // Installing now would overwrite the previous firmware, the one a rollback returns to
    if (pendingVerify)                           { why = "This firmware is still on trial; try again in a minute"; return false; }
    if (!wifiConnected)                          { why = "No internet connection"; return false; }

    xSemaphoreTake(stateLock, portMAX_DELAY);
    bool available = haveLatest && compareVersions(latest.version.c_str(), DEVICE_VERSION) > 0;
    bool fits = latest.fwSize <= nextSlotSize();
    xSemaphoreGive(stateLock);

    if (!available) { why = "No newer version known — check for updates first"; return false; }
    if (!fits)      { why = "This unit must be flashed once over USB first (see the release notes)"; return false; }

    installRequested = true;
    updateStatePending = true;
    return true;
}

static const char* phaseName(UpdatePhase p) {
    switch (p) {
        case PHASE_CHECKING:       return "checking";
        case PHASE_DOWNLOADING_UI: return "downloading_ui";
        case PHASE_INSTALLING_FW:  return "installing";
        case PHASE_APPLYING_UI:    return "applying_ui";
        case PHASE_REBOOTING:      return "rebooting";
        default:                   return "idle";
    }
}

void updateStatusJson(JsonDocument& doc) {
    UpdatePhase p = installRequested && phase == PHASE_IDLE ? PHASE_DOWNLOADING_UI : (UpdatePhase)phase;
    size_t slot = nextSlotSize();

    doc["current"]     = DEVICE_VERSION;
    doc["build"]       = AQS_BUILD_NUMBER;
    doc["state"]       = phaseName(p);
    if (progressPct >= 0 && p != PHASE_IDLE) doc["progress"] = (int)progressPct;
    else                                    doc["progress"] = nullptr;
    doc["check_hours"] = config.update_check_hours;
    doc["slot_size"]   = (uint32_t)slot;
    if (checkedOnce) doc["checked_ago_s"] = (millis() - lastCheckMs) / 1000;
    else             doc["checked_ago_s"] = nullptr;

    xSemaphoreTake(stateLock, portMAX_DELAY);
    if (haveLatest) {
        doc["latest"]        = latest.version;
        doc["tag"]           = latest.tag;
        doc["release_url"]   = latest.pageUrl;
        doc["firmware_size"] = latest.fwSize;
        bool newer = compareVersions(latest.version.c_str(), DEVICE_VERSION) > 0;
        doc["available"]          = newer;
        doc["usb_flash_required"] = newer && latest.fwSize > slot;
    } else {
        doc["latest"]    = nullptr;
        doc["available"] = false;
        doc["usb_flash_required"] = false;
    }
    if (lastError.length()) doc["error"] = lastError;
    else                    doc["error"] = nullptr;
    // An update that didn't come up was undone; this one is still on trial
    doc["rolled_back"] = rolledBack;
    doc["on_trial"]    = pendingVerify;
    // Version of the web UI on the SD card; null if it doesn't say
    if (uiVersion.length()) doc["ui_version"] = uiVersion;
    else                    doc["ui_version"] = nullptr;
    xSemaphoreGive(stateLock);
}

void updateMqttStateJson(JsonDocument& doc) {
    UpdatePhase p = (UpdatePhase)phase;
    bool installing = installRequested || (p != PHASE_IDLE && p != PHASE_CHECKING);

    doc["installed_version"] = DEVICE_VERSION;
    doc["title"] = "AquaSensys firmware";
    xSemaphoreTake(stateLock, portMAX_DELAY);
    // Until a check has succeeded, report "up to date" rather than unknown
    doc["latest_version"] = haveLatest ? latest.version : String(DEVICE_VERSION);
    if (haveLatest && latest.pageUrl.length()) doc["release_url"] = latest.pageUrl;
    xSemaphoreGive(stateLock);
    doc["in_progress"] = installing;
    if (installing && progressPct >= 0) doc["update_percentage"] = (int)progressPct;
    else                                doc["update_percentage"] = nullptr;
}
