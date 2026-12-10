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
 *
 * Optional modules (docs/ble/dk-lock-prototype.md, "Motor, voice, door sensor"):
 *   DRV8833 channel A   clutch motor, driven like the EFR32 board's DRV8837
 *                       (150 ms, brake 5 ms, driver asleep between moves)
 *   DFPlayer Mini       voice prompts over UARTE1 TX at 9600 baud (nRF52840 only:
 *                       the nRF52832 has a single UART, used by the console)
 *   MC-38 reed switch   real door sensor to GND (internal pull-up, low = closed);
 *                       used once it has read "closed", so Button 2 works without it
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
#define PIN_VOICE_TX   (32 + 4)  /* P1.04, Arduino D3 -> DFPlayer RX through 1 kOhm */
#define PIN_DOOR       (32 + 5)  /* P1.05, Arduino D4 -> reed switch -> GND */
#define PIN_MOT_IN1    (32 + 6)  /* P1.06, Arduino D5 -> DRV8833 AIN1 */
#define PIN_MOT_IN2    (32 + 7)  /* P1.07, Arduino D6 -> DRV8833 AIN2 */
#define PIN_MOT_SLEEP  (32 + 8)  /* P1.08, Arduino D7 -> DRV8833 SLP/STBY (high = awake) */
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
#define PIN_DOOR       3   /* P0.03, Arduino A0 */
#define PIN_MOT_IN1    22  /* P0.22, Arduino D10 */
#define PIN_MOT_IN2    23  /* P0.23, Arduino D11 */
#define PIN_MOT_SLEEP  24  /* P0.24, Arduino D12 */
#else
#error "define BOARD_PCA10056 (nRF52840 DK) or BOARD_PCA10040 (nRF52 DK): make BOARD=..."
#endif

#define PIN_UART_TX  6
#define PIN_UART_RX  8

/* Clutch timing, same as port/efr32/board.h (no current sense on the DRV8833
 * module, so no stall detection: the drive simply runs for the full time). */
#define BOARD_MOT_DRIVE_MS  150
#define BOARD_MOT_BRAKE_MS  5

/* Voice prompts: /MP3/0001.mp3 ... on the DFPlayer's TF card
 * (firmware/tools/make_voice.sh writes them). */
#define VOICE_OPEN        1  /* 已开门 */
#define VOICE_DENIED      2  /* 验证失败 */
#define VOICE_LOW_BATT    3  /* 电量低，请更换电池 */
#define VOICE_ALARM       4  /* 警报 */
#define VOICE_UNBOUND     5  /* 门锁未绑定 */
#define VOICE_CLOSED      6  /* 门已关 */
#define VOICE_DEFAULT_VOL 20 /* 0..30 */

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
