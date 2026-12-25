#include "soft_starter.h"

#define PRECHECK_MS         120u
#define PRECHECK_MAX_MS     1000u
#define TRIAC_TEST_MS       60u     /* for each triac: two cycles and their measurement */
#define TRIAC_TEST_DEG      120u
#define FULL_ANGLE_DEG      25u     /* below this the triacs conduct all the time anyway */
#define SETTLE_MS           150u
#define RELAY_CLOSE_MS      100u    /* HF115F: 15 ms, plus bounce and margin */
/* HF115F: 8 ms, more with the diode across the coil: to be measured. Too short
 * lets the relays arc, too long overheats the triacs if the motor is jammed. */
#define RELAY_OPEN_MS       40u
#define RUN_GRACE_MS        60u     /* RMS window after the triacs let go */
#define OFF_BLANK_MS        100u
#define OFF_MAX_MS          600u
#define CLEAR_AFTER_MS      1000u

/* I2t: trips after overload_class_s at 6x the rated current, never below 1.15x */
#define I2T_FLOOR_Q8        338u                    /* 1.15^2 */
#define I2T_AT_6X_Q8        (36u * 256u - I2T_FLOOR_Q8)
#define COOLING_S           300u                    /* from the trip point to zero */
#define RESTART_MAX_PCT     60u

/* Heat in a triac and the copper around it, which cool with a time constant of
 * about a minute. A simulated estimate, to be checked on a board: 40 J brings
 * the junction to about 130 degrees C from a warm start.
 *
 * C1: BTA41 on an SK 104 heatsink, about 20 J/K together. At the 40 A of the
 * start limit the junction sits some 55 degrees above the heatsink, so 300 J
 * (15 degrees more) keep it near 125 from a warm start. Also an estimate. */
typedef struct {
    uint16_t threshold_mV, slope_mohm;
    uint32_t max_mJ, restart_mJ;
    uint32_t cooling_cycles;
} triac_t;
static const triac_t triac_c3 = { 770, 34, 40000, 15000, 3000 };       /* T835 */
static const triac_t triac_c1 = { 850, 10, 300000, 120000, 14000 };

static const triac_t *triac(const soft_starter_t *ss)
{
    return ss->board && ss->board->id == AQS_BOARD_C1 ? &triac_c1 : &triac_c3;
}

static int phases(const soft_starter_t *ss) { return ss->board ? ss->board->phases : 3; }

static uint32_t overload_trip(const soft_starter_t *ss)
{
    return (uint32_t)ss->params.overload_class_s * I2T_AT_6X_Q8 * 1000u;
}

uint8_t ss_overload_pct(const soft_starter_t *ss)
{
    uint32_t pct = ss->overload / (overload_trip(ss) / 100u);
    uint32_t heat = ss->triac_mJ / (triac(ss)->max_mJ / 100u);
    if (heat > pct) pct = heat;
    return pct > 255 ? 255 : (uint8_t)pct;
}

static void outputs_off(soft_starter_t *ss)
{
    ss->out.gates = GATES_OFF;
    ss->out.bypass = false;
    ss->out.firing_angle = PM_DEG(180);
}

static void enter(soft_starter_t *ss, aqs_state_t s)
{
    ss->state = s;
    ss->in_state_ms = 0;
    ss->t_settled = ss->t_no_current = ss->t_leak = 0;
}

/* Everything off now: when the control itself can't be trusted */
static void trip_now(soft_starter_t *ss, uint16_t fault)
{
    outputs_off(ss);
    ss->faults |= fault;
    if (ss->state != AQS_STATE_FAULT) enter(ss, AQS_STATE_FAULT);
}

/* The triacs take the current first, so the relays open without an arc */
static void open_relays(soft_starter_t *ss)
{
    ss->out.gates = GATES_FULL;
    enter(ss, AQS_STATE_BYPASS_OPEN);
}

static void trip(soft_starter_t *ss, uint16_t fault)
{
    if (ss->state == AQS_STATE_RUN || ss->state == AQS_STATE_BYPASS_CLOSE) {
        ss->faults |= fault;
        open_relays(ss);
    } else if (ss->state == AQS_STATE_BYPASS_OPEN) {
        ss->faults |= fault;        /* already on its way */
    } else {
        trip_now(ss, fault);
    }
}

void ss_init(soft_starter_t *ss, uint8_t board, bool after_watchdog)
{
    *ss = (soft_starter_t){0};
    ss->board = aqs_board(board);
    aqs_params_default(&ss->params, board);
    outputs_off(ss);
    if (after_watchdog || !ss->board) trip_now(ss, AQS_FAULT_INTERNAL);
}

bool ss_motor_on(const soft_starter_t *ss)
{
    return ss->state >= AQS_STATE_PRECHECK && ss->state <= AQS_STATE_BYPASS_OPEN;
}

aqs_ack_t ss_set_params(soft_starter_t *ss, const aqs_params_t *p)
{
    if (ss->state != AQS_STATE_IDLE && ss->state != AQS_STATE_FAULT) return AQS_ACK_BAD_STATE;
    if (!ss->board || !aqs_params_valid(p, ss->board->id)) return AQS_ACK_BAD_VALUE;
    ss->params = *p;
    return AQS_ACK_OK;
}

aqs_ack_t ss_start(soft_starter_t *ss, bool enable)
{
    if (!ss->board || ss->state != AQS_STATE_IDLE || !enable) return AQS_ACK_BAD_STATE;
    if (!ss->mains_ok || ss->overload / (overload_trip(ss) / 100u) >= RESTART_MAX_PCT ||
        ss->triac_mJ > triac(ss)->restart_mJ) return AQS_ACK_NOT_READY;
    ss->since_start_ms = 0;
    ss->ramp_q = 0;
    ss->precheck_ms = 0;
    ss->t_imbalance = ss->t_locked = ss->t_voltage = ss->t_phase = ss->t_clip = 0;
    enter(ss, AQS_STATE_PRECHECK);
    return AQS_ACK_OK;
}

void ss_stop(soft_starter_t *ss)
{
    switch (ss->state) {
    case AQS_STATE_RUN:
    case AQS_STATE_BYPASS_CLOSE:
        open_relays(ss);
        break;
    case AQS_STATE_PRECHECK:
    case AQS_STATE_RAMP:
    case AQS_STATE_FULL:
        outputs_off(ss);
        enter(ss, AQS_STATE_VERIFY_OFF);
        break;
    default:
        break;
    }
}

void ss_stop_now(soft_starter_t *ss)
{
    outputs_off(ss);
    if (ss_motor_on(ss)) enter(ss, ss->faults ? AQS_STATE_FAULT : AQS_STATE_VERIFY_OFF);
}

static bool any_current(const soft_starter_t *ss, const pm_result_t *m)
{
    for (int i = 0; i < phases(ss); i++) if (m->current_cA[i] >= ss->params.min_current_cA) return true;
    return false;
}

static bool all_current(const soft_starter_t *ss, const pm_result_t *m)
{
    for (int i = 0; i < phases(ss); i++) if (m->current_cA[i] < ss->params.min_current_cA) return false;
    return true;
}

static uint16_t max_current(const pm_result_t *m)
{
    uint16_t v = m->current_cA[0];
    if (m->current_cA[1] > v) v = m->current_cA[1];
    if (m->current_cA[2] > v) v = m->current_cA[2];
    return v;
}

aqs_ack_t ss_clear_fault(soft_starter_t *ss, bool enable)
{
    if (ss->state != AQS_STATE_FAULT) return AQS_ACK_OK;
    /* ENABLE must have been withdrawn, and any current must be gone */
    if (!ss->board || enable || ss->in_state_ms < CLEAR_AFTER_MS || ss->t_leak) return AQS_ACK_BAD_STATE;
    ss->faults = 0;
    enter(ss, AQS_STATE_IDLE);
    return AQS_ACK_OK;
}

/* Counts how long a condition has held, in ms */
static bool held(uint16_t *t, bool condition, uint16_t limit_ms)
{
    if (!condition) *t = 0;
    else if (*t < 60000u) (*t)++;
    return *t >= limit_ms;
}

static void judge_mains(soft_starter_t *ss, const pm_result_t *m)
{
    uint16_t bad = 0;
    for (int i = 0; i < phases(ss); i++) {
        if (m->voltage_dV[i] < ss->params.voltage_min_V * 5u) bad |= AQS_FAULT_PHASE_LOSS;
        else if (m->voltage_dV[i] < ss->params.voltage_min_V * 10u ||
                 m->voltage_dV[i] > ss->params.voltage_max_V * 10u) bad |= AQS_FAULT_VOLTAGE;
    }
    /* The angle only matters for the ramp. Later on, the PLL needs 10 good cycles
     * to lock again after a short dip, which must not count as a missing phase */
    bool angle_needed = ss->state < AQS_STATE_FULL || ss->state > AQS_STATE_BYPASS_OPEN;
    if (!bad && !m->locked && angle_needed) bad = AQS_FAULT_PHASE_LOSS;
    if (!bad && phases(ss) == 3 && ((ss->params.phase_order == 1 && m->reversed) ||
                 (ss->params.phase_order == 2 && !m->reversed))) bad = AQS_FAULT_SEQUENCE;
    ss->mains_fault = bad;
    ss->mains_ok = bad == 0;
}

static void overload_update(soft_starter_t *ss, const pm_result_t *m)
{
    /* Once per mains cycle; 20 ms stands for a cycle, at 60 Hz it errs on the safe side */
    uint32_t ratio_q8 = ((uint32_t)max_current(m) << 8) / ss->params.motor_current_cA;
    if (ratio_q8 > 4095) ratio_q8 = 4095;
    uint32_t sq_q8 = (ratio_q8 * ratio_q8) >> 8;
    if (sq_q8 > I2T_FLOOR_Q8) {
        ss->overload += (sq_q8 - I2T_FLOOR_Q8) * 20u;
    } else {
        uint32_t cool = overload_trip(ss) / (COOLING_S * 50u);
        ss->overload = ss->overload > cool ? ss->overload - cool : 0;
    }
}

/* Once per mains cycle, like the overload */
static void triac_update(soft_starter_t *ss, const pm_result_t *m)
{
    const triac_t *t = triac(ss);
    uint32_t i = max_current(m);
    ss->triac_mJ -= (ss->triac_mJ + t->cooling_cycles - 1u) / t->cooling_cycles;
    if (ss->out.gates != GATES_OFF)
        ss->triac_mJ += (t->threshold_mV * i / 100u + t->slope_mohm * (i * i / 100u) / 100u) / 50u;
}

/* Close to the end of the current sensor's range. Phase control makes the peaks
 * higher for the same RMS, so a large motor gets there before ramp_limit_cA. */
static bool near_range(const soft_starter_t *ss, const pm_result_t *m)
{
    for (int i = 0; i < phases(ss); i++)
        if (m->peak_cA[i] * 100u >= ss->params.sensor_range_cA * 92u) return true;
    return false;
}

static bool unbalanced(const soft_starter_t *ss, const pm_result_t *m)
{
    uint32_t mean = ((uint32_t)m->current_cA[0] + m->current_cA[1] + m->current_cA[2]) / 3u;
    if (phases(ss) != 3 || !ss->params.imbalance_pct || mean < ss->params.min_current_cA) return false;
    for (int i = 0; i < 3; i++) {
        uint32_t d = m->current_cA[i] > mean ? m->current_cA[i] - mean : mean - m->current_cA[i];
        if (d * 100u > mean * ss->params.imbalance_pct) return true;
    }
    return false;
}

/* No current because there is no mains: protect() reports that, and it must not
 * look like a broken relay or a missing motor */
static bool phase_gone(const soft_starter_t *ss) { return (ss->mains_fault & AQS_FAULT_PHASE_LOSS) != 0; }

/* Protections in force from the first firing until the relays open */
static void protect(soft_starter_t *ss, const pm_result_t *m)
{
    if (held(&ss->t_phase, (ss->mains_fault & (AQS_FAULT_PHASE_LOSS | AQS_FAULT_SEQUENCE)) != 0, 200))
        trip(ss, ss->mains_fault);
    if (held(&ss->t_voltage, (ss->mains_fault & AQS_FAULT_VOLTAGE) != 0, 1000))
        trip(ss, AQS_FAULT_VOLTAGE);
    /* Up to speed and beyond the sensor's range: a jammed motor. 4 times the
     * rated current of a large one is more than the sensor can show. */
    if (held(&ss->t_clip, m->clipped, 200))
        trip(ss, ss->state == AQS_STATE_RUN ? AQS_FAULT_LOCKED_ROTOR : AQS_FAULT_SENSOR);
    if (ss->overload >= overload_trip(ss) || ss->triac_mJ >= triac(ss)->max_mJ) trip(ss, AQS_FAULT_OVERLOAD);
}

/* Before the ramp: good mains, and no way for current to flow. One welded relay
 * or shorted triac alone carries nothing, but leaves the motor live. It shows
 * when the other triacs are fired one at a time: on a sound board the current
 * has no way back. On the C1 the motor is on the neutral: a welded path runs it
 * at once, which any_current() has already seen, and there is nothing to fire. */
static void precheck(soft_starter_t *ss, const pm_result_t *m)
{
    if (any_current(ss, m)) {
        trip(ss, AQS_FAULT_CURRENT_OFF);
        return;
    }
    ss->out.gates = GATES_OFF;
    if (!ss->mains_ok) {
        ss->precheck_ms = 0;
        if (ss->in_state_ms >= PRECHECK_MAX_MS) trip(ss, ss->mains_fault);
        return;
    }
    if (++ss->precheck_ms < PRECHECK_MS) return;
    uint32_t test = (ss->precheck_ms - PRECHECK_MS) / TRIAC_TEST_MS;
    if (phases(ss) == 3 && test < 3) {
        ss->out.firing_angle = PM_DEG(TRIAC_TEST_DEG);
        ss->out.gates = (gate_mode_t)(GATES_ONLY_L1 + test);
    } else if (phases(ss) == 1 || test > 3) {       /* a pause first, for the last measurement */
        ss->out.firing_angle = PM_DEG(ss->params.start_angle_deg);
        ss->out.gates = GATES_PHASE;
        enter(ss, AQS_STATE_RAMP);
    }
}

void ss_tick(soft_starter_t *ss, const ss_input_t *in)
{
    const pm_result_t *m = in->meas;
    ss->in_state_ms++;
    if (in->new_cycle) {
        judge_mains(ss, m);
        overload_update(ss, m);
        triac_update(ss, m);
    }
    if (held(&ss->t_adc, !in->adc_ok, 5)) {
        ss->mains_ok = false;
        trip_now(ss, AQS_FAULT_SENSOR);
        return;
    }

    if (ss_motor_on(ss)) {
        ss->since_start_ms++;
        if (!in->enable || in->enable_dropped) trip_now(ss, AQS_FAULT_ENABLE_LOST);
        if (!in->link_ok) trip_now(ss, AQS_FAULT_LINK);
        if (ss->state != AQS_STATE_FAULT && ss->state != AQS_STATE_PRECHECK) protect(ss, m);
    }

    switch (ss->state) {
    case AQS_STATE_IDLE:
        /* Nothing is commanded: any current means a welded contact or a dead triac */
        if (held(&ss->t_leak, any_current(ss, m), 500)) trip(ss, AQS_FAULT_CURRENT_OFF);
        break;

    case AQS_STATE_PRECHECK:
        precheck(ss, m);
        break;

    case AQS_STATE_RAMP: {
        /* The ramp stands still while the current is over the limit; ramp_max_ms
         * still counts, so a motor that cannot get going does trip */
        if ((!ss->params.ramp_limit_cA || max_current(m) <= ss->params.ramp_limit_cA) && !near_range(ss, m))
            ss->ramp_q++;
        uint32_t start = PM_DEG(ss->params.start_angle_deg);
        uint32_t left = ss->ramp_q < ss->params.ramp_time_ms ? ss->params.ramp_time_ms - ss->ramp_q : 0;
        uint32_t angle = start * left / ss->params.ramp_time_ms;
        if (angle <= PM_DEG(FULL_ANGLE_DEG)) {
            ss->out.firing_angle = 0;
            ss->out.gates = GATES_FULL;
            enter(ss, AQS_STATE_FULL);
        } else {
            ss->out.firing_angle = (uint16_t)angle;
        }
        if (ss->since_start_ms >= ss->params.ramp_max_ms) trip(ss, AQS_FAULT_RAMP_TIMEOUT);
        break;
    }

    case AQS_STATE_FULL:
        if (held(&ss->t_no_current, !all_current(ss, m) && !phase_gone(ss), 200)) {
            trip(ss, any_current(ss, m) ? AQS_FAULT_IMBALANCE : AQS_FAULT_NO_MOTOR);
        } else if (held(&ss->t_settled, all_current(ss, m) && !m->clipped &&
                        max_current(m) < 2u * ss->params.motor_current_cA, SETTLE_MS)) {
            /* Up to speed: the starting current has gone. The only evidence the
             * board has, there is no speed or contact feedback. */
            ss->out.bypass = true;
            enter(ss, AQS_STATE_BYPASS_CLOSE);
        } else if (ss->since_start_ms >= ss->params.ramp_max_ms) {
            trip(ss, AQS_FAULT_RAMP_TIMEOUT);
        }
        break;

    case AQS_STATE_BYPASS_CLOSE:
        if (ss->in_state_ms >= RELAY_CLOSE_MS) {
            ss->out.gates = GATES_OFF;
            enter(ss, AQS_STATE_RUN);
        }
        break;

    case AQS_STATE_RUN:
        if (ss->in_state_ms < RUN_GRACE_MS) break;
        /* With the triacs off, a phase without current is a relay that stayed open.
         * The two relays of the C1 are in parallel: one alone does not show. */
        if (held(&ss->t_no_current, !all_current(ss, m) && !phase_gone(ss), 100)) trip(ss, AQS_FAULT_BYPASS);
        if (held(&ss->t_locked, max_current(m) > 4u * ss->params.motor_current_cA, 500))
            trip(ss, AQS_FAULT_LOCKED_ROTOR);
        if (held(&ss->t_imbalance, unbalanced(ss, m), 2000)) trip(ss, AQS_FAULT_IMBALANCE);
        break;

    case AQS_STATE_BYPASS_OPEN:
        ss->out.bypass = false;
        if (ss->in_state_ms >= RELAY_OPEN_MS) {
            outputs_off(ss);
            enter(ss, ss->faults ? AQS_STATE_FAULT : AQS_STATE_VERIFY_OFF);
        }
        break;

    case AQS_STATE_VERIFY_OFF:
        if (ss->in_state_ms < OFF_BLANK_MS) break;
        if (!any_current(ss, m)) enter(ss, AQS_STATE_IDLE);
        else if (ss->in_state_ms >= OFF_MAX_MS) trip(ss, AQS_FAULT_CURRENT_OFF);
        break;

    case AQS_STATE_FAULT:
        outputs_off(ss);
        if (held(&ss->t_leak, any_current(ss, m), 500) && ss->in_state_ms > OFF_MAX_MS)
            ss->faults |= AQS_FAULT_CURRENT_OFF;
        break;
    }
}
