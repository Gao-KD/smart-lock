#include "lock_voice.h"

#include "slp/app.h"

static uint8_t by_type(uint8_t cred_type, int add)
{
    switch (cred_type) {
    case SLP_CRED_CARD_UID:
        return add ? LOCK_VOICE_CARD_ADD : LOCK_VOICE_CARD_DEL;
    case SLP_CRED_PASSWORD:
        return add ? LOCK_VOICE_PWD_ADD : LOCK_VOICE_PWD_DEL;
    case SLP_CRED_FINGERPRINT:
        return add ? LOCK_VOICE_FP_ADD : LOCK_VOICE_FP_DEL;
    case SLP_CRED_FACE:
        return add ? LOCK_VOICE_FACE_ADD : LOCK_VOICE_FACE_DEL;
    default:
        return add ? LOCK_VOICE_CRED_ADD : LOCK_VOICE_CRED_DEL;
    }
}

uint8_t lock_voice_track(hal_prompt_t p, uint8_t cred_type)
{
    switch (p) {
    case HAL_PROMPT_KEY:
        return LOCK_VOICE_KEY;
    case HAL_PROMPT_CRED_ADDED:
        return by_type(cred_type, 1);
    case HAL_PROMPT_CRED_DELETED:
        return by_type(cred_type, 0);
    case HAL_PROMPT_CRED_FULL:
        return LOCK_VOICE_CRED_FULL;
    case HAL_PROMPT_USER_DELETED:
        return LOCK_VOICE_USER_DEL;
    case HAL_PROMPT_CREDS_CLEARED:
        return LOCK_VOICE_CRED_CLEAR;
    }
    return 0;
}
