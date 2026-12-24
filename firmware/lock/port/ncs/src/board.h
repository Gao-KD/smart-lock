/*
 * Lock prototype on the nRF54L15 DK: what the port needs beyond the pins
 * (those are in boards/nrf54l15dk_nrf54l15_cpuapp.overlay). Same roles as
 * port/nrf52/board_dk.h, so the bench steps are the same on both DKs:
 *
 *   Button 0   present the demo card (UID set with `cardbtn`, default 01020304)
 *   Button 1   door sensor: toggles open / closed
 *   Button 2   keypad touch: wakes the keypad, opens the phone-key window
 *   Button 3   indoor double-lock knob: toggles
 *
 *   LED0       clutch engaged (= the door would open now)
 *   LED1       gateway link authenticated (READY)
 *   LED2       short flash: access granted (HAL_IND_OK)
 *   LED3       on: not bound to a gateway; long flash: denied / alarm
 *
 * (The nRF54L15 DK labels buttons and LEDs from 0; the nRF52 DKs from 1.)
 */
#ifndef BOARD_H
#define BOARD_H

#define BOARD_NAME "nRF54L15 DK (PCA10156)"

/* Clutch timing, same as port/efr32/board.h (the DRV8833 module has no
 * current sense, so no stall detection: the drive runs for the full time). */
#define BOARD_MOT_DRIVE_MS 150
#define BOARD_MOT_BRAKE_MS 5

/* Voice prompts: /MP3/0001.mp3 ... on the DFPlayer's TF card. */
#define VOICE_OPEN        1 /* 已开门 */
#define VOICE_DENIED      2 /* 验证失败 */
#define VOICE_LOW_BATT    3 /* 电量低，请更换电池 */
#define VOICE_ALARM       4 /* 警报 */
#define VOICE_UNBOUND     5 /* 门锁未绑定 */
#define VOICE_CLOSED      6 /* 门已关 */
/* Tracks 7.. are the hal_prompt clips: firmware/lock/app/lock_voice.h. */
#define VOICE_DEFAULT_VOL 20 /* 0..30 */

/* Same channel wiring as the EFR32 board (port/efr32/board.h). */
#define BOARD_KEYMAP {'1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '0', '#', 'B', 0, 0, 0}

/* Key handles in the software key table (crypto_host.c). */
#define KEY_LINK        0u
#define KEY_APP         1u
#define KEY_GRP_LINK(i) (2u + (i))
#define KEY_GRP_APP(i)  (4u + (i))

/* hal_nvm keys (settings names "lock/<key>"). */
#define NVM_IDENTITY 0x0010u /* lock_ident_t: EUI, keys, binding */
#define NVM_TXCTR    0x0011u /* frame counter bound */
#define NVM_BINDING  0x0012u /* binding changed over the air (CFG_BLE_GW) */

#endif
