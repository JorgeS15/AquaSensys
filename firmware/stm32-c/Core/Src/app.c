/* AquaSensys Control Boards C1 and C3: soft starter with bypass, for one phase
 * or three. The same image runs on both and asks the jumper which one it is.
 * Ties the modules together; the host tests run this file too. */
#include "board.h"
#include "firing.h"
#include "link_slave.h"
#include "power_meas.h"
#include "soft_starter.h"
#include "version.h"

/* Read by the ESP32 in the image itself, at offset 0xC0, right after the
 * vector table: it refuses to write anything that does not carry it. */
typedef struct {
    char    magic[4];
    uint8_t major, minor, patch, reserved;
} image_info_t;
__attribute__((section(".aqs_info"), used))
const image_info_t image_info = { {'A','Q','C','B'}, C3_FW_MAJOR, C3_FW_MINOR, C3_FW_PATCH, 0 };

static power_meas_t   pm;
static soft_starter_t ss;
static link_slave_t   link;
static uint8_t        phases;

/* The jumper grounds one of two pins, so a missing one, a bridge over both and a
 * broken track all read as "unknown". It must also agree with the board: phases
 * 2 and 3 have no current sensors on a C1. The wrong answer would scale the
 * current three times too low and leave the motor without protection. */
uint8_t board_judge(bool c1_strap, bool c3_strap, unsigned floating)
{
    if (c1_strap && !c3_strap && floating == 2) return AQS_BOARD_C1;
    if (c3_strap && !c1_strap && floating == 0) return AQS_BOARD_C3;
    return AQS_BOARD_UNKNOWN;
}

/* Main loop -> interrupt */
static volatile uint8_t  gate_mode = GATES_OFF;
static volatile uint16_t firing_angle;
static volatile bool     bypass;
static volatile bool     reversed;
static volatile uint16_t phase_shift;
static volatile uint8_t  loop_age;          /* 1/20 ms steps since the loop last ran, x20 */
/* Interrupt -> main loop */
static volatile uint32_t samples;
static volatile bool     enable_dropped;

/* 20 kHz. The gates and the relays are driven from here only, so that they
 * drop within 50 us of ENABLE going low, and within 20 ms of the main loop
 * getting stuck (the watchdog then resets the chip). */
void app_sample_isr(const uint16_t raw[PM_CHANNELS])
{
    static uint8_t div;
    pm_sample(&pm, raw);
    samples++;
    if (++div >= PM_SAMPLE_HZ / 1000u) {
        div = 0;
        if (loop_age < 255) loop_age++;
    }

    bool allowed = board_enable_line();
    if (!allowed) enable_dropped = true;
    /* Once dropped it stays off until the main loop has seen it and tripped */
    if (enable_dropped || loop_age > 20) allowed = false;

    uint16_t theta = (uint16_t)((pm.theta >> 16) + phase_shift);
    board_set_gates(allowed ? firing_gates((gate_mode_t)gate_mode, phases, theta, firing_angle, reversed) : 0);
    board_set_bypass(allowed && bypass);
}

static void led(uint32_t now)
{
    /* Fault: fast blink. Linked: a short flash a second. No link: slow blink. */
    if (ss.state == AQS_STATE_FAULT) board_set_led(now % 250u < 125u);
    else if (ss_motor_on(&ss))       board_set_led(true);
    else if (link_slave_ok(&link))   board_set_led(now % 1000u < 50u);
    else                             board_set_led(now % 2000u < 1000u);
}

static uint32_t last, last_samples;
static bool alive, cycle;

void app_init(void)
{
    board_init();
    const aqs_board_t *b = aqs_board(board_id());
    phases = b ? b->phases : 3;
    pm_init(&pm, phases, board_vrefint_cal());
    ss_init(&ss, board_id(), board_was_watchdog());
    const aqs_info_t info = {
        .fw_major = C3_FW_MAJOR, .fw_minor = C3_FW_MINOR, .fw_patch = C3_FW_PATCH,
        .board = board_id(), .reset_flags = board_reset_flags(),
    };
    link_slave_init(&link, &ss, board_uart_send, &info);
    last = board_ms();
    board_start_sampling();
}

/* One pass of the main loop */
void app_poll(void)
{
    uint32_t now = board_ms();
    uint8_t b;
    while (board_uart_read(&b)) link_slave_rx(&link, b, now);
    if (pm_process(&pm, &ss.params)) cycle = true;     /* kept for the next tick */

    while (last != now) {
        last++;
        uint32_t s = samples;
        const ss_input_t in = {
            .enable = board_enable_line(),
            .enable_dropped = enable_dropped,
            .adc_ok = s != last_samples,
            .link_ok = link_slave_ok(&link),
            .new_cycle = cycle,
            .meas = &pm.result,
        };
        link_slave_tick(&link, in.enable, &pm.result, now);
        ss_tick(&ss, &in);
        cycle = false;
        /* Several late passes in a row share one batch of samples */
        if (last == now) last_samples = s;

        firing_angle = ss.out.firing_angle;
        reversed = pm.result.reversed;
        phase_shift = (uint16_t)((int32_t)ss.params.phase_shift_cdeg * 65536 / 36000);
        bypass = ss.out.bypass;
        gate_mode = (uint8_t)ss.out.gates;
        /* Only once the state machine has the outputs off may the
         * interrupt forget that ENABLE dropped */
        if (!ss_motor_on(&ss) && in.enable) enable_dropped = false;

        if (now % 50u == 0 && last == now) board_set_alive(alive = !alive);
        led(now);
        if (in.adc_ok) board_watchdog_refresh();
    }
    loop_age = 0;
}
