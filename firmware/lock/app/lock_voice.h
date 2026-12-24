/*
 * Numbered voice clips for hal_prompt (and the board's own VOICE_1..6):
 * shared by every port whose voice chip plays clips by index (the DK's
 * DFPlayer Mini plays /MP3/<n>.mp3; production voice ICs work the same way).
 * firmware/tools/make_voice.sh writes the files; the texts are listed there.
 */
#ifndef LOCK_VOICE_H
#define LOCK_VOICE_H

#include <stdint.h>

#include "hal.h"

#define LOCK_VOICE_KEY         7u  /* short "di" (beep) */
#define LOCK_VOICE_CARD_ADD    8u  /* 卡片添加成功 */
#define LOCK_VOICE_CARD_DEL    9u  /* 卡片已删除 */
#define LOCK_VOICE_PWD_ADD     10u /* 密码添加成功 */
#define LOCK_VOICE_PWD_DEL     11u /* 密码已删除 */
#define LOCK_VOICE_FP_ADD      12u /* 指纹添加成功 */
#define LOCK_VOICE_FP_DEL      13u /* 指纹已删除 */
#define LOCK_VOICE_FACE_ADD    14u /* 人脸添加成功 */
#define LOCK_VOICE_FACE_DEL    15u /* 人脸已删除 */
#define LOCK_VOICE_CRED_FULL   16u /* 添加失败，存储已满 */
#define LOCK_VOICE_USER_DEL    17u /* 用户已删除 */
#define LOCK_VOICE_CRED_CLEAR  18u /* 全部凭证已清空 */
#define LOCK_VOICE_CRED_ADD    19u /* 添加成功 (other credential types) */
#define LOCK_VOICE_CRED_DEL    20u /* 删除成功 (other credential types) */

/* The clip for a prompt; 0 = none. */
uint8_t lock_voice_track(hal_prompt_t p, uint8_t cred_type);

#endif
