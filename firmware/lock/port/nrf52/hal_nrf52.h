/* DK lock prototype: board extras beyond hal.h (see hal_nrf52.c). */
#ifndef HAL_NRF52_H
#define HAL_NRF52_H

#include <stdbool.h>
#include <stdint.h>

/* LEDs, RTC2, FDS. Call after the SoftDevice is enabled. */
void hal_nrf52_init(void);
/* Main loop: ends LED flashes, LED4 = not bound. */
void hal_nrf52_poll(bool unbound);
void hal_nrf52_set_eui(uint64_t eui);
void hal_nrf52_set_battery(uint16_t mv);
/* Queue a DFPlayer prompt (/MP3/<track>.mp3; VOICE_* in board_dk.h) and set
 * its volume (0..30). No-ops without UARTE1 (nRF52 DK). */
void hal_nrf52_voice(uint8_t track);
void hal_nrf52_voice_volume(uint8_t vol);
/* Deletes every record of the lock (identity, counter, binding). */
void hal_nvm_erase_all(void);

#endif
