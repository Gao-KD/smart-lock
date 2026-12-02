/*
 * Keypad entry: turns the touch controller's key bitmap into what the lock
 * does with it. Portable; the port reads the bitmap over I2C when KEY_INT
 * fires (board.h PA0) and hands it to keypad_on_bitmap().
 *
 *   digits     collected up to CRED_KEYPAD_MAX (decoy digits allowed)
 *   '*'        clears what was typed
 *   '#'        submits: KP_SUBMIT with the digits (ASCII)
 *   bell key   visitor call: KP_BELL
 *   10 s idle  clears (KP_TIMEOUT)
 * The first touch after idle is KP_WAKE as well, so the lock can light the
 * backlight and open the phone-key window (ble_node_phone_wake).
 *
 * Bit map (KP_BIT_*): bit n of the bitmap is the controller's channel n;
 * the board's channel-to-key wiring is the map passed to keypad_init.
 */
#ifndef KEYPAD_H
#define KEYPAD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KP_MAX_DIGITS  16u  /* = CRED_KEYPAD_MAX */
#define KP_IDLE_MS     10000u
#define KP_CHANNELS    16u

/* Key codes in the channel map. */
#define KP_KEY_NONE 0
#define KP_KEY_STAR '*'
#define KP_KEY_HASH '#'
#define KP_KEY_BELL 'B'

typedef enum {
    KP_NONE   = 0,
    KP_WAKE   = 1 << 0, /* first touch after idle */
    KP_DIGIT  = 1 << 1, /* a digit was added (short beep) */
    KP_CLEAR  = 1 << 2,
    KP_SUBMIT = 1 << 3, /* digits[]/len hold the entry, cleared on the next call */
    KP_BELL   = 1 << 4,
    KP_TIMEOUT = 1 << 5,
    KP_FULL   = 1 << 6  /* digit ignored: entry at KP_MAX_DIGITS */
} kp_action_t;

typedef struct {
    char     map[KP_CHANNELS]; /* channel -> '0'..'9', '*', '#', 'B', or 0 */
    uint16_t prev;             /* bitmap last seen: only new presses count */
    uint8_t  digits[KP_MAX_DIGITS];
    uint8_t  len;
    uint8_t  submitted_len;
    uint8_t  submitted[KP_MAX_DIGITS];
    bool     active;
    uint32_t last_ms;
} keypad_t;

void keypad_init(keypad_t *k, const char map[KP_CHANNELS]);
/* New bitmap from the controller. Returns a set of kp_action_t bits. */
unsigned keypad_on_bitmap(keypad_t *k, uint16_t bitmap, uint32_t now);
/* Idle timeout. */
unsigned keypad_tick(keypad_t *k, uint32_t now);
/* When keypad_tick next has work (0 = nothing pending). */
uint32_t keypad_deadline(const keypad_t *k);

#ifdef __cplusplus
}
#endif

#endif
