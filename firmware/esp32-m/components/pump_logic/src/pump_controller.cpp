#include "pump_controller.hpp"

#include <cmath>

const char *pump_fault_name(PumpFault f)
{
    switch (f) {
    case PumpFault::None:           return "none";
    case PumpFault::PressureLow:    return "pressure_low";
    case PumpFault::PressureHigh:   return "pressure_high";
    case PumpFault::PressureSensor: return "pressure_sensor";
    case PumpFault::SensorSupply:   return "sensor_supply";
    case PumpFault::DryRun:         return "dry_run";
    case PumpFault::MotorBoard:     return "motor_board";
    case PumpFault::MotorLink:      return "motor_link";
    }
    return "unknown";
}

void PumpController::stop_all()
{
    want_ = demand_ = manual_motor_ = false;
}

void PumpController::raise(PumpFault f)
{
    if (fault_ == PumpFault::None) fault_ = f;
    // The main switch goes off with the fault, so clearing it is always a
    // deliberate act and never a side effect
    main_ = false;
    stop_all();
}

void PumpController::set_main(bool on)
{
    if (on && main_) return;        // already armed: must not interrupt a running pump
    main_ = on;
    stop_all();
    manual_ = manual_ && !on;       // back on always means automatic mode
    if (on) {
        fault_ = PumpFault::None;
        bad_readings_ = 0;
        no_flow_ = offline_ = false;
        clear_request_ = clearing_ = true;
        clear_since_ = now_;
    }
}

void PumpController::set_manual(bool on)
{
    manual_ = on;
    stop_all();                     // changing mode never carries a running request over
}

void PumpController::set_manual_motor(bool on)
{
    // Only means something in manual mode; not remembered for later
    manual_motor_ = on && manual_ && main_;
}

void PumpController::toggle_manual_motor()
{
    const bool on = !want_;
    if (!manual_) set_manual(true);
    set_manual_motor(on);
}

PumpFault PumpController::judge_pressure(const PumpInputs &in)
{
    if (cfg_.check_sensor_supply && !in.sensor_supply_ok) return PumpFault::SensorSupply;
    if (std::isnan(in.pressure)) return PumpFault::PressureSensor;
    if (in.pressure > cfg_.high_fault) return PumpFault::PressureHigh;
    if (in.pressure < cfg_.low_fault) return PumpFault::PressureLow;
    return PumpFault::None;
}

bool PumpController::update(const PumpInputs &in)
{
    now_ = in.now_ms;

    // Two readings in a row, so that a single bad one does not stop the pump
    if (in.fresh) {
        const PumpFault p = judge_pressure(in);
        if (p == PumpFault::None) bad_readings_ = 0;
        else if (bad_readings_ < 2) bad_readings_++;
        bad_kind_ = p;
    }
    live_ = bad_readings_ >= 2 ? bad_kind_ : PumpFault::None;

    if (!cfg_.controller) {         // a Monitor reports, and drives nothing
        main_ = manual_ = false;
        fault_ = PumpFault::None;
        stop_all();
        return false;
    }

    // Manual mode overrides the pressure logic, as in v3: low pressure and no
    // flow are expected while priming. Overpressure is not, and still stops it.
    if (manual_ && live_ != PumpFault::PressureHigh) live_ = PumpFault::None;

    // Just switched on: the C3 gets a few seconds to clear its own fault
    if (clearing_ && (!in.c3_blocked || now_ - clear_since_ > 6000)) clearing_ = false;

    if (main_) {
        if (live_ != PumpFault::None) raise(live_);
        if (in.c3_blocked && !clearing_)
            raise(in.c3_link_lost ? PumpFault::MotorLink : PumpFault::MotorBoard);

        if (!in.c3_online && !in.c3_blocked) {
            if (!offline_) { offline_ = true; offline_since_ = now_; }
            else if (now_ - offline_since_ > 5000) raise(PumpFault::MotorLink);
        } else {
            offline_ = false;
        }

        // A rejected flow sample is no evidence of water: the time keeps running
        if (in.c3_running && !manual_) {
            if (in.fresh && in.flow > 0.0f) no_flow_ = false;
            else if (!no_flow_) { no_flow_ = true; no_flow_since_ = now_; }
            else if (now_ - no_flow_since_ > cfg_.dry_run_ms) raise(PumpFault::DryRun);
        } else {
            no_flow_ = false;
        }
    }

    if (was_running_ && !in.c3_running) { off_since_ = now_; has_run_ = true; }
    was_running_ = in.c3_running;

    if (!main_) {
        stop_all();
        return false;
    }
    if (manual_) {
        demand_ = manual_motor_;
    } else if (std::isnan(in.pressure)) {
        // No reading: hold what it was doing until the next one decides
    } else if (in.pressure <= cfg_.min_pressure) {
        demand_ = true;
    } else if (in.pressure >= cfg_.max_pressure) {
        demand_ = false;
    }

    if (!demand_) {
        want_ = false;
    } else if (!want_) {
        const bool rested = !has_run_ || now_ - off_since_ >= cfg_.min_off_ms;
        want_ = rested && in.c3_ready && !in.c3_running && !clearing_;
    }
    return want_;
}
