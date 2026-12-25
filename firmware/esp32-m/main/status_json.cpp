#include <cmath>
#include <cstring>
#include "app.hpp"
#include "control.hpp"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "mqtt.hpp"
#include "net.hpp"
#include "sensors.hpp"
#include "storage.hpp"

static float round_to(float v, float step) { return std::isfinite(v) ? roundf(v / step) * step : v; }

static const struct { uint16_t bit; const char *name; } kFaults[] = {
    { AQS_FAULT_LINK, "link" }, { AQS_FAULT_ENABLE_LOST, "enable_lost" }, { AQS_FAULT_PHASE_LOSS, "phase_loss" },
    { AQS_FAULT_VOLTAGE, "voltage" }, { AQS_FAULT_SEQUENCE, "phase_sequence" }, { AQS_FAULT_OVERLOAD, "overload" },
    { AQS_FAULT_LOCKED_ROTOR, "locked_rotor" }, { AQS_FAULT_IMBALANCE, "imbalance" },
    { AQS_FAULT_RAMP_TIMEOUT, "ramp_timeout" }, { AQS_FAULT_BYPASS, "bypass" },
    { AQS_FAULT_CURRENT_OFF, "current_when_off" }, { AQS_FAULT_SENSOR, "current_sensor" },
    { AQS_FAULT_NO_MOTOR, "no_motor" }, { AQS_FAULT_INTERNAL, "c3_internal" },
};

static void add_faults(JsonDocument &d, const char *key, const ControlState &s)
{
    JsonArray a = d[key].to<JsonArray>();
    for (const auto &f : kFaults) if (s.c3_faults & f.bit) a.add(f.name);
    if (s.link_fault != C3Link::Fault::None) a.add(control_link_fault_name(s.link_fault));
}

// 1 on a C1, 3 on a C3 and while the board is unknown
static int phases(const ControlState &s)
{
    const aqs_board_t *b = aqs_board(s.info.board);
    return b ? b->phases : 3;
}

static float amps(const ControlState &s, int i) { return s.telemetry_ok ? s.telemetry.current_cA[i] / 100.0f : NAN; }
static float volts(const ControlState &s, int i) { return s.telemetry_ok ? s.telemetry.voltage_dV[i] / 10.0f : NAN; }

static float board_temp(const ControlState &s)
{
    return s.telemetry_ok && s.telemetry.board_temp_dC != AQS_TEMP_NONE ? s.telemetry.board_temp_dC / 10.0f : NAN;
}

void json_update(JsonDocument &d)
{
    const Config c = config_get();
    const Readings r = sensors_get();
    const ControlState s = control_state();
    d["pressure"] = round_to(r.pressure_in, 0.01f);
    d["dualPressure"] = c.dual_pressure_sensors;
    if (c.dual_pressure_sensors) {
        d["pressureOut"] = round_to(r.pressure_out, 0.01f);
        d["filterStatus"] = app_filter_state();
    }
    d["temperature"] = round_to(r.water, 0.1f);
    d["ambientTemp"] = round_to(r.ambient, 0.1f);
    d["flow"] = round_to(r.flow, 0.1f);
    d["deviceType"] = c.device_type;
    d["connectionSize"] = c.connection_size;
    d["error"] = s.error || !config_usable();
    d["fault"] = config_usable() ? pump_fault_name(s.fault) : "config";
    if (!config_usable()) d["configProblem"] = config_problem();
    if (config_is_controller(c)) {
        d["motor"] = s.motor;
        d["manualOverride"] = s.manual;
        d["mainSwitch"] = s.main;
        d["motorState"] = control_phase_name(s);
        d["c3Update"] = control_update_name(s.update);
        add_faults(d, "motorFaults", s);
    }
}

void json_diagnostics(JsonDocument &d)
{
    const Config c = config_get();
    const Readings r = sensors_get();
    const ControlState s = control_state();
    const NetState n = net_state();
    float total = 0;
    static const char *const cur[] = { "current_l1", "current_l2", "current_l3" };
    static const char *const vol[] = { "voltage_l1", "voltage_l2", "voltage_l3" };
    for (int i = 0; i < 3; i++) {
        const bool there = i < phases(s);
        d[cur[i]] = there ? amps(s, i) : NAN;
        d[vol[i]] = there ? volts(s, i) : NAN;
        if (there) total += amps(s, i);
    }
    d["current_total"] = total;
    d["frequency"] = s.telemetry_ok ? s.telemetry.frequency_cHz / 100.0f : NAN;
    d["overload_pct"] = s.telemetry_ok ? s.telemetry.overload_pct : 0;
    d["temp_ambient"] = round_to(r.ambient, 0.1f);
    d["temp_water"] = round_to(r.water, 0.1f);
    d["pressure_in"] = round_to(r.pressure_in, 0.01f);
    d["pressure_out"] = round_to(r.pressure_out, 0.01f);
    d["dual_pressure"] = c.dual_pressure_sensors;
    d["sensor_supply_ok"] = r.supply_ok;
    d["uptime"] = app_uptime_s();
    d["free_heap"] = d["heap"] = esp_get_free_heap_size();
    d["wifi_rssi"] = n.rssi;
    d["flow_rejected"] = r.flow_rejected;
    d["reset_reason"] = app_reset_reason();
    d["sd_status"] = storage_info().mounted ? "ok" : "none";
    if (config_is_controller(c)) {
        d["motor_runtime_s"] = app_motor_seconds();
        d["motor_state"] = control_phase_name(s);
        d["c3_online"] = s.c3_online;
        d["phases"] = phases(s);
        if (aqs_board(s.info.board)) d["c3_board"] = config_board_name(s.info.board);
        d["temp_c3"] = round_to(board_temp(s), 0.1f);
        if (s.c3_responding) {
            char v[16];
            snprintf(v, sizeof v, "%u.%u.%u", s.info.fw_major, s.info.fw_minor, s.info.fw_patch);
            d["c3_version"] = v;
        }
        d["c3_update"] = control_update_name(s.update);
        if (*s.update_error) d["c3_update_error"] = s.update_error;
        d["phase_order"] = s.telemetry_ok && phases(s) == 3 ? ((s.status.flags & AQS_FLAG_REVERSED) ? "L1L3L2" : "L1L2L3") : nullptr;
        d["mains_ok"] = (s.status.flags & AQS_FLAG_MAINS_OK) != 0;
        d["bad_frames"] = s.bad_frames;
        d["links_lost"] = s.links_lost;
        add_faults(d, "motor_faults", s);
    }
}

void json_debug(JsonDocument &d)
{
    const Config c = config_get();
    const Readings r = sensors_get();
    const NetState n = net_state();
    const SdInfo &sd = storage_info();
    json_diagnostics(d);
    d["sd_detected"] = sd.mounted;
    d["sd_type"] = sd.type;
    d["sd_size"] = sd.bytes;
    d["sd_files"] = storage_list().size();
    static const char *const raw[] = { "adc_ch0", "adc_ch1", "adc_ch2", "adc_ch3" };
    static const char *const volt[] = { "volt_ch0", "volt_ch1", "volt_ch2", "volt_ch3" };
    for (int i = 0; i < 4; i++) {
        d[raw[i]] = r.raw[i];
        d[volt[i]] = r.raw[i] * 5.0f / 4096;
    }
    d["mcp_vref"] = 5.0f;
    d["cal_press_in"] = c.pressure_in_offset;
    d["cal_press_out"] = c.pressure_out_offset;
    d["cpu_freq"] = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    d["wifi_connected"] = n.connected;
    d["wifi_ssid"] = n.ap ? n.ap_ssid : n.ssid;
    d["wifi_ip"] = n.ip;
    d["mqtt_connected"] = mqtt_connected();
    d["mqtt_server"] = c.mqtt_server;
    d["mqtt_port"] = c.mqtt_port;
    d["device_type"] = c.device_type;
    d["connection_size"] = c.connection_size;
    d["flow_k_factor"] = config_flow_k(c);
    d["flow_k_offset"] = config_flow_offset(c);
    d["flow_pulses"] = r.flow_pulses;
    const ControlState s = control_state();
    d["error"] = s.error;
    d["fault"] = pump_fault_name(s.fault);
    if (s.controller) {
        d["motor"] = s.motor;
        d["main_switch"] = s.main;
        d["manual_override"] = s.manual;
    }
}

void json_device(JsonDocument &d)
{
    const Config c = config_get();
    const bool ctl = config_is_controller(c);
    const uint8_t board = control_state().info.board;
    d["display_name"] = d["name"] = config_device_name(c, board);
    d["model"] = ctl ? std::string("AquaSensys ") + config_board_name(board) : "AquaSensys Monitor";
    d["id"] = config_device_id(c);
    d["version"] = app_version();
    d["reset_reason"] = app_reset_reason();
    d["device_type"] = c.device_type;
    d["connection_size"] = c.connection_size;
}

void json_config(JsonDocument &d)
{
    const Config c = config_get();
    config_to_json(c, d, false);
    d["flow_k_factor_effective"] = config_flow_k(c);
    d["flow_k_offset_effective"] = config_flow_offset(c);
    const aqs_board_t *b = aqs_board(control_state().info.board);
    if (b) d["board"] = config_board_name(b->id);
    d["usable"] = config_usable();
    d["problem"] = config_problem();
}

void json_selftest(JsonDocument &d)
{
    const Readings r = sensors_get();
    const NetState n = net_state();
    const Config c = config_get();
    const SdInfo &info = storage_info();

    JsonObject fw = d["firmware"].to<JsonObject>();
    fw["version"] = app_version();
    fw["build"] = app_build();
    fw["model"] = config_is_controller(c) ? std::string("AquaSensys ") + config_board_name(control_state().info.board)
                                          : "AquaSensys Monitor";
    fw["id"] = config_device_id(c);
    fw["device_type"] = c.device_type;
    fw["partition"] = esp_ota_get_running_partition()->label;
    fw["sdk"] = esp_get_idf_version();

    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint32_t flash = 0;
    esp_flash_get_size(nullptr, &flash);
    JsonObject chip = d["chip"].to<JsonObject>();
    chip["model"] = CONFIG_IDF_TARGET;
    chip["revision"] = ci.revision / 100.0f;
    chip["cores"] = ci.cores;
    chip["cpu_mhz"] = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    chip["flash_mb"] = flash >> 20;
    chip["mac"] = n.mac;
    chip["uptime_s"] = app_uptime_s();
    chip["reset_reason"] = app_reset_reason();
    chip["free_heap"] = esp_get_free_heap_size();
    chip["min_free_heap"] = esp_get_minimum_free_heap_size();

    JsonObject net = d["network"].to<JsonObject>();
    net["mode"] = n.ap ? "ap" : "station";
    if (n.ap) {
        net["ap_ssid"] = n.ap_ssid;
        net["ap_ip"] = n.ip;
        net["ap_clients"] = n.ap_clients;
    }
    net["wifi_configured"] = !c.wifi_ssid.empty();
    net["wifi_ssid"] = c.wifi_ssid;
    net["wifi_connected"] = n.connected;
    net["ip"] = n.ip;
    net["rssi"] = n.rssi;

    JsonObject sd = d["sd"].to<JsonObject>();
    sd["mounted"] = info.mounted;
    sd["type"] = info.type;
    sd["size_mb"] = (uint32_t)(info.bytes >> 20);
    sd["index_html"] = storage_exists("index.html");
    sd["config_json"] = storage_exists("config.json");
    sd["config_problem"] = config_problem();
    const std::string ui = storage_read("ui_version.txt", 32);
    if (ui.empty()) sd["ui_version"] = nullptr;
    else sd["ui_version"] = ui;

    static const char *const names[] = { "ambient_temp", "pressure_out", "pressure_in", "water_temp" };
    JsonObject adc = d["adc"].to<JsonObject>();
    JsonArray ch = adc["channels"].to<JsonArray>();
    bool all_low = true, all_high = true;
    for (int i = 0; i < 4; i++) {
        JsonObject o = ch.add<JsonObject>();
        o["ch"] = i;
        o["name"] = names[i];
        o["raw"] = r.raw[i];
        o["v"] = r.raw[i] * 5.0f / 4096;
        all_low = all_low && r.raw[i] == 0;
        all_high = all_high && r.raw[i] == 4095;
    }
    adc["status"] = all_low ? "no_response_low" : all_high ? "no_response_high" : "responding";

    JsonObject x = d["sensors"].to<JsonObject>();
    x["pressure_in"] = r.pressure_in;
    x["pressure_out"] = r.pressure_out;
    x["water_temp"] = r.water;
    x["ambient_temp"] = r.ambient;
    x["supply_ok"] = r.supply_ok;
    x["flow_lpm"] = r.flow;
    x["flow_pulses"] = r.flow_pulses;
    x["flow_rejected"] = r.flow_rejected;

    JsonDocument diag;
    json_diagnostics(diag);
    JsonObject c3 = d["c3"].to<JsonObject>();
    for (const char *k : { "motor_state", "c3_online", "c3_board", "c3_version", "c3_update", "c3_update_error", "mains_ok",
                           "phase_order", "temp_c3", "frequency", "voltage_l1", "voltage_l2", "voltage_l3",
                           "current_l1", "current_l2", "current_l3", "motor_faults", "bad_frames", "links_lost" })
        if (!diag[k].isUnbound()) c3[k] = diag[k];
}

void json_mqtt(JsonDocument &d)
{
    const Config c = config_get();
    const Readings r = sensors_get();
    const ControlState s = control_state();
    d["pressure"] = round_to(r.pressure_in, 0.01f);
    d["temperature"] = round_to(r.water, 0.1f);
    d["flow"] = round_to(r.flow, 0.1f);
    if (c.dual_pressure_sensors) {
        d["pressure_out"] = round_to(r.pressure_out, 0.01f);
        d["filter_dp"] = round_to(r.pressure_in - r.pressure_out, 0.01f);
        if (c.filter_alarm_enabled) d["filter_clogged"] = !strcmp(app_filter_state(), "clogged") ? "ON" : "OFF";
    }
    if (config_is_controller(c)) {
        d["motor"] = s.motor ? "ON" : "OFF";
        d["override"] = s.manual ? "ON" : "OFF";
        d["main"] = s.main ? "ON" : "OFF";
        d["c3_temperature"] = round_to(board_temp(s), 0.1f);
        float current = 0, voltage = 0;
        for (int i = 0; i < phases(s); i++) {
            current += amps(s, i) / phases(s);
            voltage += volts(s, i) / phases(s);
        }
        d["current"] = round_to(current, 0.01f);
        d["voltage"] = round_to(voltage, 0.1f);
    }
    d["error"] = s.error || !config_usable() ? "ON" : "OFF";
    d["fault"] = config_usable() ? pump_fault_name(s.fault) : "config";
    d["uptime"] = app_uptime_s();
    d["free_heap"] = esp_get_free_heap_size();
    d["wifi_rssi"] = net_state().rssi;
    d["reset_reason"] = app_reset_reason();
}
