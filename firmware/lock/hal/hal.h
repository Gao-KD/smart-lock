/*
 * Hardware abstraction for the lock firmware.
 *
 * Implementations:
 *   port/host   - simulated hardware for unit tests and the host demo
 *   port/efr32  - EFR32FG28 (Simplicity SDK: RAIL, PSA Crypto, NVM3, EMU)
 */
#ifndef LOCK_HAL_H
#define LOCK_HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Free-running millisecond clock (wraps at 2^32). */
uint32_t hal_millis(void);

/* Wall clock, Unix seconds, kept in sync by gateway beacons / TIME_SYNC. */
uint32_t hal_unix_time(void);
void hal_set_unix_time(uint32_t unix_s);

/* Clutch motor in the panel (standard 24x240 mortise is mechanical):
 * engage = outer handle drives the latch. Returns 0, or <0 on stall/fault. */
int hal_clutch_drive(bool engage);

typedef enum {
    HAL_IND_OK,        /* green + short beep */
    HAL_IND_DENIED,    /* red + long beep */
    HAL_IND_LOW_BATT,
    HAL_IND_ALARM
} hal_indication_t;
void hal_indicate(hal_indication_t ind);

/* Audible prompts decided by the portable code (lock_main_ble.c, lock_app.c);
 * the port only maps each to a sound: a buzzer pattern, a voice clip, or
 * nothing. Must not block for long (key beeps come while the user types).
 * cred_type: SLP_CRED_* for CRED_ADDED / CRED_DELETED, otherwise 0. */
typedef enum {
    HAL_PROMPT_KEY,           /* keypad key accepted: short "di" */
    HAL_PROMPT_CRED_ADDED,    /* platform (or phone relay) added a credential */
    HAL_PROMPT_CRED_DELETED,  /* ... deleted one */
    HAL_PROMPT_CRED_FULL,     /* add refused: credential store full */
    HAL_PROMPT_USER_DELETED,  /* all credentials of one member deleted */
    HAL_PROMPT_CREDS_CLEARED  /* every credential deleted */
} hal_prompt_t;
void hal_prompt(hal_prompt_t p, uint8_t cred_type);

/* Battery voltage in millivolts (divider enabled only while sampling). */
uint16_t hal_battery_mv(void);

/* 8-byte MAC (AES-CCM CBC-MAC) of msg under this lock's K_app, with the
 * nonce bound to the lock EUI. Used for offline passwords and BLE tokens; the
 * key never leaves Secure Vault on EFR32. Returns 0 on success. */
int hal_app_mac(const uint8_t *msg, size_t len, uint8_t out[8]);

/* Key-value persistent storage (NVM3 on EFR32). write: 0 or <0; read: the
 * number of bytes read, or <0 if there is no such record. */
int hal_nvm_write(uint16_t key, const void *data, size_t len);
int hal_nvm_read(uint16_t key, void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* LOCK_HAL_H */
