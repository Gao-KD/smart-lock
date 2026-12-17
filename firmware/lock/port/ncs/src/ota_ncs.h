/* Firmware update slot for lock_ota.c on MCUboot (nRF54L15 RRAM). */
#ifndef OTA_NCS_H
#define OTA_NCS_H

#include <stdbool.h>

#include "lock_ota.h"

/* NULL when the build has no MCUboot update slot (plain `west build`
 * without sysbuild MCUboot). */
const lock_ota_ops_t *ota_ncs_ops(void);
/* Running image not confirmed yet (trial boot). */
bool ota_ncs_trial(void);
void ota_ncs_confirm_now(void);

#endif
