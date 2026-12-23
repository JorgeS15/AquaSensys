#include "web.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "app.hpp"
#include "control.hpp"
#include "esp_http_server.h"
#include "esp_log.h"
#include "sensors.hpp"
#include "storage.hpp"
#include "updates.hpp"
#include "zip.hpp"

static const char *TAG = "web";
static httpd_handle_t server;
extern const char selftest_html[] asm("_binary_selftest_html_start");

static constexpr size_t kMaxJson = 4096;
static constexpr size_t kMaxFile = 4 * 1024 * 1024;
static constexpr size_t kMaxListeners = 4;

// ---- Answers -------------------------------------------------------------------
static esp_err_t send_text(httpd_req_t *r, const char *status, const char *type, const std::string &body)
{
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, type);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, body.data(), (ssize_t)body.size());
}
static esp_err_t send_json(httpd_req_t *r, const JsonDocument &d, const char *status = "200 OK")
{
    std::string s;
    serializeJson(d, s);
    return send_text(r, status, "application/json", s);
}
static esp_err_t send_error(httpd_req_t *r, const char *status, const std::string &why)
{
    JsonDocument d;
    d["error"] = why;
    return send_json(r, d, status);
}
static esp_err_t send_ok(httpd_req_t *r)
{
    JsonDocument d;
    d["status"] = "success";
    d["success"] = true;
    return send_json(r, d);
}

static std::string header(httpd_req_t *r, const char *name)
{
    char v[160] = "";
    return httpd_req_get_hdr_value_str(r, name, v, sizeof v) == ESP_OK ? v : "";
}

// Requests that change something must come from the unit's own pages: without
// this any web site open on the same network could start the pump.
static bool own_origin(httpd_req_t *r)
{
    const std::string origin = header(r, "Origin");
    return origin.empty() || origin == "http://" + header(r, "Host");
}

static bool read_body(httpd_req_t *r, std::string &out)
{
    if (r->content_len > kMaxJson) return false;
    out.resize(r->content_len);
    size_t got = 0;
    while (got < out.size()) {
        const int n = httpd_req_recv(r, out.data() + got, out.size() - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}
static bool read_json(httpd_req_t *r, JsonDocument &d)
{
    std::string body;
    return read_body(r, body) && deserializeJson(d, body) == DeserializationError::Ok;
}

// The raw body, piece by piece. sink returns "" or what is wrong.
template <class Sink> static std::string receive(httpd_req_t *r, Sink sink)
{
    std::unique_ptr<char[]> buf(new char[2048]);
    size_t left = r->content_len;
    int timeouts = 0;
    while (left) {
        const int n = httpd_req_recv(r, buf.get(), std::min<size_t>(left, 2048));
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 4) continue;
        if (n <= 0) return "the upload was cut short";
        timeouts = 0;
        const std::string e = sink((const uint8_t *)buf.get(), (size_t)n);
        if (!e.empty()) return e;
        left -= (size_t)n;
    }
    return "";
}

static std::string query(httpd_req_t *r, const char *key)
{
    char q[256], v[200];
    if (httpd_req_get_url_query_str(r, q, sizeof q) != ESP_OK || httpd_query_key_value(q, key, v, sizeof v) != ESP_OK) return "";
    std::string out;
    for (const char *p = v; *p; p++) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            const char h[3] = { p[1], p[2], 0 };
            out += (char)strtol(h, nullptr, 16);
            p += 2;
        } else {
            out += *p == '+' ? ' ' : *p;
        }
    }
    return out;
}

// ---- Pages -----------------------------------------------------------------------
static const char *content_type(const std::string &name)
{
    static const struct { const char *ext, *type; } types[] = {
        { ".html", "text/html" }, { ".js", "application/javascript" }, { ".css", "text/css" },
        { ".json", "application/json" }, { ".svg", "image/svg+xml" }, { ".png", "image/png" },
        { ".ico", "image/x-icon" }, { ".jpg", "image/jpeg" }, { ".txt", "text/plain" }, { ".log", "text/plain" },
        { ".csv", "text/csv" }, { ".webmanifest", "application/manifest+json" },
    };
    for (const auto &t : types)
        if (name.size() > strlen(t.ext) && !name.compare(name.size() - strlen(t.ext), std::string::npos, t.ext)) return t.type;
    return "application/octet-stream";
}

static esp_err_t send_selftest(httpd_req_t *r) { return send_text(r, "200 OK", "text/html", selftest_html); }

static esp_err_t send_file(httpd_req_t *r, const std::string &name)
{
    std::string path;
    // The configuration holds the Wi-Fi and MQTT passwords
    if (!storage_path(name, path) || strncasecmp(name.c_str(), "config", 6) == 0)
        return send_text(r, "404 Not Found", "text/plain", "not found");
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return send_text(r, "404 Not Found", "text/plain", name + " is not on the microSD card");
    httpd_resp_set_type(r, content_type(name));
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    std::unique_ptr<char[]> buf(new char[2048]);
    esp_err_t e = ESP_OK;
    if (r->method != HTTP_HEAD)
        for (size_t n; e == ESP_OK && (n = fread(buf.get(), 1, 2048, f)) > 0;) e = httpd_resp_send_chunk(r, buf.get(), (ssize_t)n);
    fclose(f);
    return e == ESP_OK ? httpd_resp_send_chunk(r, nullptr, 0) : ESP_FAIL;
}

static esp_err_t get_page(httpd_req_t *r)
{
    std::string name(r->uri + 1);
    name = name.substr(0, name.find('?'));
    if (name.empty()) name = "index.html";
    else if (name == "upload" || name == "update" || name == "debug") name += ".html";
    // Without the pages on the card, the ones built in still help
    if (name == "selftest" || (name == "index.html" && !storage_exists("index.html"))) return send_selftest(r);
    return send_file(r, name);
}

// ---- Live events -------------------------------------------------------------------
static std::mutex listeners_lock;
static std::vector<httpd_req_t *> listeners;
static std::atomic<int> listener_count{0};

static esp_err_t get_events(httpd_req_t *r)
{
    std::lock_guard<std::mutex> g(listeners_lock);
    if (listeners.size() >= kMaxListeners) return send_text(r, "503 Service Unavailable", "text/plain", "too many open pages");
    httpd_resp_set_type(r, "text/event-stream");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    if (httpd_resp_send_chunk(r, "retry: 3000\n\n", HTTPD_RESP_USE_STRLEN) != ESP_OK) return ESP_FAIL;
    httpd_req_t *copy = nullptr;
    if (httpd_req_async_handler_begin(r, &copy) != ESP_OK) return ESP_FAIL;
    listeners.push_back(copy);
    listener_count = (int)listeners.size();
    return ESP_OK;
}

bool web_has_listeners() { return listener_count > 0; }

void web_event(const char *name, const JsonDocument &doc)
{
    if (!web_has_listeners()) return;
    std::string s = std::string("event: ") + name + "\ndata: ";
    std::string body;
    serializeJson(doc, body);
    s += body + "\n\n";
    std::lock_guard<std::mutex> g(listeners_lock);
    for (auto it = listeners.begin(); it != listeners.end();) {
        if (httpd_resp_send_chunk(*it, s.data(), (ssize_t)s.size()) == ESP_OK) { ++it; continue; }
        const int fd = httpd_req_to_sockfd(*it);        // the page was closed
        httpd_req_async_handler_complete(*it);
        httpd_sess_trigger_close(server, fd);
        it = listeners.erase(it);
    }
    listener_count = (int)listeners.size();
}

// ---- API ---------------------------------------------------------------------------
template <void (*Fill)(JsonDocument &)> static esp_err_t get_json(httpd_req_t *r)
{
    JsonDocument d;
    Fill(d);
    return send_json(r, d);
}

static esp_err_t post_config(httpd_req_t *r)
{
    JsonDocument d;
    if (!read_json(r, d)) return send_error(r, "400 Bad Request", "invalid JSON, or too long");
    const Config before = config_get();
    const std::string wrong = config_apply(d);
    if (!wrong.empty()) return send_error(r, "400 Bad Request", wrong);
    const Config after = config_get();
    const bool wifi = before.wifi_ssid != after.wifi_ssid || before.wifi_password != after.wifi_password;
    const bool identity = before.device_type != after.device_type || before.device_id != after.device_id ||
                          before.device_name != after.device_name;
    const bool mqtt = before.mqtt_server != after.mqtt_server || before.mqtt_port != after.mqtt_port ||
                      before.mqtt_user != after.mqtt_user || before.mqtt_password != after.mqtt_password ||
                      before.dual_pressure_sensors != after.dual_pressure_sensors ||
                      before.filter_alarm_enabled != after.filter_alarm_enabled;
    JsonDocument a;
    a["status"] = "success";
    a["wifi_changed"] = wifi;
    a["device_type_changed"] = identity;
    a["restarting"] = wifi || identity || mqtt;
    const esp_err_t e = send_json(r, a);
    if (wifi || identity || mqtt) app_restart();
    return e;
}

static esp_err_t post_factory_reset(httpd_req_t *r)
{
    config_reset();
    send_ok(r);
    app_restart();
    return ESP_OK;
}

static esp_err_t post_reboot(httpd_req_t *r)
{
    send_ok(r);
    app_restart();
    return ESP_OK;
}

static esp_err_t post_command(httpd_req_t *r)
{
    JsonDocument d;
    if (!read_json(r, d)) return send_error(r, "400 Bad Request", "invalid request");
    if (!config_usable()) return send_error(r, "409 Conflict", config_problem());
    if (!config_is_controller(config_get())) return send_error(r, "409 Conflict", "Motor control is unavailable on a Monitor (type M) device");
    if (updates_busy()) return send_error(r, "409 Conflict", "An update is running");
    const std::string c = d["command"] | "";
    if (c == "toggle") control_command(Command::MotorToggle);
    else if (c == "override") control_command(Command::ManualToggle);
    else if (c == "mainSwitch") control_command(Command::MainToggle);
    else return send_error(r, "400 Bad Request", "invalid request");
    return send_ok(r);
}

// Zero, with the pipes empty and open
static esp_err_t post_calibrate_pressure(httpd_req_t *r)
{
    if (control_state().motor) return send_error(r, "409 Conflict", "Stop the pump first");
    const Readings s = sensors_get();
    const Config c = config_get();
    JsonDocument set, a;
    const float in = s.pressure_in - c.pressure_in_offset, out = s.pressure_out - c.pressure_out_offset;
    if (std::isnan(in)) return send_error(r, "409 Conflict", "The pressure sensor gives no reading");
    if (fabsf(in) > 1 || (c.dual_pressure_sensors && fabsf(out) > 1))
        return send_error(r, "409 Conflict", "The reading is over 1 bar away from zero: open the circuit and check the sensor");
    set["pressure_in_offset"] = -in;
    set["pressure_out_offset"] = std::isnan(out) || fabsf(out) > 1 ? 0 : -out;
    set["pressure_calibrated"] = true;
    const std::string wrong = config_apply(set);
    if (!wrong.empty()) return send_error(r, "500 Internal Server Error", wrong);
    a["status"] = "success";
    a["offset_in"] = set["pressure_in_offset"];
    a["offset_out"] = set["pressure_out_offset"];
    a["raw_in"] = in;
    a["raw_out"] = out;
    return send_json(r, a);
}

static esp_err_t post_update_check(httpd_req_t *r)
{
    updates_request_check();
    return send_text(r, "202 Accepted", "application/json", "{\"status\":\"checking\"}");
}
static esp_err_t post_update_install(httpd_req_t *r)
{
    std::string why;
    if (!updates_request_install(why)) return send_error(r, "409 Conflict", why);
    return send_text(r, "202 Accepted", "application/json", "{\"status\":\"installing\"}");
}

// The firmware file as the raw body
static esp_err_t post_update_upload(httpd_req_t *r)
{
    FirmwareWriter w;
    std::string e = w.begin(r->content_len);
    if (e.empty()) e = receive(r, [&](const uint8_t *d, size_t n) { return w.write(d, n); });
    if (e.empty()) e = w.finish();
    if (!e.empty()) {
        send_text(r, "400 Bad Request", "text/plain", e);
        return ESP_FAIL;            // closes the connection with the rest of the file unread
    }
    send_text(r, "200 OK", "text/plain", "Update successful");
    app_restart();
    return ESP_OK;
}

static esp_err_t get_ota_status(httpd_req_t *r)
{
    JsonDocument d;
    d["hasUpdateFile"] = storage_exists("update.bin");
    d["isUpdating"] = updates_busy();
    return send_json(r, d);
}
static esp_err_t post_ota_from_file(httpd_req_t *r)
{
    const std::string e = updates_from_card();
    if (!e.empty()) return send_error(r, "409 Conflict", e);
    send_ok(r);
    app_restart();
    return ESP_OK;
}

// ---- Files --------------------------------------------------------------------------
static std::string receive_file(httpd_req_t *r, const std::string &path)
{
    if (r->content_len > kMaxFile) return "the file is too large";
    const std::string part = path + ".part";
    FILE *f = fopen(part.c_str(), "wb");
    if (!f) return "the microSD card can't be written";
    std::string e = receive(r, [&](const uint8_t *d, size_t n) {
        return fwrite(d, 1, n, f) == n ? std::string() : std::string("the microSD card can't be written");
    });
    if (fclose(f) != 0 && e.empty()) e = "the microSD card can't be written";
    if (e.empty() && !storage_replace(part, path)) e = "the file could not be put in place";
    if (!e.empty()) unlink(part.c_str());
    return e;
}

static esp_err_t post_upload_file(httpd_req_t *r)
{
    std::string path;
    if (!storage_path(query(r, "name"), path)) return send_error(r, "400 Bad Request", "that file name can't be used");
    const std::string e = receive_file(r, path);
    if (!e.empty()) { send_error(r, "500 Internal Server Error", e); return ESP_FAIL; }
    return send_ok(r);
}

static esp_err_t post_upload_zip(httpd_req_t *r)
{
    const std::string zip = SD_ROOT "/upload.zip";
    std::string e = receive_file(r, zip);
    if (!e.empty()) { send_error(r, "500 Internal Server Error", e); return ESP_FAIL; }
    std::vector<std::string> files;
    e = zip_install(zip, files);
    unlink(zip.c_str());
    if (!e.empty()) return send_error(r, "400 Bad Request", e);
    JsonDocument d;
    d["success"] = true;
    JsonArray a = d["files"].to<JsonArray>();
    for (const auto &n : files) a.add(n);
    return send_json(r, d);
}

static esp_err_t get_list_files(httpd_req_t *r)
{
    JsonDocument d;
    JsonArray a = d.to<JsonArray>();
    for (const auto &f : storage_list()) {
        JsonObject o = a.add<JsonObject>();
        o["name"] = f.name;
        o["size"] = f.size;
    }
    return send_json(r, d);
}

static esp_err_t post_delete_file(httpd_req_t *r)
{
    JsonDocument d;
    std::string path;
    if (!read_json(r, d) || !storage_path(d["filename"] | "", path)) return send_error(r, "400 Bad Request", "invalid request");
    if (unlink(path.c_str()) != 0) return send_error(r, "404 Not Found", "File not found");
    return send_ok(r);
}

// ---- Start ----------------------------------------------------------------------------
template <esp_err_t (*Handler)(httpd_req_t *)> static esp_err_t guarded(httpd_req_t *r)
{
    return own_origin(r) ? Handler(r) : send_error(r, "403 Forbidden", "request from another site");
}

void web_begin()
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 10240;
    c.max_open_sockets = 11;
    c.max_uri_handlers = 32;
    c.lru_purge_enable = true;
    c.uri_match_fn = httpd_uri_match_wildcard;
    c.core_id = 0;
    c.send_wait_timeout = 3;
    if (httpd_start(&server, &c) != ESP_OK) {
        ESP_LOGE(TAG, "the web server did not start");
        return;
    }
    const struct { const char *uri; httpd_method_t method; esp_err_t (*fn)(httpd_req_t *); } routes[] = {
        { "/events", HTTP_GET, get_events },
        { "/diagnostics", HTTP_GET, get_json<json_diagnostics> },
        { "/api/device", HTTP_GET, get_json<json_device> },
        { "/api/config", HTTP_GET, get_json<json_config> },
        { "/api/update", HTTP_GET, get_json<updates_status> },
        { "/api/selftest", HTTP_GET, get_json<json_selftest> },
        { "/api/ota/status", HTTP_GET, get_ota_status },
        { "/list_files", HTTP_GET, get_list_files },
        { "/*", HTTP_GET, get_page },
        { "/*", HTTP_HEAD, get_page },
        { "/api/config", HTTP_POST, guarded<post_config> },
        { "/api/factory-reset", HTTP_POST, guarded<post_factory_reset> },
        { "/api/calibrate-pressure", HTTP_POST, guarded<post_calibrate_pressure> },
        { "/api/update/check", HTTP_POST, guarded<post_update_check> },
        { "/api/update/install", HTTP_POST, guarded<post_update_install> },
        { "/api/ota/update-from-file", HTTP_POST, guarded<post_ota_from_file> },
        { "/update/upload", HTTP_POST, guarded<post_update_upload> },
        { "/upload_file", HTTP_POST, guarded<post_upload_file> },
        { "/upload_zip", HTTP_POST, guarded<post_upload_zip> },
        { "/delete_file", HTTP_POST, guarded<post_delete_file> },
        { "/command", HTTP_POST, guarded<post_command> },
        { "/reboot", HTTP_POST, guarded<post_reboot> },
    };
    for (const auto &x : routes) {
        httpd_uri_t u = {};
        u.uri = x.uri;
        u.method = x.method;
        u.handler = x.fn;
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &u));
    }
}
