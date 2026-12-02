#include "keypad.h"

#include <string.h>

void keypad_init(keypad_t *k, const char map[KP_CHANNELS])
{
    memset(k, 0, sizeof(*k));
    memcpy(k->map, map, KP_CHANNELS);
}

static void clear(keypad_t *k)
{
    memset(k->digits, 0, sizeof(k->digits));
    k->len = 0;
}

unsigned keypad_on_bitmap(keypad_t *k, uint16_t bitmap, uint32_t now)
{
    unsigned act = KP_NONE;
    uint16_t pressed = (uint16_t)(bitmap & ~k->prev);
    k->prev = bitmap;
    if (!pressed) return act;
    if (!k->active) {
        act |= KP_WAKE;
        k->active = true;
    }
    k->last_ms = now;
    for (unsigned ch = 0; ch < KP_CHANNELS; ch++) {
        if (!(pressed & (1u << ch))) continue;
        char key = k->map[ch];
        if (key >= '0' && key <= '9') {
            if (k->len < KP_MAX_DIGITS) {
                k->digits[k->len++] = (uint8_t)key;
                act |= KP_DIGIT;
            } else {
                act |= KP_FULL;
            }
        } else if (key == KP_KEY_STAR) {
            clear(k);
            act |= KP_CLEAR;
        } else if (key == KP_KEY_HASH) {
            if (k->len) {
                memcpy(k->submitted, k->digits, k->len);
                k->submitted_len = k->len;
                act |= KP_SUBMIT;
            }
            clear(k);
        } else if (key == KP_KEY_BELL) {
            clear(k);
            act |= KP_BELL;
        }
    }
    return act;
}

unsigned keypad_tick(keypad_t *k, uint32_t now)
{
    if (k->active && now - k->last_ms >= KP_IDLE_MS) {
        k->active = false;
        bool had = k->len > 0;
        clear(k);
        return had ? KP_TIMEOUT : KP_NONE;
    }
    return KP_NONE;
}

uint32_t keypad_deadline(const keypad_t *k)
{
    return k->active ? k->last_ms + KP_IDLE_MS : 0;
}
