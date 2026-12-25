/*
 * Monitor Board end of the link to the Control Board, C1 or C3 ("the C3" in the
 * names here). Which one it is comes from the board itself, with INFO.
 *
 * Owns the ENABLE line: nothing else in the firmware may drive it. No ESP-IDF
 * in here, so the host tests run this same code against the C3's own.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include "aqs_link.h"

class C3Link {
public:
    enum class Phase : uint8_t {
        Offline,        // no session with the C3
        Idle,           // session open, parameters accepted, motor off, ENABLE low
        Enabling,       // ENABLE high, waiting for the C3 to see it
        Starting,       // START sent, waiting for the C3 to act on it
        On,             // the C3 is running the motor (ramp included)
        Stopping,       // STOP sent, ENABLE still high so the relays open without load
        Blocked,        // a fault, here or on the C3; only clear_fault() leaves it
    };
    enum class Fault : uint8_t { None, LinkLost, StartFailed, StoppedByItself, StopTimeout, BadParams, WrongBoard };

    struct Hooks {
        std::function<void(const uint8_t *, size_t)> send;
        std::function<void(bool)> enable;
        std::function<uint32_t()> random;
    };

    // The motor parameters for the board found (AQS_BOARD_C1 or AQS_BOARD_C3)
    using ParamsFor = std::function<aqs_params_t(uint8_t board)>;

    explicit C3Link(Hooks hooks);

    void set_params(ParamsFor f);                   // sent when the motor is off
    void receive(uint8_t byte, uint32_t now_ms);
    void alive_edge(uint32_t now_ms) { last_alive_ = now_ms; }
    void tick(uint32_t now_ms);                     // every few ms

    bool start(uint32_t now_ms);                    // false if it can't start now
    void stop();                                    // normal stop
    void stop_now();                                // ENABLE low at once
    void clear_fault();
    void suspend(bool on);                          // hands the serial port to the updater

    Phase phase() const { return phase_; }
    Fault fault() const { return fault_; }
    uint16_t c3_faults() const { return c3_faults_; }   // latched copy of the C3's
    bool online() const { return session_open_ && params_ok_; }
    bool responding() const { return have_info_; }      // answered HELLO, whatever its version
    bool motor_on() const { return phase_ == Phase::On || phase_ == Phase::Stopping; }
    bool start_refused() const { return refused_; }
    bool can_start() const;
    const aqs_status_t &status() const { return status_; }
    const aqs_telemetry_t &telemetry() const { return telemetry_; }
    bool telemetry_fresh(uint32_t now_ms) const { return have_telemetry_ && now_ms - last_telemetry_ < 2000; }
    uint8_t board() const { return have_info_ ? info_.board : AQS_BOARD_UNKNOWN; }
    const aqs_info_t &info() const { return info_; }
    uint32_t bad_frames() const { return parser_.bad_frames; }
    uint32_t links_lost() const { return links_lost_; }

private:
    void send(uint8_t type, const uint8_t *payload = nullptr, uint8_t len = 0);
    void send_params();
    void handle(const aqs_frame_t &f, uint32_t now);
    void on_status(uint32_t now);
    void set_enable(bool on);
    void block(Fault f);
    void drop_session();

    Hooks hooks_;
    aqs_parser_t parser_{};
    ParamsFor params_for_;
    aqs_info_t info_{};
    aqs_status_t status_{};
    aqs_telemetry_t telemetry_{};
    Phase phase_ = Phase::Offline;
    Fault fault_ = Fault::None;
    uint16_t c3_faults_ = 0;
    uint32_t session_ = 0;
    uint32_t start_number_ = 0;
    uint32_t phase_since_ = 0, now_ = 0;
    uint32_t last_hello_ = 0, last_heartbeat_ = 0, last_status_ = 0, last_echo_ = 0, last_alive_ = 0;
    uint32_t last_telemetry_ = 0, last_params_ = 0, last_stop_ = 0, last_clear_ = 0;
    uint32_t links_lost_ = 0;
    uint16_t seq_ = 0, heartbeat_seq_ = 0;
    uint8_t params_tries_ = 0;
    bool session_open_ = false, params_ok_ = false, params_dirty_ = false;
    bool have_info_ = false, have_telemetry_ = false;
    bool enable_ = false, refused_ = false, clearing_ = false, suspended_ = false;
};
