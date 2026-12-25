/*
 * config.json: everything that may differ between units. The keys v3 had keep
 * their names and meaning, except the current protection (see config.cpp).
 * No ESP-IDF in here: the host tests run it too.
 */
#pragma once
#include <string>
#include <ArduinoJson.h>
#include "aqs_link.h"

constexpr int CONFIG_SCHEMA_VERSION = 5;    // 5 = v4.0.0

struct Config {
    std::string wifi_ssid, wifi_password;
    std::string mqtt_server = "YOUR_MQTT_IP", mqtt_user = "YOUR_MQTT_USER", mqtt_password = "YOUR_MQTT_PASSWORD";
    int   mqtt_port = 1883;

    float min_pressure = 2.5f, max_pressure = 3.5f;     // bar
    float pressure_offset = 0, pressure_in_offset = 0, pressure_out_offset = 0;
    bool  pressure_calibrated = false;
    float temp_offset = 0;

    bool  dual_pressure_sensors = false;
    bool  filter_alarm_enabled = true;
    float filter_dp_warning = 0.5f;
    float filter_min_flow_lpm = 5.0f;
    int   filter_alarm_delay_s = 30;

    int   log_interval_minutes = 5;                     // 0 = off
    int   update_check_hours = 12;                      // 0 = only when asked

    std::string connection_size = "3/4";                // or "1"
    std::string device_type = "C";                      // C = Controller, M = Monitor
    std::string pressure_sensor = "fafeicy_5bar";       // or "seeed_12bar"
    std::string flow_sensor = "yf_b";                   // or "seeed_g34"
    std::string units = "metric";
    std::string device_id, device_name;                 // empty = from the device type

    float flow_k_factor = 0, flow_k_offset = 0;         // 0 = from the sensor and the size
    float max_flow_lpm = 150;

    // Motor, new in v4. Sent to the Control Board, which stores nothing.
    float motor_rated_current = 1.5f;                   // A per phase, from the motor's plate
    float ramp_time_s = 1.5f;
    float ramp_max_s = 5.0f;
    int   ramp_start_angle = 120;                       // degrees; higher = softer
    float ramp_current_limit = 0;                       // A per phase, 0 = 2.5 x the rated current
    int   overload_class_s = 5;
    int   max_phase_imbalance_pct = 30;
    int   voltage_min = 195, voltage_max = 260;         // V, phase to neutral
    std::string phase_order = "any";                    // "any", "L1L2L3" or "L1L3L2"; C3 only
    std::string current_sensor = "acs725_20a";          // or "acs725_30a"; C3 only, the C1 has one kind
    float voltage_gain = 1.0f;                          // calibration against a multimeter
    float phase_shift_deg = 0;                          // calibration of the firing angle
    bool  auto_resume = true;                           // back on by itself after a power cut
    bool  check_sensor_supply = true;

    int   config_version = CONFIG_SCHEMA_VERSION;
};

// Merges a document into c; keys that are missing keep their value. from_web
// ignores empty passwords, which the settings page sends when unchanged.
// Returns an empty string, or what is wrong; c is then left as it was.
// The motor must suit the board; with an unknown one, either of them.
std::string config_merge(Config &c, JsonVariantConst doc, bool from_web, uint8_t board = AQS_BOARD_UNKNOWN);
// Brings a config.json of an older firmware up to date. True if it changed.
bool config_migrate(Config &c, JsonVariantConst doc);
void config_to_json(const Config &c, JsonDocument &doc, bool with_passwords);

bool  config_is_controller(const Config &c);
bool  config_mqtt_ready(const Config &c);
float config_flow_k(const Config &c);
float config_flow_offset(const Config &c);
float config_pressure_range(const Config &c);
float config_pressure_fault_high(const Config &c);
std::string config_device_id(const Config &c);
std::string config_device_name(const Config &c, uint8_t board = AQS_BOARD_UNKNOWN);
const char *config_board_name(uint8_t board);           // "C1", "C3", or "C" while unknown
aqs_params_t config_motor_params(const Config &c, uint8_t board);

// Fraction of the sensor supply at its output -> bar; NAN if it can't be a
// working sensor (unplugged, shorted)
float pressure_from_ratio(const Config &c, float ratio);
float flow_from_pulses(const Config &c, uint32_t pulses, uint32_t elapsed_ms);
