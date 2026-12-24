/*
 * The world around the C3 firmware: mains, triacs, relays, a star-connected
 * motor without neutral, the current and voltage sensing, and the serial line
 * to the Monitor Board. Also stands in for board.c.
 *
 * The motor is a resistance, an inductance and a back-EMF that grows as it
 * gets up to speed. Good enough to show whether the sequence and the
 * protections work; it says nothing about the real pump's currents or heat.
 */
#pragma once
#include <cstdint>
#include <deque>

struct Plant {
    // Mains
    double volts[3] = { 230, 230, 230 };
    double hz = 50;
    bool reversed = false;
    double phase0 = 0.3;
    // Motor
    double rated_a = 1.5;
    bool jammed = false;
    bool motor_connected = true;
    int open_phase = -1;                // index of a broken wire
    // Faults on the board
    int stuck_open_relay = -1;
    int welded_relay = -1;
    bool c3_dead = false;               // the firmware stopped running
    bool cable_cut = false;             // no serial, no ALIVE, no ENABLE
    double noise = 1.5;                 // counts
    double board_c = 25;                // at the NTC
    bool ntc_open = false;

    // State
    double t = 0;
    double i[3] = { 0, 0, 0 };
    double speed = 0;                   // 0..1
    bool triac_on[3] = { false, false, false };
    double relay_t = 0;                 // time since the coil and the contact disagree
    bool relay_closed = false;
    bool relay_cmd = false;
    uint8_t gates = 0;
    bool enable_master = false;         // driven by the ESP32
    bool alive = false, alive_changed = false;
    double rms_window[3] = { 0, 0, 0 };
    double rms[3] = { 0, 0, 0 };
    int rms_n = 0;
    double max_rms_a = 0;
    double max_peak_a = 0;
    bool arc = false;                   // a relay opened while carrying the current alone
    std::deque<uint8_t> to_c3, to_esp;

    bool enable() const { return enable_master && !cable_cut; }
    void step_50us();                   // one ADC period: physics, then the C3's interrupt
};
extern Plant plant;
void plant_reset();                     // new plant and a C3 fresh from power-on
