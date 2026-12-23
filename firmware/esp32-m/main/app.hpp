/* What the modules share: versions, restarts, the state of the unit as JSON */
#pragma once
#include <ArduinoJson.h>

const char *app_version();              // "4.0.0"
int         app_build();                // CI run number, 0 = local build
const char *app_reset_reason();
uint32_t    app_uptime_s();
uint32_t    app_motor_seconds();        // over the unit's life
void        app_restart();              // soon, with the pump stopped first

// "off", "no_reading", "no_flow", "ok" or "clogged"
const char *app_filter_state();

// status_json.cpp
void json_update(JsonDocument &d);          // dashboard, SSE "update"
void json_diagnostics(JsonDocument &d);     // SSE "diagnostics" and /diagnostics
void json_debug(JsonDocument &d);           // SSE "debug"
void json_device(JsonDocument &d);
void json_config(JsonDocument &d);
void json_selftest(JsonDocument &d);
void json_mqtt(JsonDocument &d);
