/*
 * AquaSensys Control Boards C3 (from v4.8.7) and C1 (from v4.9.5), STM32G031K8T6:
 * pins and peripherals. The C1 has the same pins without phases 2 and 3.
 *
 *  PA0  ADC0  V_SENSE1     PA1  TRIAC1 (high = fire)
 *  PA4  ADC4  I_SENSE1     PA6  TRIAC2
 *  PA5  ADC5  V_SENSE2     PB1  TRIAC3
 *  PA7  ADC7  I_SENSE2     PA8  BYPASS (high = relays closed)
 *  PB0  ADC8  V_SENSE3     PA15 EN_SENSE (ENABLE from the Monitor Board)
 *  PB2  ADC10 I_SENSE3     PB5  LED_COM (open drain, low = lit)
 *  PA9  USART1 TX          PB8  STM_ALIVE
 *  PA2  ADC2  TEMP_BOARD (NTC by the relays)
 *  PA10 USART1 RX          PA13/PA14 SWD, PA14 is also BOOT0
 *  PC14 jumper JP1, to ground = C1     PC15 jumper JP1, to ground = C3
 *
 * The return of the triac opto-couplers and of the relay coils goes through a
 * transistor driven by ENABLE itself: with ENABLE low nothing can switch on,
 * whatever these pins do.
 */
#ifndef BOARD_H
#define BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "power_meas.h"

/* Provided by app.c; the first is called from the ADC DMA interrupt, at 20 kHz */
void app_sample_isr(const uint16_t raw[PM_CHANNELS]);
void app_init(void);
void app_poll(void);

void     board_init(void);
void     board_start_sampling(void);    /* from here on app_sample_isr() is called */
uint32_t board_reset_flags(void);       /* RCC_CSR reset bits of this start */
bool     board_was_watchdog(void);
/* AQS_BOARD_C1, AQS_BOARD_C3, or AQS_BOARD_UNKNOWN. Read once by board_init(). */
uint8_t  board_id(void);
uint8_t  board_judge(bool c1_strap, bool c3_strap, unsigned floating);
uint32_t board_ms(void);
uint16_t board_vrefint_cal(void);

void board_set_gates(uint8_t gates);    /* bit 0..2 = L1..L3 */
void board_set_bypass(bool on);
bool board_enable_line(void);
void board_set_led(bool on);
void board_set_alive(bool level);

void board_uart_send(const uint8_t *data, size_t len);
bool board_uart_read(uint8_t *byte);

void board_watchdog_refresh(void);

#endif
