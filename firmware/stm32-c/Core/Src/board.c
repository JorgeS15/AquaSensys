#include "board.h"
#include "aqs_link.h"

#include "stm32g0xx.h"
#include "stm32g0xx_ll_adc.h"
#include "stm32g0xx_ll_bus.h"
#include "stm32g0xx_ll_cortex.h"
#include "stm32g0xx_ll_dma.h"
#include "stm32g0xx_ll_gpio.h"
#include "stm32g0xx_ll_iwdg.h"
#include "stm32g0xx_ll_pwr.h"
#include "stm32g0xx_ll_rcc.h"
#include "stm32g0xx_ll_system.h"
#include "stm32g0xx_ll_tim.h"
#include "stm32g0xx_ll_usart.h"

#define SYSCLK_HZ 64000000u

static volatile uint32_t ms;
static uint8_t id;
static uint32_t reset_flags;
static volatile uint16_t adc_raw[PM_CHANNELS];

/* ---- Serial buffers: single producer, single consumer ------------------- */
#define RX_SIZE 256u
#define TX_SIZE 256u
static volatile uint8_t  rx_buf[RX_SIZE], tx_buf[TX_SIZE];
static volatile uint16_t rx_head, rx_tail, tx_head, tx_tail;

/* ---- Option bytes -------------------------------------------------------- */
/* Factory chips ignore the BOOT0 pin (nBOOT_SEL = 1), and then the ESP32 could
 * never reach the ROM bootloader to update this firmware. Clear it once, and
 * turn on the brown-out reset at 2.8 V. The write ends in a reset. */
static void option_bytes_check(void)
{
    uint32_t want = (FLASH->OPTR & ~FLASH_OPTR_nBOOT_SEL) | FLASH_OPTR_nBOOT1 | FLASH_OPTR_nBOOT0 |
                    FLASH_OPTR_BOR_EN | FLASH_OPTR_BORR_LEV | FLASH_OPTR_BORF_LEV;
    if (FLASH->OPTR == want) return;
    if (reset_flags & RCC_CSR_OBLRSTF) return;      /* just tried: don't loop */

    while (FLASH->SR & FLASH_SR_BSY1) {}
    FLASH->KEYR = 0x45670123u;
    FLASH->KEYR = 0xCDEF89ABu;
    FLASH->OPTKEYR = 0x08192A3Bu;
    FLASH->OPTKEYR = 0x4C5D6E7Fu;
    if (FLASH->CR & FLASH_CR_OPTLOCK) return;
    FLASH->OPTR = want;
    FLASH->CR |= FLASH_CR_OPTSTRT;
    while (FLASH->SR & FLASH_SR_BSY1) {}
    FLASH->CR |= FLASH_CR_OBL_LAUNCH;
    for (;;) {}
}

/* ---- Pins ---------------------------------------------------------------- */
static void output_pin(GPIO_TypeDef *port, uint32_t pin, uint32_t type)
{
    /* The level is set before the pin becomes an output: no pulse */
    LL_GPIO_SetPinOutputType(port, pin, type);
    LL_GPIO_SetPinSpeed(port, pin, LL_GPIO_SPEED_FREQ_LOW);
    LL_GPIO_SetPinPull(port, pin, LL_GPIO_PULL_NO);
    LL_GPIO_SetPinMode(port, pin, LL_GPIO_MODE_OUTPUT);
}

static void pins_init(void)
{
    LL_IOP_GRP1_EnableClock(LL_IOP_GRP1_PERIPH_GPIOA | LL_IOP_GRP1_PERIPH_GPIOB);
    LL_GPIO_ResetOutputPin(GPIOA, LL_GPIO_PIN_1 | LL_GPIO_PIN_6 | LL_GPIO_PIN_8);
    LL_GPIO_ResetOutputPin(GPIOB, LL_GPIO_PIN_1 | LL_GPIO_PIN_8);
    LL_GPIO_SetOutputPin(GPIOB, LL_GPIO_PIN_5);
    output_pin(GPIOA, LL_GPIO_PIN_1, LL_GPIO_OUTPUT_PUSHPULL);
    output_pin(GPIOA, LL_GPIO_PIN_6, LL_GPIO_OUTPUT_PUSHPULL);
    output_pin(GPIOB, LL_GPIO_PIN_1, LL_GPIO_OUTPUT_PUSHPULL);
    output_pin(GPIOA, LL_GPIO_PIN_8, LL_GPIO_OUTPUT_PUSHPULL);
    output_pin(GPIOB, LL_GPIO_PIN_8, LL_GPIO_OUTPUT_PUSHPULL);
    output_pin(GPIOB, LL_GPIO_PIN_5, LL_GPIO_OUTPUT_OPENDRAIN);

    LL_GPIO_SetPinPull(GPIOA, LL_GPIO_PIN_15, LL_GPIO_PULL_NO);
    LL_GPIO_SetPinMode(GPIOA, LL_GPIO_PIN_15, LL_GPIO_MODE_INPUT);

    LL_GPIO_SetAFPin_8_15(GPIOA, LL_GPIO_PIN_9, LL_GPIO_AF_1);
    LL_GPIO_SetAFPin_8_15(GPIOA, LL_GPIO_PIN_10, LL_GPIO_AF_1);
    LL_GPIO_SetPinPull(GPIOA, LL_GPIO_PIN_10, LL_GPIO_PULL_UP);
    LL_GPIO_SetPinMode(GPIOA, LL_GPIO_PIN_9, LL_GPIO_MODE_ALTERNATE);
    LL_GPIO_SetPinMode(GPIOA, LL_GPIO_PIN_10, LL_GPIO_MODE_ALTERNATE);
    /* PA0, PA2, PA4, PA5, PA7, PB0 and PB2 stay analog, as they are after reset */
}

/* ---- Clock: HSI16 -> PLL -> 64 MHz --------------------------------------- */
static void clock_init(void)
{
    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_PWR);
    LL_RCC_HSI_Enable();
    while (!LL_RCC_HSI_IsReady()) {}
    RCC->CR &= ~RCC_CR_HSIDIV;
    LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_HSI);
    while (LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_HSI) {}
    LL_RCC_PLL_Disable();
    while (LL_RCC_PLL_IsReady()) {}

    LL_FLASH_SetLatency(LL_FLASH_LATENCY_2);
    while (LL_FLASH_GetLatency() != LL_FLASH_LATENCY_2) {}
    LL_FLASH_EnablePrefetch();
    LL_FLASH_EnableInstCache();
    LL_RCC_PLL_ConfigDomain_SYS(LL_RCC_PLLSOURCE_HSI, LL_RCC_PLLM_DIV_1, 8, LL_RCC_PLLR_DIV_2);
    LL_RCC_PLL_EnableDomain_SYS();
    LL_RCC_PLL_Enable();
    while (!LL_RCC_PLL_IsReady()) {}
    LL_RCC_SetAHBPrescaler(LL_RCC_SYSCLK_DIV_1);
    LL_RCC_SetAPB1Prescaler(LL_RCC_APB1_DIV_1);
    LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_PLL);
    while (LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_PLL) {}

    SysTick_Config(SYSCLK_HZ / 1000u);
    NVIC_SetPriority(SysTick_IRQn, 2);
}

static void wait_us(uint32_t us)
{
    for (volatile uint32_t n = us * (SYSCLK_HZ / 4000000u); n; n--) {}
}

/* ---- Which board ---------------------------------------------------------- */
static bool strapped(uint32_t pin) { return !LL_GPIO_IsInputPinSet(GPIOC, pin); }

/* Whether nothing drives a pin: then it follows the weak pull. The current
 * sensors of phases 2 and 3 hold theirs at half the supply through 1 k. */
static bool floats(GPIO_TypeDef *port, uint32_t pin)
{
    LL_GPIO_SetPinPull(port, pin, LL_GPIO_PULL_UP);
    LL_GPIO_SetPinMode(port, pin, LL_GPIO_MODE_INPUT);
    wait_us(1000);
    bool up = LL_GPIO_IsInputPinSet(port, pin);
    LL_GPIO_SetPinPull(port, pin, LL_GPIO_PULL_DOWN);
    wait_us(1000);
    bool down = LL_GPIO_IsInputPinSet(port, pin);
    LL_GPIO_SetPinMode(port, pin, LL_GPIO_MODE_ANALOG);
    LL_GPIO_SetPinPull(port, pin, LL_GPIO_PULL_NO);
    return up && !down;
}

/* Before the ADC and the watchdog start */
static void identify(void)
{
    LL_IOP_GRP1_EnableClock(LL_IOP_GRP1_PERIPH_GPIOC);
    LL_GPIO_SetPinPull(GPIOC, LL_GPIO_PIN_14, LL_GPIO_PULL_UP);
    LL_GPIO_SetPinPull(GPIOC, LL_GPIO_PIN_15, LL_GPIO_PULL_UP);
    LL_GPIO_SetPinMode(GPIOC, LL_GPIO_PIN_14, LL_GPIO_MODE_INPUT);
    LL_GPIO_SetPinMode(GPIOC, LL_GPIO_PIN_15, LL_GPIO_MODE_INPUT);
    unsigned floating = floats(GPIOA, LL_GPIO_PIN_7);
    floating += floats(GPIOB, LL_GPIO_PIN_2);
    id = board_judge(strapped(LL_GPIO_PIN_14), strapped(LL_GPIO_PIN_15), floating);
}

/* ---- Serial -------------------------------------------------------------- */
static void uart_init(void)
{
    LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_USART1);
    LL_APB2_GRP1_ForceReset(LL_APB2_GRP1_PERIPH_USART1);    /* the ROM may have left it configured */
    LL_APB2_GRP1_ReleaseReset(LL_APB2_GRP1_PERIPH_USART1);
    LL_USART_SetTransferDirection(USART1, LL_USART_DIRECTION_TX_RX);
    LL_USART_ConfigCharacter(USART1, LL_USART_DATAWIDTH_8B, LL_USART_PARITY_NONE, LL_USART_STOPBITS_1);
    LL_USART_SetBaudRate(USART1, SYSCLK_HZ, LL_USART_PRESCALER_DIV1, LL_USART_OVERSAMPLING_16, AQS_LINK_BAUD);
    LL_USART_EnableFIFO(USART1);
    LL_USART_Enable(USART1);
    LL_USART_EnableIT_RXNE_RXFNE(USART1);
    NVIC_SetPriority(USART1_IRQn, 1);
    NVIC_EnableIRQ(USART1_IRQn);
}

void USART1_IRQHandler(void)
{
    while (LL_USART_IsActiveFlag_RXNE_RXFNE(USART1)) {
        uint8_t b = LL_USART_ReceiveData8(USART1);
        uint16_t next = (uint16_t)((rx_head + 1u) % RX_SIZE);
        if (next != rx_tail) {
            rx_buf[rx_head] = b;
            rx_head = next;
        }
    }
    /* A lost or damaged byte only costs its frame, the CRC sees to that */
    USART1->ICR = USART_ICR_ORECF | USART_ICR_FECF | USART_ICR_NECF | USART_ICR_PECF;

    if (LL_USART_IsEnabledIT_TXE_TXFNF(USART1)) {
        while (LL_USART_IsActiveFlag_TXE_TXFNF(USART1)) {
            if (tx_tail == tx_head) {
                LL_USART_DisableIT_TXE_TXFNF(USART1);
                break;
            }
            LL_USART_TransmitData8(USART1, tx_buf[tx_tail]);
            tx_tail = (uint16_t)((tx_tail + 1u) % TX_SIZE);
        }
    }
}

void board_uart_send(const uint8_t *data, size_t len)
{
    size_t room = (tx_tail + TX_SIZE - tx_head - 1u) % TX_SIZE;
    if (len > room) return;         /* whole frames only */
    uint16_t head = tx_head;
    while (len--) {
        tx_buf[head] = *data++;
        head = (uint16_t)((head + 1u) % TX_SIZE);
    }
    tx_head = head;
    __disable_irq();                /* CR1 is also changed by the interrupt */
    LL_USART_EnableIT_TXE_TXFNF(USART1);
    __enable_irq();
}

bool board_uart_read(uint8_t *byte)
{
    if (rx_tail == rx_head) return false;
    *byte = rx_buf[rx_tail];
    rx_tail = (uint16_t)((rx_tail + 1u) % RX_SIZE);
    return true;
}

/* ---- ADC: TIM3 starts a sequence every 50 us, DMA moves it ---------------- */
static void adc_init(void)
{
    LL_AHB1_GRP1_EnableClock(LL_AHB1_GRP1_PERIPH_DMA1);
    LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_ADC);
    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_TIM3);

    LL_ADC_SetClock(ADC1, LL_ADC_CLOCK_SYNC_PCLK_DIV2);     /* 32 MHz, the limit is 35 */
    LL_ADC_EnableInternalRegulator(ADC1);
    wait_us(30);
    LL_ADC_SetCommonPathInternalCh(__LL_ADC_COMMON_INSTANCE(ADC1), LL_ADC_PATH_INTERNAL_VREFINT);
    LL_ADC_StartCalibration(ADC1);
    while (LL_ADC_IsCalibrationOnGoing(ADC1)) {}
    wait_us(2);

    LL_ADC_SetResolution(ADC1, LL_ADC_RESOLUTION_12B);
    LL_ADC_SetDataAlignment(ADC1, LL_ADC_DATA_ALIGN_RIGHT);
    LL_ADC_REG_SetSequencerConfigurable(ADC1, LL_ADC_REG_SEQ_FIXED);
    LL_ADC_REG_SetSequencerScanDirection(ADC1, LL_ADC_REG_SEQ_SCAN_DIR_FORWARD);
    LL_ADC_ClearFlag_CCRDY(ADC1);
    LL_ADC_REG_SetSequencerChannels(ADC1, LL_ADC_CHANNEL_0 | LL_ADC_CHANNEL_2 | LL_ADC_CHANNEL_4 |
                                          LL_ADC_CHANNEL_5 | LL_ADC_CHANNEL_7 | LL_ADC_CHANNEL_8 |
                                          LL_ADC_CHANNEL_10 | LL_ADC_CHANNEL_VREFINT);
    while (!LL_ADC_IsActiveFlag_CCRDY(ADC1)) {}
    /* 1.6 us per input; VREFINT needs at least 4 us of sampling. 17 us in all. */
    LL_ADC_SetSamplingTimeCommonChannels(ADC1, LL_ADC_SAMPLINGTIME_COMMON_1, LL_ADC_SAMPLINGTIME_39CYCLES_5);
    LL_ADC_SetSamplingTimeCommonChannels(ADC1, LL_ADC_SAMPLINGTIME_COMMON_2, LL_ADC_SAMPLINGTIME_160CYCLES_5);
    LL_ADC_SetChannelSamplingTime(ADC1, LL_ADC_CHANNEL_VREFINT, LL_ADC_SAMPLINGTIME_COMMON_2);
    LL_ADC_REG_SetTriggerSource(ADC1, LL_ADC_REG_TRIG_EXT_TIM3_TRGO);
    LL_ADC_REG_SetTriggerEdge(ADC1, LL_ADC_REG_TRIG_EXT_RISING);
    LL_ADC_REG_SetContinuousMode(ADC1, LL_ADC_REG_CONV_SINGLE);
    LL_ADC_REG_SetOverrun(ADC1, LL_ADC_REG_OVR_DATA_OVERWRITTEN);
    LL_ADC_REG_SetDMATransfer(ADC1, LL_ADC_REG_DMA_TRANSFER_UNLIMITED);

    LL_DMA_ConfigTransfer(DMA1, LL_DMA_CHANNEL_1,
                          LL_DMA_DIRECTION_PERIPH_TO_MEMORY | LL_DMA_MODE_CIRCULAR |
                          LL_DMA_PERIPH_NOINCREMENT | LL_DMA_MEMORY_INCREMENT |
                          LL_DMA_PDATAALIGN_HALFWORD | LL_DMA_MDATAALIGN_HALFWORD | LL_DMA_PRIORITY_HIGH);
    LL_DMA_SetPeriphRequest(DMA1, LL_DMA_CHANNEL_1, LL_DMAMUX_REQ_ADC1);
    LL_DMA_ConfigAddresses(DMA1, LL_DMA_CHANNEL_1, LL_ADC_DMA_GetRegAddr(ADC1, LL_ADC_DMA_REG_REGULAR_DATA),
                           (uint32_t)adc_raw, LL_DMA_DIRECTION_PERIPH_TO_MEMORY);
    LL_DMA_SetDataLength(DMA1, LL_DMA_CHANNEL_1, PM_CHANNELS);
    LL_DMA_EnableIT_TC(DMA1, LL_DMA_CHANNEL_1);
    LL_DMA_EnableChannel(DMA1, LL_DMA_CHANNEL_1);
    NVIC_SetPriority(DMA1_Channel1_IRQn, 0);
    NVIC_EnableIRQ(DMA1_Channel1_IRQn);

    LL_ADC_ClearFlag_ADRDY(ADC1);
    LL_ADC_Enable(ADC1);
    while (!LL_ADC_IsActiveFlag_ADRDY(ADC1)) {}
    LL_ADC_REG_StartConversion(ADC1);

    LL_TIM_SetPrescaler(TIM3, 0);
    LL_TIM_SetAutoReload(TIM3, SYSCLK_HZ / PM_SAMPLE_HZ - 1u);
    LL_TIM_SetTriggerOutput(TIM3, LL_TIM_TRGO_UPDATE);
    LL_TIM_EnableCounter(TIM3);
}

void DMA1_Channel1_IRQHandler(void)
{
    /* The sequence runs in channel order: 0, 2, 4, 5, 7, 8, 10, VREFINT */
    static const uint8_t order[PM_CHANNELS] = { PM_V1, PM_TEMP, PM_I1, PM_V2, PM_I2, PM_V3, PM_I3, PM_VREF };
    LL_DMA_ClearFlag_TC1(DMA1);
    uint16_t raw[PM_CHANNELS];
    for (unsigned i = 0; i < PM_CHANNELS; i++) raw[order[i]] = adc_raw[i];
    app_sample_isr(raw);
}

/* ---- Watchdog: 100 ms from the LSI ---------------------------------------- */
static void watchdog_init(void)
{
    LL_IWDG_Enable(IWDG);
    LL_IWDG_EnableWriteAccess(IWDG);
    LL_IWDG_SetPrescaler(IWDG, LL_IWDG_PRESCALER_16);
    LL_IWDG_SetReloadCounter(IWDG, 200);
    while (!LL_IWDG_IsReady(IWDG)) {}
    LL_IWDG_ReloadCounter(IWDG);
}

/* ---- Interface ------------------------------------------------------------ */
void board_init(void)
{
    /* Started by the ROM bootloader's Go command the vector table and the
     * interrupt mask are not the reset ones */
    __disable_irq();
    SCB->VTOR = FLASH_BASE;
    pins_init();
    reset_flags = RCC->CSR & 0xFF000000u;
    RCC->CSR |= RCC_CSR_RMVF;
    option_bytes_check();
    clock_init();
    identify();
    /* So a debugger halt does not end in a reset; ignored without one */
    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_DBGMCU);
    DBG->APBFZ1 |= DBG_APB_FZ1_DBG_IWDG_STOP;
    uart_init();
    watchdog_init();
    __enable_irq();
}

void board_start_sampling(void) { adc_init(); }

void SysTick_Handler(void) { ms++; }

/* A crash: outputs off now, the watchdog resets the chip within 100 ms */
void HardFault_Handler(void)
{
    board_set_gates(0);
    board_set_bypass(false);
    for (;;) {}
}

uint8_t board_id(void) { return id; }
uint32_t board_ms(void) { return ms; }
uint32_t board_reset_flags(void) { return reset_flags; }
bool board_was_watchdog(void) { return (reset_flags & (RCC_CSR_IWDGRSTF | RCC_CSR_WWDGRSTF)) != 0; }
uint16_t board_vrefint_cal(void) { return *VREFINT_CAL_ADDR; }

void board_set_gates(uint8_t g)
{
    GPIOA->BSRR = ((g & 1u) ? GPIO_BSRR_BS1 : GPIO_BSRR_BR1) | ((g & 2u) ? GPIO_BSRR_BS6 : GPIO_BSRR_BR6);
    GPIOB->BSRR = (g & 4u) ? GPIO_BSRR_BS1 : GPIO_BSRR_BR1;
}

void board_set_bypass(bool on) { GPIOA->BSRR = on ? GPIO_BSRR_BS8 : GPIO_BSRR_BR8; }
bool board_enable_line(void)   { return (GPIOA->IDR & GPIO_IDR_ID15) != 0; }
void board_set_led(bool on)    { GPIOB->BSRR = on ? GPIO_BSRR_BR5 : GPIO_BSRR_BS5; }
void board_set_alive(bool h)   { GPIOB->BSRR = h ? GPIO_BSRR_BS8 : GPIO_BSRR_BR8; }
void board_watchdog_refresh(void) { LL_IWDG_ReloadCounter(IWDG); }
