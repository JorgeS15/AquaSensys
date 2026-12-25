#include "aqs_link.h"

/* Fields are written one by one: the wire format never depends on how a
 * compiler lays out a struct. */
static uint8_t *w8(uint8_t *b, uint8_t v)   { *b++ = v; return b; }
static uint8_t *w16(uint8_t *b, uint16_t v) { *b++ = (uint8_t)v; *b++ = (uint8_t)(v >> 8); return b; }
static uint8_t *w32(uint8_t *b, uint32_t v) { return w16(w16(b, (uint16_t)v), (uint16_t)(v >> 16)); }
static uint8_t  r8(const uint8_t **b)  { return *(*b)++; }
static uint16_t r16(const uint8_t **b) { uint16_t v = (uint16_t)((*b)[0] | ((*b)[1] << 8)); *b += 2; return v; }
static uint32_t r32(const uint8_t **b) { uint32_t lo = r16(b); return lo | ((uint32_t)r16(b) << 16); }

uint16_t aqs_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    while (len--) {
        crc ^= (uint16_t)((uint16_t)*data++ << 8);
        for (int i = 0; i < 8; i++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

size_t aqs_frame_encode(uint8_t *out, uint8_t type, uint16_t seq, uint32_t session,
                        const uint8_t *payload, uint8_t length)
{
    if (length > AQS_LINK_MAX_PAYLOAD) return 0;
    uint8_t *b = out;
    b = w8(b, AQS_LINK_SYNC0);
    b = w8(b, AQS_LINK_SYNC1);
    b = w8(b, AQS_LINK_VERSION);
    b = w8(b, type);
    b = w8(b, length);
    b = w16(b, seq);
    b = w32(b, session);
    for (uint8_t i = 0; i < length; i++) b = w8(b, payload[i]);
    b = w16(b, aqs_crc16(out + 2, (size_t)(b - out) - 2));
    return (size_t)(b - out);
}

/* Drops the first byte and moves the next possible sync to the front, so a
 * frame that begins inside a damaged one is not lost. */
static void resync(aqs_parser_t *p)
{
    uint8_t i = 1;
    while (i < p->fill && !(p->buf[i] == AQS_LINK_SYNC0 &&
                            (i + 1 == p->fill || p->buf[i + 1] == AQS_LINK_SYNC1))) i++;
    for (uint8_t j = i; j < p->fill; j++) p->buf[j - i] = p->buf[j];
    p->fill = (uint8_t)(p->fill - i);
}

bool aqs_parser_feed(aqs_parser_t *p, uint8_t byte, aqs_frame_t *out)
{
    p->buf[p->fill++] = byte;
    while (p->fill) {
        if (p->buf[0] != AQS_LINK_SYNC0 || (p->fill > 1 && p->buf[1] != AQS_LINK_SYNC1)) {
            resync(p);
            continue;
        }
        if ((p->fill > 2 && p->buf[2] != AQS_LINK_VERSION) ||
            (p->fill > 4 && p->buf[4] > AQS_LINK_MAX_PAYLOAD)) {
            p->bad_frames++;
            resync(p);
            continue;
        }
        if (p->fill < 5) return false;
        uint8_t body = (uint8_t)(AQS_LINK_HEADER + p->buf[4]);
        if (p->fill < body + 2) return false;

        const uint8_t *c = p->buf + body;
        if (r16(&c) != aqs_crc16(p->buf + 2, (size_t)body - 2)) {
            p->bad_frames++;
            resync(p);
            continue;
        }
        const uint8_t *b = p->buf + 3;
        out->type = r8(&b);
        out->length = r8(&b);
        out->seq = r16(&b);
        out->session = r32(&b);
        for (uint8_t i = 0; i < out->length; i++) out->payload[i] = r8(&b);
        p->fill = 0;
        return true;
    }
    return false;
}

/* C3: ACS725 20AB or 30AB at 3.3 V, straight to the ADC.
 * C1: ACS724 65AB at 5 V (30.77 mV/A) through 4.7 k and 10 k. */
static const aqs_board_t boards[] = {
    { .id = AQS_BOARD_C1, .phases = 1, .motor_min_cA = 100, .motor_max_cA = 1600, .min_current_cA = 40,
      .sensor = { { 2093, 6500 }, { 2093, 6500 } } },
    { .id = AQS_BOARD_C3, .phases = 3, .motor_min_cA = 30, .motor_max_cA = 500, .min_current_cA = 10,
      .sensor = { { 6600, 2000 }, { 4400, 3000 } } },
};

const aqs_board_t *aqs_board(uint8_t id)
{
    for (size_t i = 0; i < sizeof boards / sizeof boards[0]; i++)
        if (boards[i].id == id) return &boards[i];
    return NULL;
}

void aqs_params_default(aqs_params_t *p, uint8_t board)
{
    const aqs_board_t *b = aqs_board(board);
    if (!b) b = aqs_board(AQS_BOARD_C3);
    p->ramp_time_ms = 1500;
    p->ramp_max_ms = 5000;
    p->start_angle_deg = 120;
    p->phase_order = 0;
    p->motor_current_cA = 150;
    p->ramp_limit_cA = 375;
    p->overload_class_s = 5;
    p->imbalance_pct = 30;
    p->min_current_cA = b->min_current_cA > 20 ? b->min_current_cA : 20;
    p->voltage_min_V = 195;
    p->voltage_max_V = 260;
    p->sensor_mV_per_A_x100 = b->sensor[0].mV_per_A_x100;
    p->sensor_range_cA = b->sensor[0].range_cA;
    p->voltage_gain_permille = 1000;
    p->phase_shift_cdeg = 0;
}

/* The sensor must be one of the board's own: read with the other board's scale,
 * a current would look three times smaller or larger than it is. */
static bool sensor_fits(const aqs_params_t *p, const aqs_board_t *b)
{
    for (int i = 0; i < 2; i++)
        if (p->sensor_mV_per_A_x100 == b->sensor[i].mV_per_A_x100 && p->sensor_range_cA == b->sensor[i].range_cA)
            return true;
    return false;
}

bool aqs_params_valid(const aqs_params_t *p, uint8_t board)
{
    const aqs_board_t *b = aqs_board(board);
    return b && sensor_fits(p, b) &&
           p->ramp_time_ms >= 200 && p->ramp_time_ms <= 10000 &&
           p->ramp_max_ms >= p->ramp_time_ms + 500u && p->ramp_max_ms <= 15000 &&
           p->start_angle_deg >= 60 && p->start_angle_deg <= 140 &&
           p->phase_order <= 2 &&
           p->motor_current_cA >= b->motor_min_cA && p->motor_current_cA <= b->motor_max_cA &&
           (p->ramp_limit_cA == 0 || p->ramp_limit_cA > p->motor_current_cA) &&
           p->overload_class_s >= 1 && p->overload_class_s <= 20 &&
           p->imbalance_pct <= 100 &&
           p->min_current_cA >= b->min_current_cA && p->min_current_cA < p->motor_current_cA &&
           p->voltage_min_V >= 90 && p->voltage_max_V <= 280 && p->voltage_min_V < p->voltage_max_V &&
           p->voltage_gain_permille >= 700 && p->voltage_gain_permille <= 1300 &&
           p->phase_shift_cdeg >= -3000 && p->phase_shift_cdeg <= 3000;
}

uint8_t aqs_params_pack(const aqs_params_t *p, uint8_t *b)
{
    b = w16(b, p->ramp_time_ms);
    b = w16(b, p->ramp_max_ms);
    b = w8(b, p->start_angle_deg);
    b = w8(b, p->phase_order);
    b = w16(b, p->motor_current_cA);
    b = w16(b, p->ramp_limit_cA);
    b = w8(b, p->overload_class_s);
    b = w8(b, p->imbalance_pct);
    b = w16(b, p->min_current_cA);
    b = w16(b, p->voltage_min_V);
    b = w16(b, p->voltage_max_V);
    b = w16(b, p->sensor_mV_per_A_x100);
    b = w16(b, p->sensor_range_cA);
    b = w16(b, p->voltage_gain_permille);
    w16(b, (uint16_t)p->phase_shift_cdeg);
    return AQS_PARAMS_SIZE;
}

bool aqs_params_unpack(aqs_params_t *p, const uint8_t *b, uint8_t len)
{
    if (len != AQS_PARAMS_SIZE) return false;
    p->ramp_time_ms = r16(&b);
    p->ramp_max_ms = r16(&b);
    p->start_angle_deg = r8(&b);
    p->phase_order = r8(&b);
    p->motor_current_cA = r16(&b);
    p->ramp_limit_cA = r16(&b);
    p->overload_class_s = r8(&b);
    p->imbalance_pct = r8(&b);
    p->min_current_cA = r16(&b);
    p->voltage_min_V = r16(&b);
    p->voltage_max_V = r16(&b);
    p->sensor_mV_per_A_x100 = r16(&b);
    p->sensor_range_cA = r16(&b);
    p->voltage_gain_permille = r16(&b);
    p->phase_shift_cdeg = (int16_t)r16(&b);
    return true;
}

uint8_t aqs_info_pack(const aqs_info_t *p, uint8_t *b)
{
    b = w8(b, p->fw_major);
    b = w8(b, p->fw_minor);
    b = w8(b, p->fw_patch);
    b = w8(b, p->board);
    w32(b, p->reset_flags);
    return AQS_INFO_SIZE;
}

bool aqs_info_unpack(aqs_info_t *p, const uint8_t *b, uint8_t len)
{
    if (len != AQS_INFO_SIZE) return false;
    p->fw_major = r8(&b);
    p->fw_minor = r8(&b);
    p->fw_patch = r8(&b);
    p->board = r8(&b);
    p->reset_flags = r32(&b);
    return true;
}

uint8_t aqs_status_pack(const aqs_status_t *p, uint8_t *b)
{
    b = w8(b, p->state);
    b = w8(b, p->flags);
    b = w16(b, p->faults);
    b = w16(b, p->heartbeat_echo);
    b = w32(b, p->start_number);
    w8(b, p->firing_angle_deg);
    return AQS_STATUS_SIZE;
}

bool aqs_status_unpack(aqs_status_t *p, const uint8_t *b, uint8_t len)
{
    if (len != AQS_STATUS_SIZE) return false;
    p->state = r8(&b);
    p->flags = r8(&b);
    p->faults = r16(&b);
    p->heartbeat_echo = r16(&b);
    p->start_number = r32(&b);
    p->firing_angle_deg = r8(&b);
    return true;
}

uint8_t aqs_telemetry_pack(const aqs_telemetry_t *p, uint8_t *b)
{
    for (int i = 0; i < 3; i++) b = w16(b, p->voltage_dV[i]);
    for (int i = 0; i < 3; i++) b = w16(b, p->current_cA[i]);
    for (int i = 0; i < 3; i++) b = w16(b, p->peak_cA[i]);
    b = w16(b, p->frequency_cHz);
    b = w8(b, p->overload_pct);
    b = w16(b, p->vdda_mV);
    b = w16(b, (uint16_t)p->board_temp_dC);
    w32(b, p->uptime_s);
    return AQS_TELEMETRY_SIZE;
}

bool aqs_telemetry_unpack(aqs_telemetry_t *p, const uint8_t *b, uint8_t len)
{
    if (len != AQS_TELEMETRY_SIZE) return false;
    for (int i = 0; i < 3; i++) p->voltage_dV[i] = r16(&b);
    for (int i = 0; i < 3; i++) p->current_cA[i] = r16(&b);
    for (int i = 0; i < 3; i++) p->peak_cA[i] = r16(&b);
    p->frequency_cHz = r16(&b);
    p->overload_pct = r8(&b);
    p->vdda_mV = r16(&b);
    p->board_temp_dC = (int16_t)r16(&b);
    p->uptime_s = r32(&b);
    return true;
}
