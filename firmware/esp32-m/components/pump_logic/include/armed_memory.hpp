/*
 * What to remember about the main switch, so that auto_resume can put it back
 * after a power cut.
 *
 * A power cut looks like a fault first: the C3 sees the phases go while the
 * ESP32 still runs for a moment on what is left in the 5 V supply. A fault of
 * that kind is therefore only remembered once the unit has outlived it. Any
 * other fault, and the main switch itself, count at once.
 */
#pragma once

#include <cstdint>
#include "aqs_link.h"
#include "pump_controller.hpp"

class ArmedMemory {
public:
    explicit ArmedMemory(bool saved) : armed_(saved) {}

    // The value to keep in flash
    bool update(const PumpController &p, uint16_t c3_faults, uint32_t now_ms)
    {
        if (p.main()) {
            armed_ = true;
            waiting_ = false;
        } else if (armed_ && !(p.latched() && looks_like_power_cut(p.fault(), c3_faults))) {
            armed_ = waiting_ = false;
        } else if (armed_ && !waiting_) {
            waiting_ = true;
            since_ = now_ms;
        } else if (armed_ && now_ms - since_ > kOutlivedMs) {
            armed_ = waiting_ = false;
        }
        return armed_;
    }

    static bool looks_like_power_cut(PumpFault f, uint16_t c3_faults)
    {
        constexpr uint16_t supply = AQS_FAULT_PHASE_LOSS | AQS_FAULT_VOLTAGE | AQS_FAULT_LINK | AQS_FAULT_ENABLE_LOST;
        switch (f) {
        case PumpFault::SensorSupply:
        case PumpFault::MotorLink:  return !(c3_faults & ~supply);
        case PumpFault::MotorBoard: return c3_faults && !(c3_faults & ~supply);
        default:                    return false;
        }
    }

private:
    static constexpr uint32_t kOutlivedMs = 5000;
    bool armed_, waiting_ = false;
    uint32_t since_ = 0;
};
