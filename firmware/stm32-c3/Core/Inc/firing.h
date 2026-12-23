/*
 * Triac gates from the mains angle. Runs in the ADC interrupt.
 *
 * The motor has no neutral, so current only flows while two triacs conduct at
 * the same time. Each gate is held from the firing angle until 10 degrees
 * after the next phase fires (60 degrees later): that overlap is what starts
 * and keeps the current, at any firing angle and with an inductive load.
 */
#ifndef FIRING_H
#define FIRING_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    GATES_OFF,
    GATES_PHASE,    /* phase control at the firing angle */
    GATES_FULL,     /* on all the time */
    GATES_ONLY_L1,  /* one triac alone, to look for another path (see precheck()) */
    GATES_ONLY_L2,
    GATES_ONLY_L3,
} gate_mode_t;

/* theta: angle of the L1 phase-neutral voltage. Returns bit 0..2 = L1..L3 */
uint8_t firing_gates(gate_mode_t mode, uint16_t theta, uint16_t firing_angle, bool reversed);

#endif
