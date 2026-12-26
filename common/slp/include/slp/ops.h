/*
 * Protocol v1.1 additions (docs/ble/lock-protocol.md): device queries,
 * factory reset, OTA, the phone maintenance channel, time zone.
 * Go mirror: common/slpgo/slp/ops.go, common/slpgo/ble/maint.go.
 * Also includes the optional phone-only installation command.
 */
#ifndef SLP_OPS_H
#define SLP_OPS_H

/* Commands (downlink) and events (uplink), see slp/app.h for the rest. */
#define SLP_CMD_CRED_QUERY    0x15u /* USER_ID -> COUNT; CRED_TYPE + CRED_ID -> OK / DENIED */
#define SLP_CMD_PHONE_ONLY    0x33u /* provision via maintenance relay, no gateway */
#define SLP_BIND_PHONE_ONLY   2u
#define SLP_CMD_CONFIG_GET    0x32u /* -> every CFG_* value */
#define SLP_CMD_OTA_BEGIN     0x41u /* OTA_ID, FW_VER, OTA_SIZE, OTA_HASH -> OTA_OFFSET, OTA_STATE */
#define SLP_CMD_OTA_APPLY     0x42u /* OTA_ID [, UNIX_TIME] */
#define SLP_CMD_OTA_ABORT     0x43u /* OTA_ID (0 = any) */
#define SLP_CMD_OTA_QUERY     0x44u /* -> OTA_ID, OTA_OFFSET, OTA_STATE, FW_VER */
#define SLP_CMD_DEV_INFO      0x51u /* -> FW_VER, HW_VER, MODEL, BIND_STATE, UPTIME_S, RESET_CAUSE, OTA_SIZE, CFG_BLE_GW... */
#define SLP_CMD_FACTORY_RESET 0x60u /* AUTH_NO, RESET_SCOPE */
#define SLP_EVT_OTA           0x96u /* OTA_ID, OTA_STATE, FW_VER [, OTA_REASON] */

/* TLV types. */
#define SLP_TLV_FW_VER       0x1Bu /* 4 bytes: major, minor, patch, build */
#define SLP_TLV_HW_VER       0x1Cu /* u8 */
#define SLP_TLV_MODEL        0x1Du /* ASCII <= 16 */
#define SLP_TLV_UPTIME_S     0x1Eu /* u32 */
#define SLP_TLV_RESET_CAUSE  0x1Fu /* u8 */
#define SLP_TLV_AUTH_NO      0x20u /* u32, strictly increasing per lock */
#define SLP_TLV_RESET_SCOPE  0x21u /* u8, SLP_RESET_* bits */
#define SLP_TLV_BIND_STATE   0x22u /* u8, 0 install mode, 1 gateway, 2 phone-only */
#define SLP_TLV_OTA_ID       0x28u /* u32 */
#define SLP_TLV_OTA_SIZE     0x29u /* u32 */
#define SLP_TLV_OTA_HASH     0x2Au /* 32 bytes SHA-256 */
#define SLP_TLV_OTA_OFFSET   0x2Bu /* u32 */
#define SLP_TLV_OTA_STATE    0x2Cu /* u8, SLP_OTA_* */
#define SLP_TLV_OTA_REASON   0x2Du /* u8 */
#define SLP_TLV_CFG_TZ_OFFSET 0x47u /* i16 minutes east of UTC */

#define SLP_RESULT_LOW_BATTERY 13u
#define SLP_RESULT_VERIFY_FAIL 14u
#define SLP_RESULT_BUSY        15u

#define SLP_ALARM_RESET_ATTEMPT 8u

#define SLP_RESET_CREDS   0x01u
#define SLP_RESET_CONFIG  0x02u
#define SLP_RESET_LOGS    0x04u
#define SLP_RESET_BINDING 0x08u
#define SLP_RESET_ALL     0xFFu

#define SLP_OTA_IDLE        0u
#define SLP_OTA_RECEIVING   1u
#define SLP_OTA_RECEIVED    2u
#define SLP_OTA_VERIFIED    3u
#define SLP_OTA_APPLYING    4u
#define SLP_OTA_CONFIRMED   5u
#define SLP_OTA_ROLLED_BACK 6u
#define SLP_OTA_FAILED      7u

/* Link MAC commands (K_link) for OTA data through a gateway. */
#define SLB_MAC_OTA_DATA 0x20u /* gw -> lock: ota_id u16 | offset u32 | data[1..104] */
#define SLB_MAC_OTA_ACK  0x21u /* lock -> gw: ota_id u16 | next_offset u32 | status u8 */
#define SLB_OTA_ACK_EVERY 1024u
#define SLB_OTA_WINDOW    2048u
#define SLB_OTA_ACK_OK    0u
#define SLB_OTA_ACK_GAP   1u
#define SLB_OTA_ACK_STALE 2u
#define SLB_OTA_ACK_DONE  3u
#define SLB_OTA_ACK_FLASH 4u

/* Phone channel opcodes added to slp/ble.h's CHALLENGE / OPEN / RESULT. */
#define SLB_PH_MAINT_AUTH 0x04u /* pub 9 | nonce_p 8 | proof 8, proof label "BKM" */
#define SLB_PH_RELAY_DOWN 0x05u
#define SLB_PH_RELAY_UP   0x06u
#define SLB_PH_OTA_DATA   0x07u
#define SLB_PH_OTA_ACK    0x08u
/* Optional, backward-compatible phone transport. */
#define SLB_PH_PART       0x09u /* tx id, offset, total, 1..16 bytes */
#define SLB_PH_NEXT       0x0Au /* tx id, next offset (ACK or pull) */
#define SLB_PH_FIELD      0x0Bu /* server challenge[16] */
#define SLB_PH_FIELD_RSP  0x0Cu /* mode, AppMAC(K_app, EUI, "BFP"|mode|challenge)[8] */
#define SLB_PH_TIME       0x0Du /* unix u32, AppMAC(K_app, EUI, "BTM"|unix|nonce_l)[8]; before login */
#define SLB_PH_TIME_LEN   13u
#define SLB_PH_TIME_RSP   0x0Eu /* result */
#define SLB_FIELD_MS      60000u
#define SLB_TOKEN_F_MAINT 0x10u /* maintenance token: login, relay, OTA; does not unlock */

#endif /* SLP_OPS_H */
