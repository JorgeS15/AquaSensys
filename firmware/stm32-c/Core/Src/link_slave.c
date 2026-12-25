#include "link_slave.h"

static void send(link_slave_t *l, uint8_t type, const uint8_t *payload, uint8_t len)
{
    uint8_t frame[AQS_LINK_MAX_FRAME];
    l->tx(frame, aqs_frame_encode(frame, type, ++l->seq, l->session, payload, len));
}

static void ack(link_slave_t *l, const aqs_frame_t *f, aqs_ack_t result)
{
    uint8_t p[4] = { f->type, (uint8_t)result, (uint8_t)f->seq, (uint8_t)(f->seq >> 8) };
    send(l, AQS_MSG_ACK, p, sizeof p);
}

void link_slave_init(link_slave_t *l, soft_starter_t *ss, link_tx_fn tx, const aqs_info_t *info)
{
    *l = (link_slave_t){ .ss = ss, .tx = tx, .info = *info };
}

bool link_slave_ok(const link_slave_t *l) { return l->session != 0; }

static void handle(link_slave_t *l, const aqs_frame_t *f, uint32_t now)
{
    if (f->type == AQS_MSG_STOP_NOW) {          /* from any session, always */
        ss_stop_now(l->ss);
        ack(l, f, AQS_ACK_OK);
        return;
    }
    if (f->type == AQS_MSG_HELLO) {
        if (ss_motor_on(l->ss)) {
            /* The ESP32 restarted with the motor running */
            ss_stop_now(l->ss);
            return;                             /* it asks again, by then stopped */
        }
        if (f->session == 0 || l->enable) return;
        if (f->session != l->session) {
            l->session = f->session;
            l->start_number = 0;
            l->have_params = false;
            l->heartbeat_seq = 0;
        }
        l->last_heartbeat_ms = now;
        uint8_t p[AQS_INFO_SIZE];
        send(l, AQS_MSG_INFO, p, aqs_info_pack(&l->info, p));
        return;
    }
    if (l->session == 0 || f->session != l->session) return;

    switch (f->type) {
    case AQS_MSG_HEARTBEAT:
        if (f->seq == l->heartbeat_seq) return; /* a repeat proves nothing */
        l->heartbeat_seq = f->seq;
        l->last_heartbeat_ms = now;
        break;
    case AQS_MSG_PARAMS: {
        aqs_params_t p;
        aqs_ack_t r = AQS_ACK_BAD_VALUE;
        if (aqs_params_unpack(&p, f->payload, f->length)) r = ss_set_params(l->ss, &p);
        if (r == AQS_ACK_OK) l->have_params = true;
        ack(l, f, r);
        break;
    }
    case AQS_MSG_START: {
        aqs_ack_t r;
        uint32_t n = 0;
        if (f->length == 4)
            n = f->payload[0] | ((uint32_t)f->payload[1] << 8) |
                ((uint32_t)f->payload[2] << 16) | ((uint32_t)f->payload[3] << 24);
        if (f->length != 4) r = AQS_ACK_BAD_VALUE;
        else if (n <= l->start_number) r = AQS_ACK_OLD_START;
        else {
            /* The number is spent even if the start is refused */
            l->start_number = n;
            r = l->have_params ? ss_start(l->ss, l->enable) : AQS_ACK_NOT_READY;
        }
        ack(l, f, r);
        break;
    }
    case AQS_MSG_STOP:
        ss_stop(l->ss);
        ack(l, f, AQS_ACK_OK);
        break;
    case AQS_MSG_CLEAR_FAULT:
        ack(l, f, ss_clear_fault(l->ss, l->enable));
        break;
    default:
        break;
    }
}

void link_slave_rx(link_slave_t *l, uint8_t byte, uint32_t now)
{
    aqs_frame_t f;
    if (aqs_parser_feed(&l->parser, byte, &f)) handle(l, &f, now);
}

void link_slave_tick(link_slave_t *l, bool enable, const pm_result_t *m, uint32_t now)
{
    l->enable = enable;
    if (l->session && now - l->last_heartbeat_ms > AQS_LINK_TIMEOUT_MS) {
        l->session = 0;
        l->have_params = false;
    }
    if (now - l->last_status_ms >= AQS_HEARTBEAT_MS) {
        l->last_status_ms = now;
        const soft_starter_t *ss = l->ss;
        aqs_status_t s = {
            .state = (uint8_t)ss->state,
            .flags = (uint8_t)((enable ? AQS_FLAG_ENABLE : 0) |
                               (l->have_params ? AQS_FLAG_PARAMS : 0) |
                               (ss->mains_ok ? AQS_FLAG_MAINS_OK : 0) |
                               (m->reversed ? AQS_FLAG_REVERSED : 0) |
                               (ss->out.bypass ? AQS_FLAG_BYPASS : 0) |
                               (ss->out.gates != GATES_OFF ? AQS_FLAG_GATES : 0)),
            .faults = ss->faults,
            .heartbeat_echo = l->heartbeat_seq,
            .start_number = l->start_number,
            .firing_angle_deg = ss->out.gates == GATES_PHASE
                                    ? (uint8_t)((uint32_t)ss->out.firing_angle * 360u / 65536u) : 0,
        };
        uint8_t p[AQS_STATUS_SIZE];
        send(l, AQS_MSG_STATUS, p, aqs_status_pack(&s, p));
    } else if (now - l->last_telemetry_ms >= AQS_TELEMETRY_MS) {
        l->last_telemetry_ms = now;
        aqs_telemetry_t t = {
            .frequency_cHz = m->locked ? m->frequency_cHz : 0,
            .overload_pct = ss_overload_pct(l->ss),
            .vdda_mV = m->vdda_mV,
            .board_temp_dC = m->board_temp_dC,
            .uptime_s = now / 1000u,
        };
        for (int i = 0; i < 3; i++) {
            t.voltage_dV[i] = m->voltage_dV[i];
            t.current_cA[i] = m->current_cA[i];
            t.peak_cA[i] = m->peak_cA[i];
        }
        uint8_t p[AQS_TELEMETRY_SIZE];
        send(l, AQS_MSG_TELEMETRY, p, aqs_telemetry_pack(&t, p));
    }
}
