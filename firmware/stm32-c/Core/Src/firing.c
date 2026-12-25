#include "firing.h"
#include "power_meas.h"

uint8_t firing_gates(gate_mode_t mode, uint8_t phases, uint16_t theta, uint16_t firing_angle, bool reversed)
{
    if (mode == GATES_OFF) return 0;
    if (phases == 1) {
        uint16_t half = theta & 0x7FFFu;
        if (mode == GATES_FULL) return 1;
        return mode == GATES_PHASE && half >= firing_angle && half < PM_DEG(170);
    }
    if (mode == GATES_FULL) return 7;

    uint32_t end = (uint32_t)firing_angle + PM_DEG(70);
    if (end < PM_DEG(150)) end = PM_DEG(150);

    /* L2 lags L1 by 120 degrees, or leads it when the supply is reversed */
    uint16_t step = reversed ? PM_DEG(120) : (uint16_t)(65536u - PM_DEG(120));
    uint8_t gates = 0;
    for (uint8_t i = 0; i < 3; i++) {
        uint32_t half = theta & 0x7FFFu;    /* position in the half cycle */
        if ((half >= firing_angle && half < end) || half + 0x8000u < end) gates |= (uint8_t)(1u << i);
        theta = (uint16_t)(theta + step);
    }
    /* The test of a single triac fires at the same angles, but never as a pair */
    return mode == GATES_PHASE ? gates : gates & (uint8_t)(1u << (mode - GATES_ONLY_L1));
}
