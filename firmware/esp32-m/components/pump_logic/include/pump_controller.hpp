/*
 * Decides whether the pump should run: v3's pressure control, main switch and
 * manual mode, plus the rule new in v4 that the pump never starts again by
 * itself after a fault, a lost link or a restart. No ESP-IDF in here.
 */
#pragma once

#include <cstdint>

enum class PumpFault : uint8_t {
    None,
    PressureLow,        // below 1 bar
    PressureHigh,       // above the sensor's fault limit
    PressureSensor,     // no valid reading
    SensorSupply,       // the 5 V of the external sensors is low
    DryRun,             // running without flow
    MotorBoard,         // the C3 tripped; c3_faults says why
    MotorLink,          // no communication with the C3
};
const char *pump_fault_name(PumpFault f);

struct PumpSettings {
    bool  controller = false;       // false on a Monitor: never asks for the motor
    float min_pressure = 2.5f;
    float max_pressure = 3.5f;
    float low_fault = 1.0f;
    float high_fault = 5.0f;
    bool  check_sensor_supply = true;
    uint32_t dry_run_ms = 10000;
    uint32_t min_off_ms = 5000;
};

struct PumpInputs {
    uint32_t now_ms = 0;
    bool  fresh = false;            // the readings below are new since the last call
    float pressure = 0;             // bar; NAN when it can't be read
    float flow = 0;                 // L/min; NAN when the sample was rejected
    bool  sensor_supply_ok = true;
    bool  c3_online = false;
    bool  c3_ready = false;         // could start now
    bool  c3_running = false;
    bool  c3_blocked = false;       // fault on the C3 or on the link
    bool  c3_link_lost = false;     // ... and it was the link
};

class PumpController {
public:
    void configure(const PumpSettings &s) { cfg_ = s; }
    // Called at the control rate. Returns whether the motor should run.
    bool update(const PumpInputs &in);

    void set_main(bool on);         // the main switch: on also clears a latched fault
    void set_manual(bool on);
    void set_manual_motor(bool on);
    void toggle_manual_motor();     // the dashboard's button: also enters manual mode
    void raise(PumpFault f);        // from outside: updates, tests

    bool is_controller() const { return cfg_.controller; }
    bool main() const { return main_; }
    bool manual() const { return manual_; }
    bool error() const { return fault_ != PumpFault::None || live_ != PumpFault::None; }
    PumpFault fault() const { return fault_ != PumpFault::None ? fault_ : live_; }
    bool latched() const { return fault_ != PumpFault::None; }
    bool wants_motor() const { return want_; }
    // True once after set_main(true): the C3's own latch must be cleared too
    bool take_clear_request() { bool r = clear_request_; clear_request_ = false; return r; }

private:
    void stop_all();
    PumpFault judge_pressure(const PumpInputs &in);

    PumpSettings cfg_;
    bool main_ = false, manual_ = false, manual_motor_ = false;
    bool demand_ = false, want_ = false, clear_request_ = false;
    bool clearing_ = false;
    PumpFault fault_ = PumpFault::None;     // latched
    PumpFault live_ = PumpFault::None;      // present now, not latched
    uint8_t bad_readings_ = 0;
    PumpFault bad_kind_ = PumpFault::None;
    uint32_t no_flow_since_ = 0;
    uint32_t offline_since_ = 0;
    uint32_t off_since_ = 0;
    uint32_t clear_since_ = 0;
    bool no_flow_ = false, offline_ = false, has_run_ = false, was_running_ = false;
    uint32_t now_ = 0;
};
