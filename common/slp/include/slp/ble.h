/*
 * SLB - the BLE edition of the lock <-> gateway link (docs/ble/protocol.md).
 *
 * The end-to-end layer (slp/app.h, slp/secure.h: K_app, TLV, UPSEQ) and the
 * SLP frame format with its link-layer AES-CCM* (K_link, MIC 4, frame
 * counter) are reused unchanged. What BLE replaces is the radio access:
 * instead of slots and preamble sniffing, every lock keeps one BLE
 * connection to its gateway, and SLP frames travel as GATT writes
 * (gateway -> lock) and notifications (lock -> gateway).
 *
 * On a BLE connection the peer is known, so SLP frames carry no addresses:
 *   unicast   dst_mode = NONE, src_mode = NONE, PAN = SLB_PAN, key K_link
 *   group     dst_mode = SHORT, dst = 0xFFFF or a group, key K_grp (gateway)
 * The CCM nonce still binds the sender EUI, so a frame made for one gateway
 * or lock never verifies on another.
 *
 * This header holds the constants shared by the lock firmware and the
 * gateway (Go mirror: common/slpgo/ble) and the advertising payload.
 */
#ifndef SLP_BLE_H
#define SLP_BLE_H

#include "slp/crypto_port.h"
#include "slp/slp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PAN id written in BLE-carried SLP frames (part of the CCM AAD). */
#define SLB_PAN 0xB1E5u

/* 128-bit GATT service and characteristics (little-endian on air):
 *   service  5a1b0001-8f2c-4b6e-9d3a-6c0e5b7a1f00
 *   RX       5a1b0002-...  gateway -> lock, Write Without Response
 *   TX       5a1b0003-...  lock -> gateway, Notify
 * One GATT value = one SLP frame (<= 127 bytes; ATT MTU >= 131, DLE 251). */
#define SLB_UUID_BASE "5a1b0000-8f2c-4b6e-9d3a-6c0e5b7a1f00"
#define SLB_UUID_SERVICE 0x0001u
#define SLB_UUID_RX      0x0002u
#define SLB_UUID_TX      0x0003u
#define SLB_UUID_PHONE_RX 0x0004u /* phone -> lock, Write Without Response */
#define SLB_UUID_PHONE_TX 0x0005u /* lock -> phone, Notify */

/* Roles a gateway has for a lock (binding, CFG_BLE_GW). */
#define SLB_ROLE_PRIMARY 0x01u
#define SLB_ROLE_BACKUP  0x02u
#define SLB_MAX_GW       2u

/* MAC commands (payload byte 0 of SLP_FT_MAC_CMD frames, always secured
 * with K_link). The 433 MHz ids 0x01..0x04 are not used on BLE. */
enum {
    SLB_MAC_AUTH_REQ = 0x10, /* lock -> gw: challenge(8) | reason u8 | batt_level u8 | flags u8 */
    SLB_MAC_AUTH_RSP = 0x11, /* gw -> lock: challenge(8) | unix u32 | role u8 */
    SLB_MAC_RELEASE  = 0x12, /* gw -> lock: (empty) disconnect and try the primary first */
    SLB_MAC_LINK_Q   = 0x13  /* lock -> gw: rssi i8 | disconnects u16 | auth_fail u16 (optional stats) */
};

#define SLB_CHALLENGE_LEN    8u
#define SLB_AUTH_REQ_LEN     12u /* id + challenge + reason + batt + flags */
#define SLB_AUTH_RSP_LEN     14u /* id + challenge + unix + role */
/* AUTH_REQ reason. */
#define SLB_AUTH_BOOT      0u
#define SLB_AUTH_RECONNECT 1u
/* Payload of the gateway's secured ACK frame: unix u32. */
#define SLB_ACK_PAYLOAD_LEN 4u

/* ---- advertising ----
 * Legacy connectable advertising (ADV_IND), 31 bytes max:
 *   02 01 06                                  AD flags (LE General, no BR/EDR)
 *   15 FF <company u16> <ver> <flags> <eui 8> <ctr u32> <mac 4>
 *                                             manufacturer data (21 bytes of AD)
 * company: SLB_COMPANY_ID (0xFFFF = test id until a Bluetooth SIG company id
 * is registered). ctr is the lock's link frame counter (never repeats), mac
 * is the first 4 bytes of slp_app_mac(K_link, eui, "ADV" | ver | flags | eui
 * | ctr): gateways and phones can trust the flags (alarm pending, backup
 * allowed) without connecting. */
#define SLB_COMPANY_ID 0xFFFFu
#define SLB_ADV_VERSION 1u
#define SLB_ADV_LEN 25u

#define SLB_ADV_F_ANY      0x01u /* backup gateways may connect now */
#define SLB_ADV_F_ALARM    0x02u /* an alarm is waiting to be reported */
#define SLB_ADV_F_LOW_BATT 0x04u
#define SLB_ADV_F_RETURN   0x08u /* lock left a backup to return to its primary */
#define SLB_ADV_F_UNBOUND  0x10u /* factory state: install mode, see below */
#define SLB_ADV_F_SMALL    0x40u /* phone supports the 20-byte transport */
#define SLB_ADV_F_SETUP    0x80u /* indoor button pressed, field proof available */
#define SLB_ADV_F_PHONE    0x20u /* someone touched the keypad: a phone key may connect now */

typedef struct {
    uint8_t  version;
    uint8_t  flags;
    uint64_t eui;
    uint32_t ctr;
    uint8_t  mac[4];
} slb_adv_t;

/* Builds the 25-byte advertising payload. */
int slb_adv_build(slp_key_handle_t k_link, uint64_t eui, uint8_t flags, uint32_t ctr,
                  uint8_t out[SLB_ADV_LEN]);
/* Parses an advertising payload (any AD order). Does not verify the MAC. */
int slb_adv_parse(const uint8_t *data, size_t len, slb_adv_t *out);
/* Verifies the MAC of a parsed advertisement with the lock's K_link. */
int slb_adv_verify(slp_key_handle_t k_link, const slb_adv_t *a);

/* ---- phone key (docs/ble/protocol.md, section 8.1) ----
 * A phone connects as a second central next to the gateway, on its own
 * characteristics, after someone touched the keypad (the lock advertises
 * with SLB_ADV_F_PHONE for SLB_PHONE_WINDOW_MS). The platform gives the phone
 * a token's public part pub = USER_ID u32 | VALID_TO u32 | FLAGS u8 and a
 * phone key derived from the lock's K_app:
 *   K_ph = app_mac(K_app, eui, "BK1" | pub) | app_mac(K_app, eui, "BK2" | pub)
 * The phone never sends K_ph or the token MAC over the air:
 *   lock  -> phone  CHALLENGE  0x01 | ver u8 | eui u64 | nonce_l[8]                (18)
 *   phone -> lock   OPEN       0x02 | pub[9] | nonce_p[8] | proof[8]                (26)
 *                   proof = app_mac(K_ph, eui, "BKO" | pub | nonce_l | nonce_p)
 *   lock  -> phone  RESULT     0x03 | result u8 | mac[4]                            (6)
 *                   mac = app_mac(K_ph, eui, "BKR" | result | nonce_l | nonce_p)[0..3]
 * nonce_l is fresh per connection, so a sniffed OPEN is useless later. One
 * OPEN per connection; the lock drops the phone after the RESULT. */
#define SLB_PH_CHALLENGE 0x01u
#define SLB_PH_OPEN      0x02u
#define SLB_PH_RESULT    0x03u
#define SLB_PH_VERSION   1u
#define SLB_PH_NONCE_LEN 8u
#define SLB_PH_PUB_LEN   9u
#define SLB_PH_CHALLENGE_LEN 18u
#define SLB_PH_OPEN_LEN      26u
#define SLB_PH_RESULT_LEN    6u
/* allow_mask bit for ops->adv: no filter accept list (phones may connect). */
#define SLB_ALLOW_PHONE      0x80u

/* Derives K_ph (16 bytes) from the lock's K_app. */
int slb_phone_key(slp_key_handle_t k_app, uint64_t eui, const uint8_t pub[SLB_PH_PUB_LEN], uint8_t out[16]);
/* proof / RESULT mac over the session. */
int slb_phone_proof(slp_key_handle_t k_ph, uint64_t eui, const uint8_t pub[SLB_PH_PUB_LEN],
                    const uint8_t nonce_l[SLB_PH_NONCE_LEN], const uint8_t nonce_p[SLB_PH_NONCE_LEN],
                    uint8_t out[8]);
/* MAINT_AUTH proof (label "BKM", docs/ble/lock-protocol.md 11.3). */
int slb_phone_maint_proof(slp_key_handle_t k_ph, uint64_t eui, const uint8_t pub[SLB_PH_PUB_LEN],
                          const uint8_t nonce_l[SLB_PH_NONCE_LEN], const uint8_t nonce_p[SLB_PH_NONCE_LEN],
                          uint8_t out[8]);
int slb_phone_result_mac(slp_key_handle_t k_ph, uint64_t eui, uint8_t result,
                         const uint8_t nonce_l[SLB_PH_NONCE_LEN], const uint8_t nonce_p[SLB_PH_NONCE_LEN],
                         uint8_t out[8]);

/* ---- timing (docs/ble/protocol.md, section 4) ---- */
#define SLB_CONN_INTERVAL_MS   100u  /* connection interval */
#define SLB_CONN_LATENCY       9u    /* lock listens at least every 1 s */
#define SLB_CONN_LATENCY_LOW   29u   /* critical battery: every 3 s */
#define SLB_SUPERVISION_MS     6000u
#define SLB_SUPERVISION_LOW_MS 8000u
#define SLB_AUTH_TIMEOUT_MS    2000u /* connected but not authenticated */

#define SLB_ADV_FAST_MS        100u
#define SLB_ADV_FAST_FOR_MS    30000u
#define SLB_ADV_MID_MS         1000u
#define SLB_ADV_MID_UNTIL_MS   300000u
#define SLB_ADV_SLOW_MS        2000u
#define SLB_ADV_LOW_BATT_MS    5000u

#define SLB_PRIMARY_WINDOW_MS  60000u   /* after a loss only the primary may connect */
#define SLB_BACKUP_RETURN_MS   1800000u /* on a backup this long: try the primary */
#define SLB_RETURN_WINDOW_MS   10000u   /* how long such a return attempt lasts */

#define SLB_PHONE_WINDOW_MS    30000u   /* phone-connectable after a keypad touch */
#define SLB_PHONE_ADV_MS       200u     /* advertising interval in that window */
#define SLB_PHONE_TIMEOUT_MS   10000u   /* phone connected without a valid OPEN */
#define SLB_PHONE_LINGER_MS    1000u    /* after the RESULT, before the lock drops the phone */
#define SLB_MAINT_WINDOW_MS    180000u  /* setup key: phone-connectable for the installer app */
#define SLB_MAINT_IDLE_MS      60000u   /* maintenance session: no message this long ends it */
#define SLB_MAINT_MAX_MS       1800000u /* maintenance session: at most this long */
#define SLB_MAINT_FAIL_LIMIT   5u       /* failed logins in a row ... */
#define SLB_MAINT_BLOCK_MS     180000u  /* ... refuse maintenance logins this long */

/* ---- install mode (docs/manufacturing.md) ----
 * A lock with no gateway bound advertises with SLB_ADV_F_UNBOUND and no
 * filter accept list. Gateways report what they hear (up/link "unbound",
 * with RSSI) so the platform can pick the lock's primary and backup. A
 * gateway the platform has put the lock on (its down/gw list carries the
 * lock's K_link) connects; its AUTH_RSP carries the gateway EUI as the SLP
 * source address (SRC = LONG), so the lock can check the MIC without knowing
 * the gateway beforehand. Only a gateway holding this lock's K_link passes.
 * The platform then sends the binding (CFG_BLE_GW) and the gateways' group
 * keys (CFG_BLE_GRP) end to end under K_app. */
#define SLB_ADV_INSTALL_MS     1000u    /* unbound: advertising interval while the window is open */
#define SLB_ADV_INSTALL_IDLE_MS 5000u   /* unbound, window closed */
#define SLB_INSTALL_WINDOW_MS  1800000u /* after boot or a keypad touch */

#ifdef __cplusplus
}
#endif

#endif /* SLP_BLE_H */
