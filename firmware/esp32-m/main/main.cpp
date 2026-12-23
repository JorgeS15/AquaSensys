/*
 * AquaSensys v4, Monitor Board (ESP32).
 *
 * Tasks: "control" (core 1, highest) drives the pump and never waits for the
 * card or the network; "sensors" (core 1) reads the ADC; this one does the
 * once-a-second work; the web server, MQTT and updates have their own.
 */
#include <atomic>
#include <cmath>
#include <cstring>
#include "app.hpp"
#include "board.hpp"
#include "control.hpp"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "mqtt.hpp"
#include "net.hpp"
#include "nvs_flash.h"
#include "sensors.hpp"
#include "storage.hpp"
#include "updates.hpp"
#include "web.hpp"

static const char *TAG = "main";
static std::atomic<bool> restart_wanted{false};
static std::atomic<uint32_t> motor_seconds_before{0};
static std::atomic<const char *> filter_state{"off"};
static led_strip_handle_t led;

const char *app_version() { return esp_app_get_description()->version; }
int app_build() { return AQS_BUILD_NUMBER; }
uint32_t app_uptime_s() { return (uint32_t)(esp_timer_get_time() / 1000000); }
uint32_t app_motor_seconds() { return motor_seconds_before + control_state().motor_seconds; }
void app_restart() { restart_wanted = true; }
const char *app_filter_state() { return filter_state; }

const char *app_reset_reason()
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power_on";
    case ESP_RST_EXT:      return "reset_pin";
    case ESP_RST_SW:       return "restart";
    case ESP_RST_PANIC:    return "crash";
    case ESP_RST_INT_WDT:  return "interrupt_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT:      return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    default:               return "unknown";
    }
}

void board_safe_outputs()
{
    const gpio_num_t low[] = { PIN_C3_ENABLE, PIN_RELAY, PIN_OUT1, PIN_OUT2 };
    const gpio_num_t high[] = { PIN_C3_RESET, PIN_SD_CS, PIN_ADC_CS };
    for (gpio_num_t p : low) {
        gpio_set_level(p, 0);
        gpio_set_direction(p, GPIO_MODE_OUTPUT);
    }
    for (gpio_num_t p : high) {
        gpio_set_level(p, 1);
        gpio_set_direction(p, GPIO_MODE_OUTPUT);
    }
    gpio_set_direction(PIN_C3_BOOT0, GPIO_MODE_INPUT);      // pulled down on the board
}

// ---- LED: the colours v3 used ----------------------------------------------------
static void led_begin()
{
    led_strip_config_t strip = {};
    strip.strip_gpio_num = PIN_LED;
    strip.max_leds = 1;
    strip.led_model = LED_MODEL_WS2812;
    led_strip_rmt_config_t rmt = {};
    rmt.resolution_hz = 10000000;
    if (led_strip_new_rmt_device(&strip, &rmt, &led) != ESP_OK) led = nullptr;
}

static void led_update()
{
    static uint32_t shown = 0xFFFFFFFF;
    const ControlState s = control_state();
    const uint32_t t = (uint32_t)(esp_timer_get_time() / 1000) % 1000;
    uint32_t c = 0;
    if (s.error || !config_usable()) c = t < 500 ? 0x400000 : 0;    // a fault: red, blinking
    else if (!s.controller)          c = t < 50 ? 0x004000 : 0;     // a Monitor: green flash
    else if (!s.main)                c = 0x400000;                  // switched off: red
    else if (s.motor)                c = 0x000040;                  // pump on: blue
    else if (s.manual)               c = 0x401000;                  // manual, pump off: yellow
    else                             c = t < 50 ? 0x004000 : 0;     // automatic, waiting: green flash
    if (!led || c == shown) return;
    shown = c;
    led_strip_set_pixel(led, 0, (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
    led_strip_refresh(led);
}

// ---- Clogged filter ------------------------------------------------------------------
// The drop only says something with water moving, and must last to count
static void filter_update()
{
    static bool clogged;
    static uint32_t since;
    const Config c = config_get();
    const Readings r = sensors_get();
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (!c.dual_pressure_sensors || !c.filter_alarm_enabled) {
        clogged = false;
        since = 0;
        filter_state = "off";
        return;
    }
    if (std::isnan(r.pressure_in) || std::isnan(r.pressure_out)) {
        since = 0;
        filter_state = "no_reading";
        return;
    }
    if (!r.flow_valid || r.flow < c.filter_min_flow_lpm) {
        since = 0;
        filter_state = clogged ? "clogged" : "no_flow";
        return;
    }
    const bool high = r.pressure_in - r.pressure_out >= c.filter_dp_warning;
    if (high == clogged) since = 0;
    else if (!since) since = now | 1;
    else if (now - since >= (uint32_t)c.filter_alarm_delay_s * 1000) {
        clogged = high;
        since = 0;
    }
    filter_state = clogged ? "clogged" : "ok";
}

// ---- Card: run time and log --------------------------------------------------------------
static void runtime_load()
{
    JsonDocument d;
    if (deserializeJson(d, storage_read("runtime.json", 256)) == DeserializationError::Ok)
        motor_seconds_before = d["motor_runtime_s"] | 0u;
}
static void runtime_save()
{
    static uint32_t saved = 0;
    const uint32_t total = app_motor_seconds();
    if (total == saved || total == motor_seconds_before) return;
    JsonDocument d;
    d["motor_runtime_s"] = total;
    std::string s;
    serializeJson(d, s);
    if (storage_write("runtime.json", s)) saved = total;
}
static void log_line()
{
    const Readings r = sensors_get();
    const ControlState s = control_state();
    float a[3] = {};
    if (s.telemetry_ok) for (int i = 0; i < 3; i++) a[i] = s.telemetry.current_cA[i] / 100.0f;
    char line[160];
    snprintf(line, sizeof line, "%lu,%.3f,%.3f,%.2f,%.2f,%.2f,%.2f,%s", (unsigned long)app_uptime_s(),
             r.pressure_in, r.pressure_out, r.flow, a[0], a[1], a[2], s.motor ? "ON" : "OFF");
    storage_append("log.csv", line, "uptime_s,pressureIn,pressureOut,flow,currentL1,currentL2,currentL3,motor");
}

static void restart_now()
{
    ESP_LOGW(TAG, "restarting");
    vTaskDelay(pdMS_TO_TICKS(800));         // lets the answer reach the browser
    control_hold(true);
    runtime_save();
    gpio_set_level(PIN_C3_ENABLE, 0);
    esp_restart();
}

static void every_second(uint32_t n)
{
    filter_update();
    if (web_has_listeners()) {
        JsonDocument d;
        json_update(d);
        web_event("update", d);
        if (n % 5 == 0) {
            JsonDocument g;
            json_diagnostics(g);
            web_event("diagnostics", g);
        }
        if (n % 10 == 0) {
            JsonDocument g;
            json_debug(g);
            web_event("debug", g);
        }
    }
    mqtt_publish_state();
    if (updates_take_changed()) mqtt_publish_update();
    if (n % 300 == 0) runtime_save();
    const int every = config_get().log_interval_minutes;
    if (every > 0 && n % ((uint32_t)every * 60) == 0) log_line();
}

extern "C" void app_main()
{
    board_safe_outputs();
    ESP_LOGI(TAG, "AquaSensys %s (build %d), reset reason: %s", app_version(), app_build(), app_reset_reason());

    if (esp_err_t e = nvs_flash_init(); e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    storage_begin();
    config_load();
    runtime_load();
    sensors_begin();
    const esp_reset_reason_t why = esp_reset_reason();
    control_begin(why == ESP_RST_POWERON || why == ESP_RST_SW);
    led_begin();
    net_begin();
    updates_begin();
    web_begin();
    mqtt_begin();

    esp_task_wdt_add(nullptr);
    uint32_t last = app_uptime_s(), n = 0;
    for (;;) {
        esp_task_wdt_reset();
        led_update();
        if (restart_wanted) restart_now();
        if (app_uptime_s() != last) {
            last = app_uptime_s();
            every_second(++n);
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}
