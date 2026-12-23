/*
 * The pump control task: the link to the C3, the decision to run, and the
 * update of the C3's firmware. Everything else talks to it through commands
 * and reads copies of its state.
 */
#pragma once
#include <cstdint>
#include "pump_system.hpp"
#include "sensors.hpp"

enum class Command : uint8_t {
    MainOn, MainOff, MainToggle,
    ManualOn, ManualOff, ManualToggle,
    MotorOn, MotorOff, MotorToggle,
};

enum class C3Update : uint8_t { None, NoImage, Running, Done, Failed };

struct ControlState {
    bool controller = false;
    bool motor = false, main = false, manual = false, error = false, latched = false;
    PumpFault fault = PumpFault::None;
    // Control Board C3
    bool c3_online = false, c3_responding = false;
    C3Link::Phase phase = C3Link::Phase::Offline;
    C3Link::Fault link_fault = C3Link::Fault::None;
    uint16_t c3_faults = 0;
    aqs_info_t info = {};
    aqs_status_t status = {};
    aqs_telemetry_t telemetry = {};
    bool telemetry_ok = false;
    uint32_t bad_frames = 0, links_lost = 0;
    C3Update update = C3Update::None;
    const char *update_error = "";
    uint32_t motor_seconds = 0;         // since start
};

// clean_start: a power-on or an intended restart, after which auto_resume may apply
void control_begin(bool clean_start);
void control_command(Command c);
void control_config_changed();
// Stops the pump and keeps it from starting: before a restart or a flash
// write. True once the motor is confirmed off.
bool control_hold(bool on);
ControlState control_state();

const char *control_update_name(C3Update u);
const char *control_phase_name(const ControlState &s);
const char *control_link_fault_name(C3Link::Fault f);
