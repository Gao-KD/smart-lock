/* nRF54L15 DK lock prototype: board extras beyond hal.h (see hal_ncs.c). */
#ifndef HAL_NCS_H
#define HAL_NCS_H

#include <stdbool.h>
#include <stdint.h>

/* LEDs, motor driver, voice UART, settings store. 0 or a negative errno. */
int hal_ncs_init(void);
/* Main loop: ends LED flashes, paces voice prompts, LED3 = not bound. */
void hal_ncs_poll(bool unbound);
void hal_ncs_led(int idx, bool on);
void hal_ncs_set_eui(uint64_t eui);
void hal_ncs_set_battery(uint16_t mv);
void hal_ncs_voice(uint8_t track);
void hal_ncs_voice_volume(uint8_t vol);
/* Deletes every record of the lock (identity, counter, binding). */
void hal_nvm_erase_all(void);

#endif
