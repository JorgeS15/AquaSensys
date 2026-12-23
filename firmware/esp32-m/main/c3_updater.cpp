#include "c3_updater.hpp"

#include <algorithm>
#include <cstring>
#include "board.hpp"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

extern const uint8_t image_start[] asm("_binary_c3_firmware_bin_start");
extern const uint8_t image_end[]   asm("_binary_c3_firmware_bin_end");

static const char *TAG = "c3 update";
const char *const c3_no_answer = "the C3's bootloader does not answer";

static constexpr uint32_t kFlash = 0x08000000;
static constexpr size_t kFlashSize = 64 * 1024, kPage = 2048, kBlock = 256;
static constexpr size_t kInfoAt = 0xC0;             // see app.c in the C3 firmware
static constexpr uint8_t ACK = 0x79;
static void (*keep_alive)();

const C3Image &c3_image()
{
    static const C3Image image = [] {
        C3Image i;
        i.data = image_start;
        i.size = (size_t)(image_end - image_start);
        const uint8_t *info = i.data + kInfoAt;
        i.valid = i.size > 1024 && i.size <= kFlashSize && !memcmp(info, "AQC3", 4) && info[7] == AQS_BOARD_C3;
        if (i.valid) { i.major = info[4]; i.minor = info[5]; i.patch = info[6]; }
        return i;
    }();
    return image;
}

static void pause_ms(uint32_t ms)
{
    keep_alive();
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static bool wait_ack(uint32_t ms)
{
    uint8_t b = 0;
    keep_alive();
    return uart_read_bytes(C3_UART, &b, 1, pdMS_TO_TICKS(ms)) == 1 && b == ACK;
}

static bool command(uint8_t c)
{
    const uint8_t f[2] = { c, (uint8_t)~c };
    uart_flush_input(C3_UART);
    uart_write_bytes(C3_UART, f, 2);
    return wait_ack(200);
}

// Data followed by its XOR, as the bootloader wants it
static bool send_checked(const uint8_t *d, size_t n, uint32_t ms)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < n; i++) sum ^= d[i];
    uart_write_bytes(C3_UART, d, n);
    uart_write_bytes(C3_UART, &sum, 1);
    return wait_ack(ms);
}

static bool send_address(uint32_t a)
{
    const uint8_t b[4] = { (uint8_t)(a >> 24), (uint8_t)(a >> 16), (uint8_t)(a >> 8), (uint8_t)a };
    return send_checked(b, 4, 200);
}

static void reset_c3(bool bootloader)
{
    gpio_set_level(PIN_C3_BOOT0, bootloader);
    gpio_set_direction(PIN_C3_BOOT0, GPIO_MODE_OUTPUT);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(PIN_C3_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_C3_RESET, 1);
    pause_ms(100);
}

static bool enter_bootloader()
{
    uart_set_parity(C3_UART, UART_PARITY_EVEN);
    for (int i = 0; i < 3; i++) {
        reset_c3(true);
        uart_flush_input(C3_UART);
        const uint8_t sync = 0x7F;
        uart_write_bytes(C3_UART, &sync, 1);
        if (wait_ack(300)) return true;
    }
    return false;
}

static bool right_chip()
{
    uint8_t r[3];
    if (!command(0x02) || uart_read_bytes(C3_UART, r, 3, pdMS_TO_TICKS(200)) != 3 || !wait_ack(200)) return false;
    return r[0] == 1 && ((r[1] << 8) | r[2]) == 0x466;      // STM32G031/G041
}

static bool erase(size_t pages)
{
    uint8_t f[2 + 2 * kFlashSize / kPage];
    size_t n = 0;
    f[n++] = 0;
    f[n++] = (uint8_t)(pages - 1);
    for (size_t p = 0; p < pages; p++) {
        f[n++] = 0;
        f[n++] = (uint8_t)p;
    }
    return command(0x44) && send_checked(f, n, 3000);
}

static bool write_block(size_t at)
{
    const C3Image &im = c3_image();
    uint8_t f[1 + kBlock];
    memset(f, 0xFF, sizeof f);
    f[0] = kBlock - 1;
    memcpy(f + 1, im.data + at, std::min(kBlock, im.size - at));
    return command(0x31) && send_address(kFlash + at) && send_checked(f, sizeof f, 500);
}

static bool verify_block(size_t at)
{
    const C3Image &im = c3_image();
    uint8_t got[kBlock];
    if (!command(0x11) || !send_address(kFlash + at) || !command(kBlock - 1)) return false;
    if (uart_read_bytes(C3_UART, got, kBlock, pdMS_TO_TICKS(300)) != (int)kBlock) return false;
    return !memcmp(got, im.data + at, std::min(kBlock, im.size - at));
}

static const char *write_all()
{
    const size_t size = c3_image().size;
    if (!erase((size + kPage - 1) / kPage)) return "the C3 could not be erased";
    // The first block goes last: until it is there the chip counts as empty,
    // and an update cut short starts the bootloader again instead of half a program
    for (size_t at = kBlock; at < size; at += kBlock)
        if (!write_block(at)) return "writing the C3 failed";
    if (!write_block(0)) return "writing the C3 failed";
    for (size_t at = 0; at < size; at += kBlock)
        if (!verify_block(at)) return "the C3 firmware does not read back right";
    return nullptr;
}

static bool comes_alive(const std::atomic<uint32_t> &edges)
{
    const uint32_t before = edges;
    for (int i = 0; i < 15; i++) {
        pause_ms(100);
        if (edges - before >= 4) return true;
    }
    return false;
}

const char *c3_update(void (*alive)(), const std::atomic<uint32_t> &edges)
{
    keep_alive = alive;
    gpio_set_level(PIN_C3_ENABLE, 0);
    const char *err = nullptr;
    if (!enter_bootloader()) err = c3_no_answer;
    else if (!right_chip()) err = "the chip on the C3 is not an STM32G031";
    else if ((err = write_all())) {
        ESP_LOGW(TAG, "%s; trying once more", err);
        err = enter_bootloader() ? write_all() : c3_no_answer;
    }

    uart_wait_tx_done(C3_UART, pdMS_TO_TICKS(100));
    reset_c3(false);
    if (!err && !comes_alive(edges)) {
        // A chip that was blank keeps starting its bootloader until the next
        // power-on: start the program from there
        if (enter_bootloader() && command(0x21)) send_address(kFlash);
        gpio_set_level(PIN_C3_BOOT0, 0);
        if (!comes_alive(edges)) err = "the C3 does not start after the update";
    }
    gpio_set_level(PIN_C3_BOOT0, 0);
    gpio_set_direction(PIN_C3_BOOT0, GPIO_MODE_INPUT);      // the board pulls it down
    uart_set_parity(C3_UART, UART_PARITY_DISABLE);
    uart_flush_input(C3_UART);
    return err;
}
