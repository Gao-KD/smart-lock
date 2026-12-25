/*
 * hal_nvm keys used by the portable lock code (lock_app, ble_node,
 * lock_ota). The ports keep their own records (identity, frame counter,
 * binding, group keys) at 0x0010..0x001F, see each port's board header.
 */
#ifndef LOCK_NVM_H
#define LOCK_NVM_H

#define LOCK_NVM_SYS 0x0020u /* lock_sys_nv_t: AUTH_NO, RESET_PENDING, LOG_SEQ bound */
#define LOCK_NVM_CFG 0x0021u /* lock_cfg_t */
#define LOCK_NVM_OTA 0x0022u /* lock_ota_nv_t */
#define LOCK_NVM_TIME 0x0023u /* lock_time_nv_t: bounds that stop old commands after a power loss */

#endif
