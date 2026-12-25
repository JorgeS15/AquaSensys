/* Writes the Control Board firmware embedded in this one, the same for C1 and C3, through the STM32's ROM
 * bootloader (ST AN3155) on the same serial line. */
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include "aqs_link.h"

struct C3Image {
    const uint8_t *data = nullptr;
    size_t size = 0;
    uint8_t major = 0, minor = 0, patch = 0;
    bool valid = false;
    bool matches(const aqs_info_t &i) const { return i.fw_major == major && i.fw_minor == minor && i.fw_patch == patch; }
};
const C3Image &c3_image();

extern const char *const c3_no_answer;      // returned when no bootloader answered

// Blocks for a few seconds. ENABLE must be low and the link suspended.
// Returns nullptr, or what failed. alive() is called often.
const char *c3_update(void (*alive)(), const std::atomic<uint32_t> &alive_edges);
