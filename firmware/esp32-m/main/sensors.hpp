/* Pressures, temperatures and flow. Runs in its own task, so that a slow
 * microSD card on the same bus never holds the pump control up. */
#pragma once
#include <cstdint>

struct Readings {
    float pressure_in = 0, pressure_out = 0;    // bar, NAN = no reading
    float water = 0, ambient = 0;               // degrees C, NAN = no reading
    float flow = 0;                             // L/min, the last good one
    bool  flow_valid = true;                    // false: the last sample was implausible
    bool  supply_ok = true;
    uint16_t raw[4] = {};
    uint32_t flow_pulses = 0, flow_rejected = 0;
    uint32_t count = 0;                         // +1 per reading
    uint32_t at_ms = 0;
};

void sensors_begin();           // takes a first reading before it returns
Readings sensors_get();
