#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

using std::string;

static string lower_trim(string s)
{
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == string::npos) return "";
    s = s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
    for (char &ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}

static bool has(const string &s, const char *part) { return s.find(part) != string::npos; }

// Loose input in, one of the known values out
static string norm_connection(const string &raw)
{
    string s;
    for (char ch : lower_trim(raw)) if (isdigit((unsigned char)ch) || ch == '.' || ch == '/') s += ch;
    return s == "1" || s == "1.0" || s == "1.00" ? "1" : "3/4";
}
static string norm_device_type(const string &raw) { return lower_trim(raw).rfind("m", 0) == 0 ? "M" : "C"; }
static string norm_pressure(const string &raw)
{
    const string s = lower_trim(raw);
    return s.rfind("seeed", 0) == 0 || has(s, "12") ? "seeed_12bar" : "fafeicy_5bar";
}
static string norm_flow(const string &raw) { return has(lower_trim(raw), "seeed") ? "seeed_g34" : "yf_b"; }
static string norm_units(const string &raw)
{
    const string s = lower_trim(raw);
    return s.rfind("imp", 0) == 0 || s == "us" ? "imperial" : "metric";
}
static string norm_current(const string &raw) { return has(lower_trim(raw), "30") ? "acs725_30a" : "acs725_20a"; }
static string norm_order(const string &raw)
{
    const string s = lower_trim(raw);
    return s == "l1l2l3" ? "L1L2L3" : s == "l1l3l2" ? "L1L3L2" : "any";
}

// [a-z0-9-], 32 at most: what MQTT topics, Home Assistant and mDNS all accept
static string norm_id(const string &raw)
{
    string out;
    for (char ch : lower_trim(raw)) {
        if (out.size() >= 32) break;
        if (isalnum((unsigned char)ch) && (unsigned char)ch < 128) out += ch;
        else if (!out.empty() && out.back() != '-') out += '-';
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

string config_merge(Config &target, JsonVariantConst d, bool from_web, uint8_t board)
{
    if (!d.is<JsonObjectConst>()) return "not a JSON object";
    Config c = target;

    auto str = [&](const char *k, string &v) { if (d[k].is<const char *>()) v = d[k].as<string>(); };
    auto secret = [&](const char *k, string &v) {
        if (d[k].is<const char *>() && !(from_web && d[k].as<string>().empty())) v = d[k].as<string>();
    };
    auto num = [&](const char *k, float &v) { if (d[k].is<float>()) v = d[k].as<float>(); };
    auto integer = [&](const char *k, int &v) { if (d[k].is<float>()) v = (int)lroundf(d[k].as<float>()); };
    auto flag = [&](const char *k, bool &v) { if (d[k].is<bool>()) v = d[k].as<bool>(); };
    auto pick = [&](const char *k, string &v, string (*norm)(const string &)) {
        if (d[k].is<const char *>()) v = norm(d[k].as<string>());
    };

    str("wifi_ssid", c.wifi_ssid);
    secret("wifi_password", c.wifi_password);
    str("mqtt_server", c.mqtt_server);
    integer("mqtt_port", c.mqtt_port);
    str("mqtt_user", c.mqtt_user);
    secret("mqtt_password", c.mqtt_password);

    num("min_pressure", c.min_pressure);
    num("max_pressure", c.max_pressure);
    num("pressure_offset", c.pressure_offset);
    num("pressure_in_offset", c.pressure_in_offset);
    num("pressure_out_offset", c.pressure_out_offset);
    flag("pressure_calibrated", c.pressure_calibrated);
    num("temp_offset", c.temp_offset);

    flag("dual_pressure_sensors", c.dual_pressure_sensors);
    flag("filter_alarm_enabled", c.filter_alarm_enabled);
    num("filter_dp_warning", c.filter_dp_warning);
    num("filter_min_flow_lpm", c.filter_min_flow_lpm);
    integer("filter_alarm_delay_s", c.filter_alarm_delay_s);

    integer("log_interval_minutes", c.log_interval_minutes);
    integer("update_check_hours", c.update_check_hours);

    pick("connection_size", c.connection_size, norm_connection);
    pick("device_type", c.device_type, norm_device_type);
    pick("pressure_sensor", c.pressure_sensor, norm_pressure);
    pick("flow_sensor", c.flow_sensor, norm_flow);
    pick("units", c.units, norm_units);
    pick("device_id", c.device_id, norm_id);
    str("device_name", c.device_name);
    if (c.device_name.size() > 48) c.device_name.resize(48);

    num("flow_k_factor", c.flow_k_factor);
    num("flow_k_offset", c.flow_k_offset);
    num("max_flow_lpm", c.max_flow_lpm);

    num("motor_rated_current", c.motor_rated_current);
    num("ramp_time_s", c.ramp_time_s);
    num("ramp_max_s", c.ramp_max_s);
    integer("ramp_start_angle", c.ramp_start_angle);
    num("ramp_current_limit", c.ramp_current_limit);
    integer("overload_class_s", c.overload_class_s);
    integer("max_phase_imbalance_pct", c.max_phase_imbalance_pct);
    integer("voltage_min", c.voltage_min);
    integer("voltage_max", c.voltage_max);
    pick("phase_order", c.phase_order, norm_order);
    pick("current_sensor", c.current_sensor, norm_current);
    num("voltage_gain", c.voltage_gain);
    num("phase_shift_deg", c.phase_shift_deg);
    flag("auto_resume", c.auto_resume);
    flag("check_sensor_supply", c.check_sensor_supply);
    integer("config_version", c.config_version);

    // Values with an obvious nearest good one are put right
    c.log_interval_minutes = std::clamp(c.log_interval_minutes, 0, 1440);
    c.update_check_hours = std::clamp(c.update_check_hours, 0, 720);
    c.filter_alarm_delay_s = std::clamp(c.filter_alarm_delay_s, 0, 3600);
    if (!(c.flow_k_factor > 0)) c.flow_k_factor = 0;
    if (!(c.max_flow_lpm > 0)) c.max_flow_lpm = 150;
    if (c.mqtt_port < 1 || c.mqtt_port > 65535) c.mqtt_port = 1883;

    // The rest is refused: these decide when the pump runs
    if (!(c.min_pressure >= 1.0f) || !(c.max_pressure >= c.min_pressure + 0.2f) ||
        c.max_pressure > config_pressure_fault_high(c))
        return "min_pressure must be at least 1 bar, and max_pressure at least 0.2 bar above it and within the sensor's range";
    for (float v : { c.pressure_offset, c.pressure_in_offset, c.pressure_out_offset, c.temp_offset })
        if (!std::isfinite(v) || fabsf(v) > 20) return "an offset is out of range";
    if (!(c.motor_rated_current >= 0.3f && c.motor_rated_current <= 16.0f) ||
        (board == AQS_BOARD_C3 && c.motor_rated_current > 5.0f) || (board == AQS_BOARD_C1 && c.motor_rated_current < 1.0f))
        return "motor_rated_current must be 0.3 to 5 A per phase on a C3, 1 to 16 A on a C1";
    if (!(c.ramp_time_s >= 0.2f && c.ramp_time_s <= 10) || !(c.ramp_max_s >= c.ramp_time_s + 0.5f && c.ramp_max_s <= 15))
        return "ramp_time_s must be 0.2 to 10 s, and ramp_max_s at least 0.5 s longer, up to 15 s";
    if (!(c.ramp_current_limit >= 0 && c.ramp_current_limit <= 50) || !(c.voltage_gain >= 0.7f && c.voltage_gain <= 1.3f) ||
        !(fabsf(c.phase_shift_deg) <= 30))
        return "ramp_current_limit, voltage_gain or phase_shift_deg is out of range";
    if (c.ramp_start_angle < 60 || c.ramp_start_angle > 140 || c.overload_class_s < 1 || c.overload_class_s > 20 ||
        c.max_phase_imbalance_pct < 0 || c.max_phase_imbalance_pct > 100 || c.voltage_min < 90 || c.voltage_max > 280)
        return "ramp_start_angle, overload_class_s, max_phase_imbalance_pct or a voltage limit is out of range";
    const auto fits = [&](uint8_t b) {
        const aqs_params_t p = config_motor_params(c, b);
        return aqs_params_valid(&p, b);
    };
    if (aqs_board(board) ? !fits(board) : !fits(AQS_BOARD_C3) && !fits(AQS_BOARD_C1))
        return "the motor settings don't fit together";

    target = c;
    return "";
}

bool config_migrate(Config &c, JsonVariantConst d)
{
    const int from = d["config_version"] | 1;
    if (from >= CONFIG_SCHEMA_VERSION) return false;
    // v3.4.10: the default of a value that no firmware used until then
    if (from < 4 && fabsf(c.temp_offset - 0.16f) < 0.0005f) c.temp_offset = 0;
    // v4: max_current and max_phase_imbalance are not carried over. The first
    // was the sum of the three phases, 15 A as delivered: read as a motor's
    // rated current it would switch the overload protection off. The current
    // offsets belonged to the old sensors.
    c.config_version = CONFIG_SCHEMA_VERSION;
    return true;
}

void config_to_json(const Config &c, JsonDocument &d, bool with_passwords)
{
    d["wifi_ssid"] = c.wifi_ssid;
    d["mqtt_server"] = c.mqtt_server;
    d["mqtt_port"] = c.mqtt_port;
    d["mqtt_user"] = c.mqtt_user;
    if (with_passwords) {
        d["wifi_password"] = c.wifi_password;
        d["mqtt_password"] = c.mqtt_password;
    }
    d["min_pressure"] = c.min_pressure;
    d["max_pressure"] = c.max_pressure;
    d["pressure_offset"] = c.pressure_offset;
    d["pressure_in_offset"] = c.pressure_in_offset;
    d["pressure_out_offset"] = c.pressure_out_offset;
    d["pressure_calibrated"] = c.pressure_calibrated;
    d["temp_offset"] = c.temp_offset;
    d["dual_pressure_sensors"] = c.dual_pressure_sensors;
    d["filter_alarm_enabled"] = c.filter_alarm_enabled;
    d["filter_dp_warning"] = c.filter_dp_warning;
    d["filter_min_flow_lpm"] = c.filter_min_flow_lpm;
    d["filter_alarm_delay_s"] = c.filter_alarm_delay_s;
    d["log_interval_minutes"] = c.log_interval_minutes;
    d["update_check_hours"] = c.update_check_hours;
    d["connection_size"] = c.connection_size;
    d["device_type"] = c.device_type;
    d["pressure_sensor"] = c.pressure_sensor;
    d["flow_sensor"] = c.flow_sensor;
    d["units"] = c.units;
    d["device_id"] = c.device_id;
    d["device_name"] = c.device_name;
    d["flow_k_factor"] = c.flow_k_factor;
    d["flow_k_offset"] = c.flow_k_offset;
    d["max_flow_lpm"] = c.max_flow_lpm;
    d["motor_rated_current"] = c.motor_rated_current;
    d["ramp_time_s"] = c.ramp_time_s;
    d["ramp_max_s"] = c.ramp_max_s;
    d["ramp_start_angle"] = c.ramp_start_angle;
    d["ramp_current_limit"] = c.ramp_current_limit;
    d["overload_class_s"] = c.overload_class_s;
    d["max_phase_imbalance_pct"] = c.max_phase_imbalance_pct;
    d["voltage_min"] = c.voltage_min;
    d["voltage_max"] = c.voltage_max;
    d["phase_order"] = c.phase_order;
    d["current_sensor"] = c.current_sensor;
    d["voltage_gain"] = c.voltage_gain;
    d["phase_shift_deg"] = c.phase_shift_deg;
    d["auto_resume"] = c.auto_resume;
    d["check_sensor_supply"] = c.check_sensor_supply;
    d["config_version"] = c.config_version;
}

bool config_is_controller(const Config &c) { return c.device_type != "M"; }
bool config_mqtt_ready(const Config &c) { return !c.mqtt_server.empty() && c.mqtt_server != "YOUR_MQTT_IP"; }

// F(Hz) = K * Q(L/min) + offset, from the sensors' datasheets
float config_flow_k(const Config &c)
{
    if (c.flow_k_factor > 0) return c.flow_k_factor;
    if (c.flow_sensor == "seeed_g34") return 5.5f;
    return c.connection_size == "1" ? 8.0f : 6.6f;
}
float config_flow_offset(const Config &c)
{
    if (c.flow_k_factor > 0) return c.flow_k_offset;
    return c.flow_sensor != "seeed_g34" && c.connection_size == "1" ? -4.0f : 0.0f;
}

float config_pressure_range(const Config &c) { return c.pressure_sensor == "seeed_12bar" ? 12.0f : 5.0f; }
float config_pressure_fault_high(const Config &c) { return c.pressure_sensor == "seeed_12bar" ? 11.5f : 5.0f; }

string config_device_id(const Config &c)
{
    return !c.device_id.empty() ? c.device_id : config_is_controller(c) ? "aquasensys" : "aquasensys-m";
}
const char *config_board_name(uint8_t board)
{
    return board == AQS_BOARD_C1 ? "C1" : board == AQS_BOARD_C3 ? "C3" : "C";
}
string config_device_name(const Config &c, uint8_t board)
{
    return !c.device_name.empty() ? c.device_name : string("AquaSensys ") + (config_is_controller(c) ? config_board_name(board) : "M");
}

aqs_params_t config_motor_params(const Config &c, uint8_t board)
{
    aqs_params_t p;
    aqs_params_default(&p, board);      // the C1's only current sensor among them
    const bool c1 = board == AQS_BOARD_C1;
    p.ramp_time_ms = (uint16_t)lroundf(c.ramp_time_s * 1000);
    p.ramp_max_ms = (uint16_t)lroundf(c.ramp_max_s * 1000);
    p.start_angle_deg = (uint8_t)c.ramp_start_angle;
    p.phase_order = c1 ? 0 : c.phase_order == "L1L2L3" ? 1 : c.phase_order == "L1L3L2" ? 2 : 0;
    p.motor_current_cA = (uint16_t)lroundf(c.motor_rated_current * 100);
    p.ramp_limit_cA = (uint16_t)lroundf((c.ramp_current_limit > 0 ? c.ramp_current_limit : 2.5f * c.motor_rated_current) * 100);
    p.overload_class_s = (uint8_t)c.overload_class_s;
    p.imbalance_pct = (uint8_t)c.max_phase_imbalance_pct;
    // A phase carries current from 15 % of the rated one, and at least what
    // stands out from the noise: 0.15 A, 0.4 A on the C1's larger sensor
    p.min_current_cA = std::max<uint16_t>(c1 ? 40 : 15, p.motor_current_cA * 15 / 100);
    p.voltage_min_V = (uint16_t)c.voltage_min;
    p.voltage_max_V = (uint16_t)c.voltage_max;
    if (!c1 && c.current_sensor == "acs725_30a") {
        p.sensor_mV_per_A_x100 = 4400;
        p.sensor_range_cA = 3000;
    }
    p.voltage_gain_permille = (uint16_t)lroundf(c.voltage_gain * 1000);
    p.phase_shift_cdeg = (int16_t)lroundf(c.phase_shift_deg * 100);
    return p;
}

float pressure_from_ratio(const Config &c, float ratio)
{
    // Both sensors give 10 % to 90 % of their supply over their range
    if (!(ratio > 0.06f && ratio < 0.97f)) return NAN;
    return (ratio - 0.1f) / 0.8f * config_pressure_range(c);
}

float flow_from_pulses(const Config &c, uint32_t pulses, uint32_t elapsed_ms)
{
    if (!pulses || !elapsed_ms) return 0;
    const float hz = pulses * 1000.0f / elapsed_ms;
    return std::max(0.0f, (hz - config_flow_offset(c)) / config_flow_k(c));
}
