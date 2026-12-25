/*
 * Soft starter: ramps the motor through the triacs, hands over to the bypass
 * relays, and stops it on a command or a fault. One call per millisecond.
 *
 * Anything that goes wrong ends in AQS_STATE_FAULT with every output off: at
 * once, or after 40 ms in which the triacs take the current over from the relays
 * so that they do not open under load. A fault that puts the control itself in
 * doubt always cuts at once. From there
 * only CLEAR_FAULT leaves it. Nothing in here starts the motor except
 * ss_start(), and no request is ever kept for later.
 */
#ifndef SOFT_STARTER_H
#define SOFT_STARTER_H

#include "aqs_link.h"
#include "firing.h"
#include "power_meas.h"

typedef struct {
    bool enable;                    /* ENABLE line, read at the C3 */
    bool enable_dropped;            /* the interrupt saw it low, however briefly */
    bool adc_ok;                    /* samples keep coming */
    bool link_ok;                   /* a heartbeat of this session within the timeout */
    bool new_cycle;                 /* meas was just updated */
    const pm_result_t *meas;
} ss_input_t;

typedef struct {
    gate_mode_t gates;
    uint16_t    firing_angle;       /* 65536 = 360 degrees */
    bool        bypass;
} ss_output_t;

typedef struct {
    const aqs_board_t *board;       /* NULL: unknown, and then nothing ever starts */
    aqs_params_t params;
    aqs_state_t  state;
    uint16_t     faults;
    ss_output_t  out;
    uint32_t     in_state_ms;
    uint32_t     since_start_ms;
    uint32_t     ramp_q;            /* ramp progress, ms */
    uint32_t     overload;          /* I2t accumulator: the motor */
    uint32_t     triac_mJ;          /* heat still in the hottest triac */
    uint16_t     precheck_ms;       /* of mains without a break */
    uint16_t     t_settled, t_no_current, t_imbalance, t_locked, t_voltage, t_phase, t_clip, t_leak, t_adc;
    bool         mains_ok;
    uint16_t     mains_fault;       /* why it is not */
} soft_starter_t;

void ss_init(soft_starter_t *ss, uint8_t board, bool after_watchdog);
void ss_tick(soft_starter_t *ss, const ss_input_t *in);
bool ss_motor_on(const soft_starter_t *ss);

aqs_ack_t ss_set_params(soft_starter_t *ss, const aqs_params_t *p);
aqs_ack_t ss_start(soft_starter_t *ss, bool enable);
void      ss_stop(soft_starter_t *ss);          /* normal stop */
void      ss_stop_now(soft_starter_t *ss);      /* everything off at once */
aqs_ack_t ss_clear_fault(soft_starter_t *ss, bool enable);
uint8_t   ss_overload_pct(const soft_starter_t *ss);

#endif
