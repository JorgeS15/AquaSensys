/* Monitor Board v4.8.7, ESP32-WROOM-32E: pins */
#pragma once
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/uart.h"

// Control Board C3
constexpr gpio_num_t PIN_C3_ENABLE = GPIO_NUM_25;   // the only thing that lets the motor run
constexpr gpio_num_t PIN_C3_BOOT0  = GPIO_NUM_26;
constexpr gpio_num_t PIN_C3_RESET  = GPIO_NUM_27;   // open-drain buffer on the board: low = reset
constexpr gpio_num_t PIN_C3_ALIVE  = GPIO_NUM_35;
constexpr gpio_num_t PIN_C3_RX     = GPIO_NUM_16;
constexpr gpio_num_t PIN_C3_TX     = GPIO_NUM_17;
constexpr uart_port_t C3_UART      = UART_NUM_2;

// SPI bus shared by the microSD card and the MCP3204
constexpr spi_host_device_t SPI_BUS = SPI3_HOST;
constexpr gpio_num_t PIN_SCK    = GPIO_NUM_18;
constexpr gpio_num_t PIN_MISO   = GPIO_NUM_19;
constexpr gpio_num_t PIN_MOSI   = GPIO_NUM_21;
constexpr gpio_num_t PIN_SD_CS  = GPIO_NUM_5;
constexpr gpio_num_t PIN_ADC_CS = GPIO_NUM_33;

constexpr gpio_num_t PIN_FLOW    = GPIO_NUM_34;     // Schmitt trigger on the board
constexpr gpio_num_t PIN_SENS_OK = GPIO_NUM_36;     // 5 V of the external sensors: high = good
constexpr gpio_num_t PIN_LED     = GPIO_NUM_13;     // WS2812B

// Fitted on the board, no function in the firmware yet: held off
constexpr gpio_num_t PIN_OUT1  = GPIO_NUM_22;
constexpr gpio_num_t PIN_OUT2  = GPIO_NUM_23;
constexpr gpio_num_t PIN_RELAY = GPIO_NUM_32;

// MCP3204 channels
enum { ADC_AMBIENT = 0, ADC_PRESSURE_OUT = 1, ADC_PRESSURE_IN = 2, ADC_WATER = 3, ADC_COUNT = 4 };

// Every output to its safe level. First thing at start.
void board_safe_outputs();
