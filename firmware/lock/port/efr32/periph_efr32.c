/*
 * SPI (FM17550) and I2C (keypad controller) for the lock mainboard.
 * Pins and instances: board.h. Simplicity SDK components: emlib_usart,
 * emlib_i2c (plus those of hal_efr32.c).
 */
#include "periph_efr32.h"

#include "board.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "em_i2c.h"
#include "em_usart.h"
#include "sl_udelay.h"

#define PORT(x) ((GPIO_Port_TypeDef)BOARD_##x##_PORT)
#define PIN(x)  ((unsigned int)BOARD_##x##_PIN)

/* ---------------- FM17550 on USART0 (SPI mode 0) ---------------- */

static int spi_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n)
{
    (void)ctx;
    GPIO_PinOutClear(PORT(NFC_CS), PIN(NFC_CS));
    for (size_t i = 0; i < n; i++) {
        rx[i] = USART_SpiTransfer(USART0, tx[i]);
    }
    GPIO_PinOutSet(PORT(NFC_CS), PIN(NFC_CS));
    return 0;
}

static void delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    sl_udelay_wait(us);
}

static const fm_bus_t nfc_bus = { .xfer = spi_xfer, .delay_us = delay_us, .ctx = 0 };

const fm_bus_t *periph_nfc_bus(void)
{
    CMU_ClockEnable(cmuClock_GPIO, true);
    CMU_ClockEnable(cmuClock_USART0, true);
    GPIO_PinModeSet(PORT(NFC_SCK), PIN(NFC_SCK), gpioModePushPull, 0);
    GPIO_PinModeSet(PORT(NFC_MOSI), PIN(NFC_MOSI), gpioModePushPull, 0);
    GPIO_PinModeSet(PORT(NFC_MISO), PIN(NFC_MISO), gpioModeInput, 0);
    GPIO_PinModeSet(PORT(NFC_CS), PIN(NFC_CS), gpioModePushPull, 1);

    USART_InitSync_TypeDef init = USART_INITSYNC_DEFAULT;
    init.baudrate = BOARD_NFC_SPI_HZ;
    init.msbf = true;
    init.clockMode = usartClockMode0;
    USART_InitSync(USART0, &init);

    GPIO->USARTROUTE[0].CLKROUTE = ((uint32_t)BOARD_NFC_SCK_PORT << _GPIO_USART_CLKROUTE_PORT_SHIFT)
                                   | ((uint32_t)BOARD_NFC_SCK_PIN << _GPIO_USART_CLKROUTE_PIN_SHIFT);
    GPIO->USARTROUTE[0].TXROUTE = ((uint32_t)BOARD_NFC_MOSI_PORT << _GPIO_USART_TXROUTE_PORT_SHIFT)
                                  | ((uint32_t)BOARD_NFC_MOSI_PIN << _GPIO_USART_TXROUTE_PIN_SHIFT);
    GPIO->USARTROUTE[0].RXROUTE = ((uint32_t)BOARD_NFC_MISO_PORT << _GPIO_USART_RXROUTE_PORT_SHIFT)
                                  | ((uint32_t)BOARD_NFC_MISO_PIN << _GPIO_USART_RXROUTE_PIN_SHIFT);
    GPIO->USARTROUTE[0].ROUTEEN = GPIO_USART_ROUTEEN_CLKPEN | GPIO_USART_ROUTEEN_TXPEN | GPIO_USART_ROUTEEN_RXPEN;
    return &nfc_bus;
}

/* ---------------- keypad controller on I2C0 ---------------- */

void periph_keypad_init(void)
{
    CMU_ClockEnable(cmuClock_GPIO, true);
    CMU_ClockEnable(cmuClock_I2C0, true);
    /* open drain, board pull-ups 4.7 kOhm */
    GPIO_PinModeSet(PORT(KEY_SCL), PIN(KEY_SCL), gpioModeWiredAndFilter, 1);
    GPIO_PinModeSet(PORT(KEY_SDA), PIN(KEY_SDA), gpioModeWiredAndFilter, 1);
    GPIO->I2CROUTE[0].SCLROUTE = ((uint32_t)BOARD_KEY_SCL_PORT << _GPIO_I2C_SCLROUTE_PORT_SHIFT)
                                 | ((uint32_t)BOARD_KEY_SCL_PIN << _GPIO_I2C_SCLROUTE_PIN_SHIFT);
    GPIO->I2CROUTE[0].SDAROUTE = ((uint32_t)BOARD_KEY_SDA_PORT << _GPIO_I2C_SDAROUTE_PORT_SHIFT)
                                 | ((uint32_t)BOARD_KEY_SDA_PIN << _GPIO_I2C_SDAROUTE_PIN_SHIFT);
    GPIO->I2CROUTE[0].ROUTEEN = GPIO_I2C_ROUTEEN_SCLPEN | GPIO_I2C_ROUTEEN_SDAPEN;
    I2C_Init_TypeDef init = I2C_INIT_DEFAULT;
    init.freq = BOARD_KEY_I2C_HZ;
    I2C_Init(I2C0, &init);
}

int periph_keypad_read(uint16_t *bitmap)
{
    uint8_t reg = BOARD_KEY_REG, data[2] = { 0, 0 };
    I2C_TransferSeq_TypeDef seq;
    seq.addr = (uint16_t)(BOARD_KEY_I2C_ADDR << 1);
    seq.flags = I2C_FLAG_WRITE_READ;
    seq.buf[0].data = &reg;
    seq.buf[0].len = 1;
    seq.buf[1].data = data;
    seq.buf[1].len = BOARD_KEY_BYTES;
    I2C_TransferReturn_TypeDef rc = I2C_TransferInit(I2C0, &seq);
    for (uint32_t spin = 0; rc == i2cTransferInProgress && spin < 100000u; spin++) {
        rc = I2C_Transfer(I2C0);
    }
    if (rc != i2cTransferDone) {
        return -1;
    }
    *bitmap = (uint16_t)(data[0] | (BOARD_KEY_BYTES > 1 ? data[1] << 8 : 0));
    return 0;
}
