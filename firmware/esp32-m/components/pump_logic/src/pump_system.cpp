#include "pump_system.hpp"

void PumpSystem::shut_down()
{
    pump.set_main(false);
    link.stop_now();
}

void PumpSystem::tick(const SensorReadings &s, uint32_t now)
{
    if (pump.is_controller()) link.tick(now);   // a Monitor has no C3 to talk to
    if (pump.take_clear_request()) link.clear_fault();

    const C3Link::Phase phase = link.phase();
    PumpInputs in;
    in.now_ms = now;
    in.fresh = s.fresh;
    in.pressure = s.pressure;
    in.flow = s.flow;
    in.sensor_supply_ok = s.sensor_supply_ok;
    in.c3_online = link.online();
    in.c3_ready = link.can_start();
    in.c3_running = phase == C3Link::Phase::On || phase == C3Link::Phase::Starting ||
                    phase == C3Link::Phase::Stopping;
    in.c3_blocked = phase == C3Link::Phase::Blocked;
    in.c3_link_lost = in.c3_blocked && link.fault() == C3Link::Fault::LinkLost;

    if (pump.update(in)) {
        // Five seconds between attempts, also when the C3 refused the last one
        // because the motor is still cooling down
        if (link.can_start() && (!started_before_ || now - last_start_ >= 5000)) {
            started_before_ = true;
            last_start_ = now;
            link.start(now);
        }
    } else {
        link.stop();
    }
}
