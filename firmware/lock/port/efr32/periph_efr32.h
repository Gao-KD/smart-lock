/* Front-panel peripherals of the lock mainboard on EFR32FG28: SPI to the
 * FM17550 reader (USART0) and I2C to the touch keypad controller (I2C0). */
#ifndef LOCK_PERIPH_EFR32_H
#define LOCK_PERIPH_EFR32_H

#include <stdint.h>

#include "fm17550.h"

/* Configures USART0 as SPI master on PC0..PC3 (board.h) and returns the
 * bus for fm17550_init. The reader rail must be on (hal_efr32_power). */
const fm_bus_t *periph_nfc_bus(void);

/* Configures I2C0 on PA12/PA13. */
void periph_keypad_init(void);
/* Reads the key bitmap. Returns 0, or -1 on an I2C error. */
int periph_keypad_read(uint16_t *bitmap);

#endif
