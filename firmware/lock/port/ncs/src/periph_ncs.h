/*
 * nRF54L15 DK lock prototype: the card reader (RC522 module on SPIM00) and
 * the 4x3 membrane keypad (GPIO matrix). Pins: the board overlay.
 */
#ifndef PERIPH_NCS_H
#define PERIPH_NCS_H

#include <stdbool.h>
#include <stdint.h>

/* ---------------- card reader ---------------- */

/* Soft reset, version check. 0, or a negative value: no reader answers
 * (the rest of the lock works, `card` on the console still does). */
int nfc_ncs_init(void);
bool nfc_ncs_present(void);
/* Called from the main loop; polls every NFC_POLL_MS. Returns true with a
 * new card in uid/len (a card that stays on the reader counts once). */
bool nfc_ncs_poll(uint32_t now, uint8_t uid[10], uint8_t *len);
/* One line of reader state for the console (`nfc`). */
void nfc_ncs_status(void);

/* ---------------- keypad ---------------- */

void keymatrix_init(void);
/* Scans the matrix (main loop, every POLL_MS). Returns true when the
 * debounced key set changed; *bitmap is then the new set, bit n = channel
 * n of BOARD_KEYMAP (row * 3 + column). */
bool keymatrix_scan(uint32_t now, uint16_t *bitmap);

#endif
