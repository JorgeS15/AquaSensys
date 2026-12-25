// config.json: what is accepted, what is refused, and a card coming from v3
#include <cmath>
#include <cstdio>
#include <fstream>
#include "config.hpp"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("  FAILED %s (line %d)\n", #c, __LINE__); failures++; } } while (0)

static std::string merge(Config &c, const char *json, bool web = true)
{
    JsonDocument d;
    if (deserializeJson(d, json)) return "bad test JSON";
    return config_merge(c, d.as<JsonVariantConst>(), web);
}

int main(int, char **argv)
{
    // The sample card of v3 loads as it is
    {
        std::ifstream f(argv[1]);
        JsonDocument d;
        CHECK(!deserializeJson(d, f));
        Config c;
        CHECK(config_merge(c, d.as<JsonVariantConst>(), false).empty());
        config_migrate(c, d.as<JsonVariantConst>());
        CHECK(c.config_version == CONFIG_SCHEMA_VERSION);
        CHECK(config_is_controller(c) && c.wifi_password == "wifi_password" && c.max_pressure == 3.5f);
        CHECK(c.auto_resume && c.motor_rated_current == 1.5f);
    }
    // Refused, and nothing half applied
    for (const char *bad : {
             "{\"min_pressure\":0.5}", "{\"min_pressure\":3.0,\"max_pressure\":3.1}", "{\"max_pressure\":9}",
             "{\"motor_rated_current\":16.5}", "{\"motor_rated_current\":0}", "{\"ramp_time_s\":5}",
             "{\"voltage_min\":250,\"voltage_max\":240}", "{\"ramp_start_angle\":170}", "[1]" }) {
        Config c;
        c.device_name = "same";
        CHECK(!merge(c, bad).empty());
        CHECK(c.min_pressure == 2.5f && c.max_pressure == 3.5f && c.motor_rated_current == 1.5f && c.device_name == "same");
    }
    // Every value the settings page can send reaches the C3 in a form it accepts
    {
        Config c;
        CHECK(merge(c, "{\"motor_rated_current\":5,\"current_sensor\":\"acs725_30a\",\"phase_order\":\"L1L3L2\","
                       "\"voltage_gain\":1.02,\"phase_shift_deg\":-3.5}").empty());
        const aqs_params_t p = config_motor_params(c, AQS_BOARD_C3);
        CHECK(aqs_params_valid(&p, AQS_BOARD_C3) && p.motor_current_cA == 500 && p.ramp_limit_cA == 1250 && p.sensor_mV_per_A_x100 == 4400);
        CHECK(p.phase_order == 2 && p.voltage_gain_permille == 1020 && p.phase_shift_cdeg == -350);
        CHECK(merge(c, "{\"pressure_sensor\":\"seeed_12bar\",\"max_pressure\":9}").empty());
        CHECK(fabsf(pressure_from_ratio(c, 0.5f) - 6.0f) < 0.01f);
    }
    // The same settings on a C1: its own sensor, no phase order. 16 A at most there, 5 A on a C3
    {
        Config c;
        const auto set = [&](const char *json, uint8_t board) {
            JsonDocument d;
            deserializeJson(d, json);
            return config_merge(c, d.as<JsonVariantConst>(), true, board);
        };
        CHECK(!set("{\"motor_rated_current\":16}", AQS_BOARD_C3).empty());
        CHECK(!set("{\"motor_rated_current\":0.5}", AQS_BOARD_C1).empty());
        CHECK(set("{\"motor_rated_current\":16,\"current_sensor\":\"acs725_30a\",\"phase_order\":\"L1L3L2\"}", AQS_BOARD_C1).empty());
        const aqs_params_t p = config_motor_params(c, AQS_BOARD_C1);
        CHECK(aqs_params_valid(&p, AQS_BOARD_C1) && p.motor_current_cA == 1600 && p.ramp_limit_cA == 4000);
        CHECK(p.sensor_mV_per_A_x100 == 2093 && p.sensor_range_cA == 6500 && p.phase_order == 0);
        const aqs_params_t wrong = config_motor_params(c, AQS_BOARD_C3);
        CHECK(!aqs_params_valid(&wrong, AQS_BOARD_C3));
        // A new unit's settings suit both
        const aqs_params_t d1 = config_motor_params(Config(), AQS_BOARD_C1), d3 = config_motor_params(Config(), AQS_BOARD_C3);
        CHECK(aqs_params_valid(&d1, AQS_BOARD_C1) && aqs_params_valid(&d3, AQS_BOARD_C3));
    }
    // Empty passwords from the page keep the stored ones; passwords never go out to it
    {
        Config c;
        c.wifi_password = "secret";
        CHECK(merge(c, "{\"wifi_password\":\"\"}").empty() && c.wifi_password == "secret");
        JsonDocument out;
        config_to_json(c, out, false);
        std::string s;
        serializeJson(out, s);
        CHECK(s.find("secret") == std::string::npos);
        // Saved and loaded again, nothing changes
        JsonDocument card;
        config_to_json(c, card, true);
        Config back;
        CHECK(config_merge(back, card.as<JsonVariantConst>(), false).empty());
        JsonDocument again;
        config_to_json(back, again, true);
        CHECK(card == again);
    }
    // An unplugged sensor is no reading, not zero bar
    CHECK(std::isnan(pressure_from_ratio(Config(), 0.0f)) && std::isnan(pressure_from_ratio(Config(), 1.0f)));
    CHECK(fabsf(pressure_from_ratio(Config(), 0.1f)) < 0.001f);

    printf("config: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
