#include "plant.hpp"
#include <cmath>
#include <cstdlib>
extern "C" {
#include "board.h"
}

Plant plant;
static uint32_t ms;
static int watchdog;

static double noise1() { return (std::rand() / double(RAND_MAX) - 0.5) * 2; }

void Plant::step_50us()
{
    constexpr int kSub = 10;
    const double dt = 50e-6 / kSub;
    // Locked rotor draws 6x the rated current; at speed the back-EMF leaves 1x
    const double z = 230 / (6 * rated_a), r = z * 0.6, l = z * 0.8 / (2 * M_PI * 50);
    double v[3];
    for (int s = 0; s < kSub; s++) {
        t += dt;
        const double w = 2 * M_PI * hz * t + phase0;
        for (int k = 0; k < 3; k++)
            v[k] = volts[k] * M_SQRT2 * std::sin(w + (reversed ? 1 : -1) * k * 2 * M_PI / 3);

        const bool coil = relay_cmd && enable();
        relay_t = coil == relay_closed ? 0 : relay_t + dt;
        if (relay_t > (coil ? 0.012 : 0.007)) {
            if (!coil)
                for (int k = 0; k < 3; k++)
                    if (!triac_on[k] && std::fabs(i[k]) > 0.05) arc = true;
            relay_closed = coil;
        }

        bool gate[3], relay[3], closed[3];
        int n = 0;
        double sum = 0;
        for (int k = 0; k < 3; k++) {
            gate[k] = (gates & (1 << k)) && enable();
            relay[k] = (relay_closed && stuck_open_relay != k) || welded_relay == k;
            if (gate[k]) triac_on[k] = true;    // conducts until the current passes zero
            closed[k] = k < phases() && (triac_on[k] || relay[k]) && motor_connected && open_phase != k;
            if (closed[k]) n++;
        }
        // C1: the neutral carries the current back, so a phase stands alone
        const bool neutral = phases() == 1;
        // No neutral: what flows in through some phases flows out through the others
        double excess = 0;
        for (int k = 0; k < 3; k++) if (closed[k]) excess += i[k];
        for (int k = 0; k < 3; k++) if (closed[k] && !neutral) i[k] -= excess / n;
        double drop[3];
        for (int k = 0; k < 3; k++) {
            drop[k] = v[k] * (1 - speed * 5 / 6.0) - r * i[k];
            if (closed[k]) sum += drop[k];
        }
        for (int k = 0; k < 3; k++) {
            if (!closed[k] || (n < 2 && !neutral)) {
                i[k] = 0;
                if (!gate[k]) triac_on[k] = false;
                continue;
            }
            const double before = i[k];
            i[k] += (drop[k] - (neutral ? 0 : sum / n)) / l * dt;
            // Lets go at zero, or where it fades below what holds a triac on
            const bool fading = std::fabs(i[k]) < 0.005 && std::fabs(i[k]) < std::fabs(before);
            if (!gate[k] && !relay[k] && (before * i[k] <= 0 || fading)) {
                i[k] = 0;
                triac_on[k] = false;
            }
        }
        // The speed follows the torque, roughly the current squared
        double drive = (i[0] * i[0] + i[1] * i[1] + i[2] * i[2]) / (phases() * rated_a * rated_a);
        if (neutral) drive = torque += (drive - torque) * dt / 0.02;     // one phase pulsates, inertia evens it out
        speed += (drive > 0.3 ? drive * (1.02 - speed) : -speed * 1.5) * dt;
        if (speed > 1) speed = 1;
        if (jammed) speed = 0;
    }
    for (int k = 0; k < 3; k++) {
        rms_window[k] += i[k] * i[k];
        if (std::fabs(i[k]) > max_peak_a) max_peak_a = std::fabs(i[k]);
    }
    if (++rms_n >= std::lround(20000 / hz)) {
        for (int k = 0; k < 3; k++) {
            rms[k] = std::sqrt(rms_window[k] / rms_n);
            rms_window[k] = 0;
            if (rms[k] > max_rms_a) max_rms_a = rms[k];
        }
        rms_n = 0;
    }

    if (c3_dead) {                      // the watchdog reset it into silence
        gates = 0;
        relay_cmd = false;
        return;
    }
    // Sensing: 3.348 mV at the ADC per volt of phase voltage; 66 mV/A around
    // 1.65 V on a C3, 20.93 mV/A around 1.70 V on a C1, whose sensor ends at 65 A
    auto adc = [&](double volt) {
        const double c = volt / 3.3 * 4096 + noise1() * noise;
        return (uint16_t)std::lround(c < 0 ? 0 : c > 4095 ? 4095 : c);
    };
    uint16_t raw[PM_CHANNELS];
    for (int k = 0; k < 3; k++) {
        if (k >= phases()) {            // nothing connected: anything at all
            raw[2 * k] = (uint16_t)(std::rand() % 4096);
            raw[2 * k + 1] = (uint16_t)(std::rand() % 4096);
            continue;
        }
        raw[2 * k] = adc(1.65 + 0.01 * k + v[k] * 3.348e-3);
        raw[2 * k + 1] = board == 1 ? adc(1.70 + std::fmax(-65, std::fmin(65, i[k])) * 0.02093)
                                    : adc(1.65 - 0.008 * k + i[k] * 0.066);
    }
    raw[PM_VREF] = adc(1.212);
    const double ntc = 10e3 * exp(3450 * (1 / (plant.board_c + 273.15) - 1 / 298.15));
    raw[PM_TEMP] = adc(plant.ntc_open ? 3.3 : 3.3 * ntc / (ntc + 10e3));
    app_sample_isr(raw);

    static int div;
    if (++div >= 20) {
        div = 0;
        ms++;
        if (++watchdog > 100) c3_dead = true;
    }
    app_poll();
}

void plant_reset(const Plant &p)
{
    plant = p;
    watchdog = 0;
    app_init();
}

extern "C" {
void board_init(void) {}
void board_start_sampling(void) {}
uint8_t board_id(void) { return board_judge(plant.strap_c1, plant.strap_c3, plant.board == 1 ? 2 : 0); }
uint32_t board_reset_flags(void) { return 0; }
bool board_was_watchdog(void) { return false; }
uint32_t board_ms(void) { return ms; }
uint16_t board_vrefint_cal(void) { return 1655; }       // 1.212 V at 3.0 V
void board_set_gates(uint8_t g) { plant.gates = g; }
void board_set_bypass(bool on) { plant.relay_cmd = on; }
bool board_enable_line(void) { return plant.enable(); }
void board_set_led(bool) {}
void board_set_alive(bool l)
{
    if (l != plant.alive) plant.alive_changed = true;
    plant.alive = l;
}
void board_uart_send(const uint8_t *d, size_t n)
{
    if (!plant.cable_cut) plant.to_esp.insert(plant.to_esp.end(), d, d + n);
}
bool board_uart_read(uint8_t *b)
{
    if (plant.to_c3.empty()) return false;
    *b = plant.to_c3.front();
    plant.to_c3.pop_front();
    return true;
}
void board_watchdog_refresh(void) { watchdog = 0; }
}
