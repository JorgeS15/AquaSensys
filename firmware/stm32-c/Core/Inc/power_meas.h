/*
 * Mains and motor measurement: the phase voltages and currents, a PLL for the
 * firing angle, and RMS over whole mains cycles. Three phases on the C3, one on
 * the C1, whose unused inputs are left out and read as zero.
 *
 * pm_sample() runs in the ADC interrupt (20 kHz) and only adds and multiplies.
 * pm_process() runs in the main loop and does the divisions and square roots.
 * No hardware access here: the host tests run this same file.
 */
#ifndef POWER_MEAS_H
#define POWER_MEAS_H

#include <stdbool.h>
#include <stdint.h>
#include "aqs_link.h"

#define PM_SAMPLE_HZ    20000u
#define PM_CHANNELS     8u

typedef enum { PM_V1, PM_I1, PM_V2, PM_I2, PM_V3, PM_I3, PM_VREF, PM_TEMP } pm_channel_t;

/* Angles are fractions of a turn: 65536 = 360 degrees */
#define PM_DEG(d) ((uint16_t)(((uint32_t)(d) * 65536u) / 360u))

typedef struct {
    int32_t  sum[PM_CHANNELS];      /* of raw - 2048 */
    uint32_t sq[PM_CHANNELS];       /* of (raw - 2048)^2 */
    uint16_t min[PM_CHANNELS], max[PM_CHANNELS];
    uint32_t q_abs;                 /* PLL error, to judge the lock */
    int32_t  sequence;              /* > 0: L1-L2-L3 */
    uint16_t n;
} pm_window_t;

typedef struct {
    uint16_t voltage_dV[3];
    uint16_t current_cA[3];
    uint16_t peak_cA[3];
    uint16_t frequency_cHz;
    uint16_t vdda_mV;
    int16_t  board_temp_dC;         /* 0.1 C, AQS_TEMP_NONE without a sensor */
    bool     locked;                /* PLL follows the mains */
    bool     reversed;              /* L1-L3-L2 */
    bool     clipped;               /* a current passed the sensor's range */
    uint32_t cycles;                /* +1 per completed window */
} pm_result_t;

typedef struct {
    uint8_t  phases;                /* 1 or 3 */
    /* interrupt side */
    uint32_t theta;                 /* L1 phase-neutral voltage, 2^32 = one turn */
    int64_t  integ;                 /* frequency, increment per sample in Q16 */
    int16_t  v_lp[3];
    int16_t  seq_a, seq_b;
    uint8_t  seq_div;
    int32_t  sogi_a, sogi_b;        /* single phase: the voltage and its quadrature, Q8 */
    pm_window_t acc;
    /* interrupt -> main loop */
    pm_window_t done;
    volatile bool done_ready;
    /* main loop -> interrupt */
    volatile int16_t v_offset[3];   /* from 2048 */
    volatile uint32_t inv_amp_q8;
    volatile bool beta_negate;      /* reversed supply */
    /* main loop side */
    uint16_t vrefint_cal;           /* raw VREFINT at 3.0 V, from the factory area */
    uint8_t  lock_count;
    uint8_t  seq_count;
    uint8_t  settle;
    pm_result_t result;
} power_meas_t;

void pm_init(power_meas_t *pm, uint8_t phases, uint16_t vrefint_cal);
void pm_sample(power_meas_t *pm, const uint16_t raw[PM_CHANNELS]);
/* Returns true when a new mains cycle was worked out into pm->result */
bool pm_process(power_meas_t *pm, const aqs_params_t *params);

int32_t  pm_sin_q15(uint16_t angle);
int16_t  pm_ntc_dC(uint32_t raw);
uint32_t pm_isqrt(uint32_t v);

#endif
