/*
 * Puts the pump controller and the C3 link together: the one place where a
 * decision becomes a command. Called from the control task only.
 */
#pragma once

#include "c3_link.hpp"
#include "pump_controller.hpp"

struct SensorReadings {
    bool  fresh = false;
    float pressure = 0;
    float flow = 0;
    bool  sensor_supply_ok = true;
};

class PumpSystem {
public:
    explicit PumpSystem(C3Link::Hooks hooks) : link(std::move(hooks)) {}
    void tick(const SensorReadings &s, uint32_t now_ms);
    // Every output off at once and the main switch off, for restarts and updates
    void shut_down();

    C3Link link;
    PumpController pump;

private:
    uint32_t last_start_ = 0;
    bool started_before_ = false;
};
