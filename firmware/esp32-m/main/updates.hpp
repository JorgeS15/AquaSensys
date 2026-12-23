/* Firmware updates: from the browser, from the card, and from GitHub */
#pragma once
#include <cstdint>
#include <string>
#include <ArduinoJson.h>
#include "esp_ota_ops.h"

// Writes one firmware image to the spare slot. Stops the pump first and
// refuses anything that is not a v4 Monitor Board firmware.
class FirmwareWriter {
public:
    ~FirmwareWriter() { abort(); }
    std::string begin(uint32_t size);           // each returns "" or what is wrong
    std::string write(const uint8_t *data, size_t len);
    std::string finish();                       // checks it and makes it the next to start
    void abort();
private:
    std::string check_header();
    const esp_partition_t *slot_ = nullptr;
    esp_ota_handle_t handle_ = 0;
    std::string head_;
    bool open_ = false, checked_ = false, holding_ = false;
};

void updates_begin();
bool updates_busy();
void updates_request_check();
bool updates_request_install(std::string &why);
void updates_status(JsonDocument &d);           // /api/update
void updates_mqtt(JsonDocument &d);
bool updates_take_changed();                    // true once after each change
std::string updates_from_card();                // /update.bin
