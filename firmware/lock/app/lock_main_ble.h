/*
 * Main loop logic of the BLE edition lock mainboard (docs/hardware/ble/
 * lock-board.md): what happens on each wake-up, independent of the chip.
 * The EFR32 port (port/efr32/app_ble.c) turns interrupts and Bluetooth
 * stack events into calls here and sleeps until lock_main_tick() says; the
 * host tests run the same code with simulated hardware.
 *
 *   card UID          -> lock_app_access (campus card)
 *   keypad bitmap     -> keypad entry -> lock_app_keypad / lock_app_doorbell,
 *                        any first touch opens the phone-key window
 *   door / knob / tamper / mechanical key -> lock_app_*
 *   every wake-up     -> lock_app_tick, ble_node_tick (uplinks, heartbeat,
 *                        advertising), battery check every 6 h
 */
#ifndef LOCK_MAIN_BLE_H
#define LOCK_MAIN_BLE_H

#include <stdbool.h>
#include <stdint.h>

#include "ble_node.h"
#include "keypad.h"
#include "lock_app.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOCK_MAIN_BATT_PERIOD_MS (6u * 3600u * 1000u)
/* While a relock / door-open / lockout timer runs, wake this often. */
#define LOCK_MAIN_APP_TICK_MS 250u
/* Setup key held this long: local reset (install mode) or alarm 8 (bound),
 * docs/ble/lock-protocol.md 17.4. */
#define LOCK_MAIN_SETUP_LONG_MS 10000u

typedef enum {
    LOCK_IN_DOOR,        /* active = door open */
    LOCK_IN_DOUBLE_LOCK, /* active = knob turned to double-lock */
    LOCK_IN_TAMPER,      /* active = panel removed */
    LOCK_IN_MECH_KEY,    /* active = mechanical key turned */
    LOCK_IN_SETUP_KEY    /* active = indoor setup key pressed */
} lock_input_t;

typedef struct {
    /* Keypad feedback beyond the key beep (that one is hal_prompt(HAL_PROMPT_KEY)):
     * backlight on KP_WAKE, off on idle (kp_actions is a set of kp_action_t
     * bits). Optional. */
    void (*keypad_feedback)(void *ctx, unsigned kp_actions);
    void (*log)(void *ctx, const char *msg);
} lock_main_hooks_t;

typedef struct {
    lock_app_t               app;
    ble_node_t               node;
    keypad_t                 kp;
    const lock_main_hooks_t *hooks;
    void                    *hctx;
    uint32_t                 batt_due_ms;
    bool                     setup_down, setup_long;
    uint32_t                 setup_at;
    /* statistics */
    uint32_t                 cards, keypad_entries, bells;
} lock_main_t;

void lock_main_init(lock_main_t *m, const ble_node_ops_t *ops, void *ops_ctx, const lock_main_hooks_t *hooks,
                    void *hooks_ctx, uint64_t eui, slp_key_handle_t k_link, slp_key_handle_t k_app, uint32_t seed,
                    uint32_t stored_txctr, const char keymap[KP_CHANNELS], uint32_t now);

void lock_main_card(lock_main_t *m, const uint8_t *uid, uint8_t len, uint32_t now);
void lock_main_keys(lock_main_t *m, uint16_t bitmap, uint32_t now);
void lock_main_input(lock_main_t *m, lock_input_t in, bool active, uint32_t now);

/* Runs everything that is due and returns when to wake up next (absolute ms). */
uint32_t lock_main_tick(lock_main_t *m, uint32_t now);

#ifdef __cplusplus
}
#endif

#endif
