/*
 * Lock prototype on a Nordic DK: the BLE edition lock firmware (same
 * lock_main_ble / ble_node / lock_app code as the EFR32 board and the
 * simulator) on the DK's own buttons and LEDs, with the serial console
 * standing in for the card reader and the keypad.
 * Steps: docs/ble/dk-lock-prototype.md. Pick the board with `make BOARD=pca10056`
 * (nRF52840 DK, default) or `make BOARD=pca10040` (nRF52 DK).
 *
 *   Button 1   present the demo card (UID set with `cardbtn`, default 01020304)
 *   Button 2   door sensor: toggles open / closed
 *   Button 3   keypad touch: wakes the keypad, opens the phone-key window
 *   Button 4   indoor double-lock knob: toggles
 *
 *   LED1       clutch engaged (= the door would open now)
 *   LED2       gateway link authenticated (READY)
 *   LED3       short flash: access granted (HAL_IND_OK)
 *   LED4       on: not bound to a gateway; long flash: denied / alarm
 *
 * Console: UART P0.06 TX / P0.08 RX (J-Link virtual COM port), 115200 8N1.
 */
#ifndef BOARD_DK_H
#define BOARD_DK_H

#if defined(BOARD_PCA10056)
#define BOARD_NAME   "nRF52840 DK (PCA10056)"
#define PIN_BTN1     11
#define PIN_BTN2     12
#define PIN_BTN3     24
#define PIN_BTN4     25
#define PIN_LED1     13
#define PIN_LED2     14
#define PIN_LED3     15
#define PIN_LED4     16
#elif defined(BOARD_PCA10040)
#define BOARD_NAME   "nRF52 DK (PCA10040)"
#define PIN_BTN1     13
#define PIN_BTN2     14
#define PIN_BTN3     15
#define PIN_BTN4     16
#define PIN_LED1     17
#define PIN_LED2     18
#define PIN_LED3     19
#define PIN_LED4     20
#else
#error "define BOARD_PCA10056 (nRF52840 DK) or BOARD_PCA10040 (nRF52 DK): make BOARD=..."
#endif

#define PIN_UART_TX  6
#define PIN_UART_RX  8

/* Same channel wiring as the EFR32 board (port/efr32/board.h). */
#define BOARD_KEYMAP { '1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '0', '#', 'B', 0, 0, 0 }

/* Key handles in the software key table (crypto_host.c). */
#define KEY_LINK          0u
#define KEY_APP           1u
#define KEY_GRP_LINK(i)   (2u + (i))
#define KEY_GRP_APP(i)    (4u + (i))

/* hal_nvm keys (FDS record keys are key + 1). */
#define NVM_IDENTITY  0x0010u /* lock_ident_t: EUI, keys, binding */
#define NVM_TXCTR     0x0011u /* frame counter bound */
#define NVM_BINDING   0x0012u /* binding changed over the air (CFG_BLE_GW) */

#endif
