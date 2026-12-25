#include "power_meas.h"

#define INC_PER_HZ      214748u                     /* 2^32 / 20000 */
#define INC_MIN         (INC_PER_HZ * 40)
#define INC_MAX         (INC_PER_HZ * 70)

/* Second-order loop, 8 Hz natural frequency, critically damped:
 * Kp = 2 w = 100 1/s and Ki = w^2 = 2527 1/s^2, scaled to phase increments
 * per sample for an error in Q15 radians. */
#define PLL_KP          104
#define PLL_KI_Q16      8632

/* Volts (phase-neutral, RMS) x10 per millivolt RMS at the ADC, x1000:
 * the primary is fed through 4 x 56 k, the secondary loaded with 750 ohm */
#define DV_PER_MV_X1000 2987u

/* First quarter of a sine, Q15 */
static const uint16_t quarter[65] = {
    0, 804, 1608, 2410, 3212, 4011, 4808, 5602, 6393, 7179, 7962, 8739, 9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530, 18204, 18868, 19519, 20159, 20787,
    21403, 22005, 22594, 23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790, 27245, 27683,
    28105, 28510, 28898, 29268, 29621, 29956, 30273, 30571, 30852, 31113, 31356, 31580, 31785,
    31971, 32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757, 32767
};

int32_t pm_sin_q15(uint16_t angle)
{
    uint32_t pos = angle & 0x3FFFu;
    if (angle & 0x4000u) pos = 0x4000u - pos;
    uint32_t i = pos >> 8, frac = pos & 0xFFu;
    int32_t v = quarter[i];
    if (frac) v += ((int32_t)(quarter[i + 1] - quarter[i]) * (int32_t)frac) >> 8;
    return (angle & 0x8000u) ? -v : v;
}

/* TH1: 10 k NTC, B 3450 K (25/85 C), to ground, under 10 k to VDDA. The ADC
 * reference is VDDA too, so its value drops out. Counts from -20 to 120 C, one
 * every 10 C, worked out from B. */
int16_t pm_ntc_dC(uint32_t raw)
{
    static const uint16_t counts[] = {
        3632, 3372, 3041, 2657, 2249, 1853, 1495, 1188,
        937, 737, 580, 458, 365, 292, 236
    };
    const int last = (int)(sizeof counts / sizeof counts[0]) - 1;
    /* Off the scale: open, shorted or not fitted */
    if (raw > counts[0] || raw < counts[last]) return AQS_TEMP_NONE;
    int i = 1;
    while (raw < counts[i]) i++;
    uint32_t span = counts[i - 1] - counts[i];
    return (int16_t)(-200 + 100 * i - (int32_t)((raw - counts[i]) * 100u / span));
}

uint32_t pm_isqrt(uint32_t v)
{
    uint32_t root = 0, bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= root + bit) {
            v -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
        bit >>= 2;
    }
    return root;
}

static void window_reset(pm_window_t *w)
{
    for (unsigned i = 0; i < PM_CHANNELS; i++) {
        w->sum[i] = 0;
        w->sq[i] = 0;
        w->min[i] = 0xFFFF;
        w->max[i] = 0;
    }
    w->q_abs = 0;
    w->sequence = 0;
    w->n = 0;
}

void pm_init(power_meas_t *pm, uint8_t phases, uint16_t vrefint_cal)
{
    *pm = (power_meas_t){0};
    pm->phases = phases;
    pm->integ = (int64_t)(INC_PER_HZ * 50) << 16;
    pm->inv_amp_q8 = (32768u << 8) / 1352u;     /* 230 V */
    pm->vrefint_cal = vrefint_cal;
    pm->result.board_temp_dC = AQS_TEMP_NONE;
    pm->settle = 10;                            /* VBIAS needs ~25 ms, the offsets a few windows */
    window_reset(&pm->acc);
}

/* One phase has no second axis to turn against. A second-order generalised
 * integrator, tuned to the PLL's own frequency, makes it: alpha follows the
 * voltage, beta is a quarter turn behind it, and what is not mains is damped.
 * w is the angle per sample in Q20 radians: 2^32 increments are 2 pi. */
static void quadrature(power_meas_t *pm, int32_t v, int32_t *alpha, int32_t *beta)
{
    int32_t w = (int32_t)(((pm->integ >> 16) * 1608) >> 20);
    int32_t err = (((v * 256 - pm->sogi_a) * 181) >> 7) - pm->sogi_b;      /* gain sqrt(2) */
    pm->sogi_a += (int32_t)(((int64_t)err * w) >> 20);
    pm->sogi_b += (int32_t)(((int64_t)pm->sogi_a * w) >> 20);
    *alpha = pm->sogi_a >> 8;
    *beta = pm->sogi_b >> 8;
}

void pm_sample(power_meas_t *pm, const uint16_t raw[PM_CHANNELS])
{
    pm_window_t *w = &pm->acc;
    for (unsigned i = 0; i < PM_CHANNELS; i++) {
        int32_t x = (int32_t)raw[i] - 2048;
        w->sum[i] += x;
        w->sq[i] += (uint32_t)(x * x);
        if (raw[i] < w->min[i]) w->min[i] = raw[i];
        if (raw[i] > w->max[i]) w->max[i] = raw[i];
    }
    w->n++;

    int32_t va = (int32_t)raw[PM_V1] - 2048 - pm->v_offset[0];
    int32_t alpha, beta;
    if (pm->phases == 1) {
        quadrature(pm, va, &alpha, &beta);
    } else {
        int32_t vb = (int32_t)raw[PM_V2] - 2048 - pm->v_offset[1];
        int32_t vc = (int32_t)raw[PM_V3] - 2048 - pm->v_offset[2];

        /* Clarke, Q15 constants: alpha = (2a - b - c) / 3, beta = (b - c) / sqrt(3) */
        alpha = ((2 * va - vb - vc) * 10923) >> 15;
        beta  = ((vb - vc) * 18919) >> 15;

        /* Which way the vector turns, compared 1 ms apart */
        if (++pm->seq_div >= PM_SAMPLE_HZ / 1000u) {
            pm->seq_div = 0;
            w->sequence += (pm->seq_a * beta - pm->seq_b * alpha) >> 8;
            pm->seq_a = (int16_t)alpha;
            pm->seq_b = (int16_t)beta;
        }
        if (pm->beta_negate) beta = -beta;
    }

    /* With va = V sin(theta), beta = -V cos(theta), so the phase error is
     * alpha cos + beta sin */
    uint16_t th = (uint16_t)(pm->theta >> 16);
    int32_t q = (alpha * pm_sin_q15((uint16_t)(th + 0x4000u)) + beta * pm_sin_q15(th)) >> 15;
    q = (q * (int32_t)pm->inv_amp_q8) >> 8;
    if (q > 32767) q = 32767;
    if (q < -32767) q = -32767;
    w->q_abs += (uint32_t)(q < 0 ? -q : q) >> 4;

    pm->integ += (int64_t)(q * PLL_KI_Q16);
    if (pm->integ < ((int64_t)INC_MIN << 16)) pm->integ = (int64_t)INC_MIN << 16;
    if (pm->integ > ((int64_t)INC_MAX << 16)) pm->integ = (int64_t)INC_MAX << 16;

    uint32_t before = pm->theta;
    pm->theta += (uint32_t)((int32_t)(pm->integ >> 16) + q * PLL_KP);

    /* A window is one turn of the PLL: 285 samples at 70 Hz, 500 at 40 Hz */
    bool wrapped = before > 0xC0000000u && pm->theta < 0x40000000u;
    if ((wrapped && w->n >= 250) || w->n >= 520) {
        if (!pm->done_ready) {
            pm->done = *w;
            pm->done_ready = true;
        }
        window_reset(w);
    }
}

/* RMS around the mean, in raw counts x16 */
static uint32_t window_rms_q4(const pm_window_t *w, unsigned ch, int32_t mean)
{
    uint32_t msq_q8 = ((w->sq[ch] / w->n) << 8) + (((w->sq[ch] % w->n) << 8) / w->n);
    /* mean in counts is enough resolution for the voltages; currents add the
     * fraction below */
    int32_t frac_q4 = ((w->sum[ch] - mean * w->n) * 16) / (int32_t)w->n;
    int32_t mean_q4 = mean * 16 + frac_q4;
    uint32_t mean_sq_q8 = (uint32_t)(mean_q4 * mean_q4);
    return msq_q8 > mean_sq_q8 ? pm_isqrt(msq_q8 - mean_sq_q8) : 0;
}

static uint16_t sat16(uint32_t v) { return v > 65535u ? 65535u : (uint16_t)v; }

bool pm_process(power_meas_t *pm, const aqs_params_t *params)
{
    static const uint8_t vch[3] = { PM_V1, PM_V2, PM_V3 };
    static const uint8_t ich[3] = { PM_I1, PM_I2, PM_I3 };
    if (!pm->done_ready) return false;
    const pm_window_t *w = &pm->done;
    pm_result_t *r = &pm->result;

    uint32_t vref_raw = (uint32_t)(w->sum[PM_VREF] / (int32_t)w->n + 2048);
    uint32_t vdda = vref_raw ? 3000u * pm->vrefint_cal / vref_raw : 0;
    if (vdda < 2500 || vdda > 3900) vdda = 3300;
    r->vdda_mV = (uint16_t)vdda;
    r->board_temp_dC = pm_ntc_dC((uint32_t)(w->sum[PM_TEMP] / (int32_t)w->n + 2048));

    uint32_t amp = 0;
    bool clipped = false;
    uint32_t range_counts = (uint32_t)params->sensor_range_cA * params->sensor_mV_per_A_x100 / 10000u
                            * 4096u / 3300u;
    for (int i = 0; i < pm->phases; i++) {
        int32_t mean = w->sum[vch[i]] / (int32_t)w->n;
        pm->v_offset[i] = (int16_t)mean;
        uint32_t rms = window_rms_q4(w, vch[i], mean);
        amp += rms;
        uint32_t mv_q4 = rms * vdda / 4096u;
        r->voltage_dV[i] = sat16(mv_q4 * DV_PER_MV_X1000 / 1000u * params->voltage_gain_permille / 16000u);

        /* The ACS725 output follows its supply, as the ADC reference does, so
         * its sensitivity is taken at the nominal 3.3 V. The ACS724 of the C1
         * follows the 5 V instead: a few per cent of error between the two. */
        mean = w->sum[ich[i]] / (int32_t)w->n;
        rms = window_rms_q4(w, ich[i], mean);
        uint32_t uv = ((rms * 3300u) >> 3) * 125u >> 10;
        r->current_cA[i] = sat16(uv * 10u / params->sensor_mV_per_A_x100);
        int32_t up = (int32_t)w->max[ich[i]] - 2048 - mean;
        int32_t dn = mean + 2048 - (int32_t)w->min[ich[i]];
        uint32_t peak = (uint32_t)(up > dn ? up : dn);
        r->peak_cA[i] = sat16(peak * 3300u / 4096u * 10000u / params->sensor_mV_per_A_x100);
        if (peak * 100u >= range_counts * 97u) clipped = true;
    }
    r->clipped = clipped;

    /* amp is the sum of the RMS of each phase in Q4: peak = amp / 16 / phases * sqrt(2) */
    amp = amp * 1448u / (16u * 1024u * pm->phases);
    pm->inv_amp_q8 = (32768u << 8) / (amp < 200 ? 200 : amp);

    uint32_t inc = (uint32_t)(pm->integ >> 16);
    r->frequency_cHz = (uint16_t)(inc / (INC_PER_HZ / 100));

    /* Turning the other way for 5 cycles running: follow it that way */
    bool backwards = w->sequence < 0;
    if (backwards != pm->beta_negate) {
        if (++pm->seq_count >= 5) {
            pm->beta_negate = backwards;
            pm->seq_count = 0;
            pm->lock_count = 0;
        }
    } else {
        pm->seq_count = 0;
    }
    r->reversed = pm->beta_negate;

    /* Locked: 10 cycles with a mean error under ~5 degrees and a real amplitude */
    bool good = amp >= 400 && w->q_abs / w->n < (2900u >> 4) &&
                r->frequency_cHz >= 4500 && r->frequency_cHz <= 6500;
    if (!good) pm->lock_count = 0;
    else if (pm->lock_count < 10) pm->lock_count++;
    r->locked = pm->lock_count >= 10;

    pm->done_ready = false;
    if (pm->settle) {
        pm->settle--;
        return false;
    }
    r->cycles++;
    return true;
}
