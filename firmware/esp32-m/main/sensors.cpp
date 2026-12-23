#include "sensors.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include "board.hpp"
#include "driver/pulse_cnt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "storage.hpp"

// Divider and series resistors between a pressure sensor and the ADC, from
// the board's values. The ADC reference and the sensors share the same 5 V.
static constexpr float kPressureGain = 0.87533f;
static constexpr float kAdcVolts = 5.0f;
static constexpr int kPeriodMs = 250;

static spi_device_handle_t adc;
static pcnt_unit_handle_t counter;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static Readings shared;

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000); }

static uint16_t adc_read(int channel)
{
    spi_transaction_t t = {};
    t.flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA;
    t.length = 24;
    t.tx_data[0] = 0x06;                        // start, single-ended
    t.tx_data[1] = (uint8_t)(channel << 6);
    if (spi_device_polling_transmit(adc, &t) != ESP_OK) return 0;
    return (uint16_t)(((t.rx_data[1] & 0x0F) << 8) | t.rx_data[2]);
}

static float water_temperature(float volts, float offset)
{
    // 100 k to 5 V, NTC 100 k to ground; a missing or shorted probe pins it to a rail
    if (volts < 0.05f || volts > 4.95f) return NAN;
    const float kohm = 100.0f / (kAdcVolts / volts - 1);
    const float c = -26.92f * logf(kohm) + 0.0796f * kohm + 126.29f;
    return std::isfinite(c) ? c + offset : NAN;
}

static void read_once(Readings &r)
{
    static int last_count;
    static uint32_t flow_since = now_ms();
    const Config c = config_get();

    float mean[ADC_COUNT];
    for (int ch = 0; ch < ADC_COUNT; ch++) {
        uint32_t sum = 0;
        for (int i = 0; i < 16; i++) sum += adc_read(ch);
        mean[ch] = sum / 16.0f / 4096.0f;
        r.raw[ch] = (uint16_t)(sum / 16);
    }
    auto pressure = [&](int ch, float offset) {
        return pressure_from_ratio(c, mean[ch] / kPressureGain) + c.pressure_offset + offset;
    };
    r.pressure_in = pressure(ADC_PRESSURE_IN, c.pressure_in_offset);
    r.pressure_out = pressure(ADC_PRESSURE_OUT, c.pressure_out_offset);
    r.water = water_temperature(mean[ADC_WATER] * kAdcVolts, c.temp_offset);
    r.ambient = mean[ADC_AMBIENT] * kAdcVolts * 100;    // LM35: 10 mV per degree
    r.supply_ok = gpio_get_level(PIN_SENS_OK) != 0;

    const uint32_t now = now_ms(), elapsed = now - flow_since;
    if (elapsed >= 1000) {
        int count = last_count;
        pcnt_unit_get_count(counter, &count);
        const uint32_t pulses = (uint32_t)count - (uint32_t)last_count;
        last_count = count;
        flow_since = now;
        r.flow_pulses += pulses;
        const float q = flow_from_pulses(c, pulses, elapsed);
        // More than the pipe can carry is noise. It shows the last good value,
        // and does not count as water for the dry-run protection.
        r.flow_valid = q <= c.max_flow_lpm;
        if (r.flow_valid) r.flow = q;
        else r.flow_rejected++;
    }
    r.at_ms = now;
    r.count++;
}

static void publish(const Readings &r)
{
    portENTER_CRITICAL(&lock);
    shared = r;
    portEXIT_CRITICAL(&lock);
}

Readings sensors_get()
{
    portENTER_CRITICAL(&lock);
    Readings r = shared;
    portEXIT_CRITICAL(&lock);
    return r;
}

static void task(void *)
{
    Readings r = sensors_get();
    TickType_t wake = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(kPeriodMs));
        read_once(r);
        publish(r);
    }
}

void sensors_begin()
{
    spi_device_interface_config_t dev = {};
    dev.clock_speed_hz = 1000000;
    dev.mode = 0;
    dev.spics_io_num = PIN_ADC_CS;
    dev.queue_size = 1;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI_BUS, &dev, &adc));

    gpio_config_t in = {};
    in.pin_bit_mask = 1ULL << PIN_SENS_OK;
    in.mode = GPIO_MODE_INPUT;
    ESP_ERROR_CHECK(gpio_config(&in));

    // Counted in hardware: no interrupt per pulse
    pcnt_unit_config_t unit = {};
    unit.low_limit = -1;
    unit.high_limit = 30000;
    unit.flags.accum_count = 1;
    ESP_ERROR_CHECK(pcnt_new_unit(&unit, &counter));
    pcnt_glitch_filter_config_t filter = {};
    filter.max_glitch_ns = 10000;
    ESP_ERROR_CHECK(pcnt_unit_set_glitch_filter(counter, &filter));
    pcnt_chan_config_t chan = {};
    chan.edge_gpio_num = PIN_FLOW;
    chan.level_gpio_num = -1;
    pcnt_channel_handle_t channel;
    ESP_ERROR_CHECK(pcnt_new_channel(counter, &chan, &channel));
    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(channel, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_HOLD));
    ESP_ERROR_CHECK(pcnt_unit_add_watch_point(counter, 30000));     // for accum_count
    ESP_ERROR_CHECK(pcnt_unit_enable(counter));
    ESP_ERROR_CHECK(pcnt_unit_clear_count(counter));
    ESP_ERROR_CHECK(pcnt_unit_start(counter));

    Readings r;
    read_once(r);
    publish(r);
    xTaskCreatePinnedToCore(task, "sensors", 4096, nullptr, 6, nullptr, 1);
}
