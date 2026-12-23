#include "net.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "storage.hpp"

static const char *TAG = "net";
static esp_netif_t *netif;
static std::atomic<bool> connected{false};
static std::atomic<uint32_t> since{0};
static bool ap_mode;
static std::string ap_name;
static esp_timer_handle_t retry;
static int failures;

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

static void copy_to(uint8_t *to, size_t room, const std::string &from)
{
    memcpy(to, from.data(), std::min(room, from.size()));
}

static void on_event(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (connected.exchange(false)) ESP_LOGW(TAG, "connection lost (reason %d)",
                                               ((wifi_event_sta_disconnected_t *)data)->reason);
        // At once the first time, then every 15 s. Each try scans all channels
        // again and takes the strongest access point with this name.
        const uint64_t wait_us = failures++ == 0 ? 500000 : 15000000;
        esp_timer_stop(retry);
        esp_timer_start_once(retry, wait_us);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        failures = 0;
        since = now_ms();
        connected = true;
        ESP_LOGI(TAG, "connected, " IPSTR, IP2STR(&((ip_event_got_ip_t *)data)->ip_info.ip));
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        connected = false;
    }
}

void net_begin()
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    const Config c = config_get();
    ap_mode = c.wifi_ssid.empty();
    netif = ap_mode ? esp_netif_create_default_wifi_ap() : esp_netif_create_default_wifi_sta();
    const std::string host = config_device_id(c);
    esp_netif_set_hostname(netif, host.c_str());

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));    // config.json has it
    wifi_config_t w = {};

    if (ap_mode) {
        uint8_t m[6];
        esp_read_mac(m, ESP_MAC_WIFI_STA);
        char name[32];
        snprintf(name, sizeof name, "AquaSensys-%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
        ap_name = name;
        copy_to(w.ap.ssid, sizeof w.ap.ssid, ap_name);
        w.ap.ssid_len = (uint8_t)ap_name.size();
        w.ap.authmode = WIFI_AUTH_OPEN;
        w.ap.max_connection = 4;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &w));
        ESP_ERROR_CHECK(esp_wifi_start());
        ESP_LOGW(TAG, "no Wi-Fi configured: join %s and open http://192.168.4.1", name);
        return;
    }

    const esp_timer_create_args_t t = {
        .callback = [](void *) { esp_wifi_connect(); }, .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK, .name = "wifi retry", .skip_unhandled_events = true };
    ESP_ERROR_CHECK(esp_timer_create(&t, &retry));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, nullptr));

    copy_to(w.sta.ssid, sizeof w.sta.ssid, c.wifi_ssid);
    copy_to(w.sta.password, sizeof w.sta.password, c.wifi_password);
    w.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    w.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &w));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);      // mains powered; quicker pages

    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(host.c_str());
        mdns_instance_name_set(config_device_name(c).c_str());
        mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
    }
}

bool net_connected() { return connected; }
uint32_t net_connected_for_ms() { return connected ? std::max<uint32_t>(1, now_ms() - since) : 0; }

NetState net_state()
{
    NetState s;
    s.ap = ap_mode;
    s.connected = connected;
    s.ap_ssid = ap_name;
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    char buf[24];
    snprintf(buf, sizeof buf, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    s.mac = buf;
    esp_netif_ip_info_t ip;
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
        snprintf(buf, sizeof buf, IPSTR, IP2STR(&ip.ip));
        s.ip = buf;
    }
    if (ap_mode) {
        wifi_sta_list_t l;
        if (esp_wifi_ap_get_sta_list(&l) == ESP_OK) s.ap_clients = l.num;
    } else {
        s.ssid = config_get().wifi_ssid;
        wifi_ap_record_t a;
        if (s.connected && esp_wifi_sta_get_ap_info(&a) == ESP_OK) s.rssi = a.rssi;
    }
    return s;
}
