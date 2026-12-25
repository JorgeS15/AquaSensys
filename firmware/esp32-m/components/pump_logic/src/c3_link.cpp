#include "c3_link.hpp"

namespace {
constexpr uint32_t kHelloMs = 200;
constexpr uint32_t kEnableSeenMs = 300;
constexpr uint32_t kStartMs = 300;
constexpr uint32_t kStopMs = 1500;
constexpr uint32_t kRetryMs = 100;

bool c3_motor_on(uint8_t s) { return s >= AQS_STATE_PRECHECK && s <= AQS_STATE_BYPASS_OPEN; }
}

C3Link::C3Link(Hooks hooks) : hooks_(std::move(hooks))
{
    params_for_ = [](uint8_t board) {
        aqs_params_t p;
        aqs_params_default(&p, board);
        return p;
    };
}

void C3Link::set_enable(bool on)
{
    enable_ = on;
    hooks_.enable(on);
}

void C3Link::send(uint8_t type, const uint8_t *payload, uint8_t len)
{
    if (suspended_) return;
    uint8_t frame[AQS_LINK_MAX_FRAME];
    hooks_.send(frame, aqs_frame_encode(frame, type, ++seq_, session_, payload, len));
}

void C3Link::send_params()
{
    const aqs_params_t params = params_for_(info_.board);
    uint8_t p[AQS_PARAMS_SIZE];
    send(AQS_MSG_PARAMS, p, aqs_params_pack(&params, p));
    last_params_ = now_;
    params_tries_++;
}

void C3Link::set_params(ParamsFor f)
{
    params_for_ = std::move(f);
    params_dirty_ = true;
}

void C3Link::block(Fault f)
{
    set_enable(false);
    if (fault_ == Fault::None) fault_ = f;
    phase_ = Phase::Blocked;
    clearing_ = false;
}

void C3Link::drop_session()
{
    set_enable(false);
    if (session_open_) links_lost_++;
    session_ = 0;
    session_open_ = params_ok_ = have_telemetry_ = have_info_ = false;
    status_ = {};
    if (phase_ != Phase::Blocked) phase_ = Phase::Offline;
}

bool C3Link::can_start() const
{
    return phase_ == Phase::Idle && online() && !params_dirty_ && !suspended_ &&
           status_.state == AQS_STATE_IDLE && (status_.flags & AQS_FLAG_MAINS_OK);
}

bool C3Link::start(uint32_t now)
{
    if (!can_start()) return false;
    refused_ = false;
    phase_ = Phase::Enabling;
    phase_since_ = now;
    set_enable(true);
    return true;
}

void C3Link::stop()
{
    switch (phase_) {
    case Phase::Enabling:       // START not sent yet
        set_enable(false);
        phase_ = Phase::Idle;
        break;
    case Phase::Starting:
    case Phase::On:
        phase_ = Phase::Stopping;
        phase_since_ = now_;
        last_stop_ = now_;
        send(AQS_MSG_STOP);
        break;
    default:
        break;
    }
}

void C3Link::stop_now()
{
    set_enable(false);
    send(AQS_MSG_STOP_NOW);
    if (phase_ != Phase::Blocked && phase_ != Phase::Offline) phase_ = Phase::Idle;
}

void C3Link::clear_fault()
{
    if (phase_ != Phase::Blocked) return;
    clearing_ = true;
    phase_since_ = now_;
    last_clear_ = now_ - kRetryMs;
}

void C3Link::suspend(bool on)
{
    if (on) {
        stop_now();
        drop_session();
    }
    suspended_ = on;
    parser_.fill = 0;
}

void C3Link::receive(uint8_t byte, uint32_t now)
{
    aqs_frame_t f;
    if (!suspended_ && aqs_parser_feed(&parser_, byte, &f)) handle(f, now);
}

void C3Link::handle(const aqs_frame_t &f, uint32_t now)
{
    now_ = now;
    if (session_ == 0 || f.session != session_) return;     // a C3 without our session

    switch (f.type) {
    case AQS_MSG_INFO:
        if (session_open_ || !aqs_info_unpack(&info_, f.payload, f.length)) return;
        have_info_ = true;
        if (!aqs_board(info_.board)) {      // the jumper is missing or does not fit the board
            block(Fault::WrongBoard);
            return;
        }
        session_open_ = true;
        params_ok_ = false;
        params_tries_ = 0;
        start_number_ = 0;
        last_status_ = last_echo_ = last_alive_ = now;
        send_params();
        params_dirty_ = false;
        break;

    case AQS_MSG_ACK: {
        if (f.length != 4) return;
        const uint8_t type = f.payload[0], result = f.payload[1];
        if (type == AQS_MSG_PARAMS) {
            if (result == AQS_ACK_OK) {
                params_ok_ = true;
                if (phase_ == Phase::Offline) phase_ = Phase::Idle;
            } else if (result == AQS_ACK_BAD_VALUE) {
                block(Fault::BadParams);
            }
        } else if (type == AQS_MSG_START && result != AQS_ACK_OK && phase_ == Phase::Starting) {
            // Refused (mains not valid, still cooling): not a fault, nothing ran
            refused_ = true;
            set_enable(false);
            phase_ = Phase::Idle;
        }
        break;
    }
    case AQS_MSG_STATUS: {
        const uint16_t echo = status_.heartbeat_echo;
        if (!aqs_status_unpack(&status_, f.payload, f.length)) return;
        last_status_ = now;
        if (status_.heartbeat_echo != echo) last_echo_ = now;
        on_status(now);
        break;
    }
    case AQS_MSG_TELEMETRY:
        if (aqs_telemetry_unpack(&telemetry_, f.payload, f.length)) {
            last_telemetry_ = now;
            have_telemetry_ = true;
        }
        break;
    default:
        break;
    }
}

void C3Link::on_status(uint32_t now)
{
    if (status_.state == AQS_STATE_FAULT) {
        c3_faults_ |= status_.faults;
        if (phase_ != Phase::Blocked) block(Fault::None);
        return;
    }
    switch (phase_) {
    case Phase::Enabling:
        if (status_.flags & AQS_FLAG_ENABLE) {
            const uint32_t n = ++start_number_;
            const uint8_t p[4] = { uint8_t(n), uint8_t(n >> 8), uint8_t(n >> 16), uint8_t(n >> 24) };
            phase_ = Phase::Starting;
            phase_since_ = now;
            send(AQS_MSG_START, p, sizeof p);       // sent once, never repeated
        }
        break;
    case Phase::Starting:
        if (status_.start_number == start_number_ && c3_motor_on(status_.state)) {
            phase_ = Phase::On;
            phase_since_ = now;
        }
        break;
    case Phase::On:
        if (!c3_motor_on(status_.state)) block(Fault::StoppedByItself);
        break;
    case Phase::Stopping:
        // A START still on its way counts as not stopped until the C3 answered it
        if (status_.state == AQS_STATE_IDLE && now - phase_since_ >= 2 * AQS_HEARTBEAT_MS) {
            set_enable(false);
            phase_ = Phase::Idle;
        }
        break;
    case Phase::Blocked:
        if (clearing_ && fault_ != Fault::WrongBoard) {
            c3_faults_ = 0;
            fault_ = Fault::None;
            clearing_ = false;
            phase_ = params_ok_ ? Phase::Idle : Phase::Offline;
            if (!params_ok_) params_dirty_ = true;
        }
        break;
    default:
        break;
    }
}

void C3Link::tick(uint32_t now)
{
    now_ = now;
    if (suspended_) return;

    if (!session_open_) {
        if (now - last_hello_ >= kHelloMs) {
            last_hello_ = now;
            // A session number that no earlier frame can carry
            if (session_ == 0) while ((session_ = hooks_.random()) == 0) {}
            const uint8_t v = AQS_LINK_VERSION;
            send(AQS_MSG_HELLO, &v, 1);
        }
        // With the C3 silent there is nothing to clear on its side
        if (phase_ == Phase::Blocked && clearing_ && fault_ != Fault::WrongBoard) {
            fault_ = Fault::None;
            c3_faults_ = 0;
            clearing_ = false;
            phase_ = Phase::Offline;
        }
        return;
    }

    // Three separate signs of life: status frames, our heartbeat coming back,
    // and the ALIVE line, which the C3 only toggles from its control loop
    if (now - last_status_ > AQS_LINK_TIMEOUT_MS || now - last_echo_ > AQS_LINK_TIMEOUT_MS ||
        now - last_alive_ > AQS_LINK_TIMEOUT_MS) {
        const bool running = enable_;
        set_enable(false);
        send(AQS_MSG_STOP_NOW);
        if (running) block(Fault::LinkLost);
        drop_session();
        return;
    }

    if (now - last_heartbeat_ >= AQS_HEARTBEAT_MS) {
        last_heartbeat_ = now;
        send(AQS_MSG_HEARTBEAT);
    }

    const bool can_set = phase_ == Phase::Offline || phase_ == Phase::Idle || phase_ == Phase::Blocked;
    if (can_set && (params_dirty_ || !params_ok_) && now - last_params_ >= kRetryMs &&
        fault_ != Fault::BadParams) {
        if (params_dirty_) params_ok_ = false;
        params_dirty_ = false;
        if (params_tries_ > 20) params_tries_ = 0;
        send_params();
    }

    switch (phase_) {
    case Phase::Enabling:
        if (now - phase_since_ > kEnableSeenMs) block(Fault::StartFailed);
        break;
    case Phase::Starting:
        if (now - phase_since_ > kStartMs) {
            stop_now();
            block(Fault::StartFailed);
        }
        break;
    case Phase::Stopping:
        if (now - phase_since_ > kStopMs) {
            stop_now();
            block(Fault::StopTimeout);
        } else if (now - last_stop_ >= kRetryMs) {
            last_stop_ = now;
            send(AQS_MSG_STOP);
        }
        break;
    case Phase::Blocked:
        if (clearing_) {
            if (now - phase_since_ > 5000) clearing_ = false;       // still there: ask again
            else if (status_.state == AQS_STATE_FAULT && now - last_clear_ >= kRetryMs) {
                last_clear_ = now;
                send(AQS_MSG_CLEAR_FAULT);
            }
        }
        break;
    default:
        break;
    }
}
