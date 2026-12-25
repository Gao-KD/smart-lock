/*
 * Lock-side BLE link manager: which gateway may connect, how fast to
 * advertise while disconnected, the authentication deadline, and when to
 * leave a backup gateway for the primary. Pure state machine: no radio, no
 * crypto, no clock of its own. Every entry point returns a set of
 * BLE_ACT_* actions that the caller (ble_node.c) carries out on the BLE
 * stack. Design: docs/ble/protocol.md, section 4.
 *
 *   UNBOUND --bind--> ADV --connect(whitelisted, role allowed)--> CONNECTED
 *   UNBOUND (install mode) --connect(anyone)--> CONNECTED, peer EUI unknown
 *     until the AUTH_RSP names it (ble_link_install_peer); 2 s to prove K_link
 *   CONNECTED --AUTH_RSP ok--> READY        CONNECTED --2 s--> disconnect
 *   READY/CONNECTED --supervision timeout / release--> ADV
 *
 * While advertising, only the primary may connect during the first
 * SLB_PRIMARY_WINDOW_MS (a short hiccup reconnects to the same gateway, and
 * locks do not wander to the backup while the primary is fine). After that
 * the advertisement says "any" and the backup gateway takes over. A lock
 * that has sat on its backup for SLB_BACKUP_RETURN_MS disconnects while
 * idle and gives the primary a SLB_RETURN_WINDOW_MS head start.
 */
#ifndef LOCK_BLE_LINK_H
#define LOCK_BLE_LINK_H

#include <stdbool.h>
#include <stdint.h>

#include "slp/ble.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t eui;      /* gateway EUI: CCM nonce of its frames */
    uint8_t  addr[6];  /* BLE identity address (whitelist / filter accept list) */
    uint8_t  role;     /* SLB_ROLE_PRIMARY / SLB_ROLE_BACKUP */
} ble_gw_t;

typedef enum {
    BLE_LS_UNBOUND = 0, /* no gateway bound: install mode (advertising, no filter) */
    BLE_LS_ADV,         /* disconnected, advertising */
    BLE_LS_CONNECTED,   /* link up, waiting for the gateway's AUTH_RSP */
    BLE_LS_READY        /* authenticated: frames flow */
} ble_link_state_t;

/* Actions for the caller. */
#define BLE_ACT_ADV         0x01u /* (re)start advertising: adv_ms, allow, adv_flags(); adv_ms 0 = stop */
#define BLE_ACT_DISCONNECT  0x02u
#define BLE_ACT_CONN_PARAMS 0x04u /* request conn_interval_ms / conn_latency / supervision_ms */
#define BLE_ACT_SEND_AUTH   0x08u /* send AUTH_REQ with challenge[] */
#define BLE_ACT_READY       0x10u /* link authenticated: start uplinks */
#define BLE_ACT_RECONNECTED 0x20u /* ...and it ends a connection loss: send a RECONNECT heartbeat */

typedef struct {
    ble_gw_t         gw[SLB_MAX_GW];
    uint8_t          ngw;
    ble_link_state_t state;
    int8_t           cur;             /* gw[] index of the connected gateway, -1 */
    uint8_t          allow;           /* roles allowed to connect now (SLB_ROLE_* mask) */
    uint16_t         adv_ms;          /* advertising interval in use, 0 = off */
    uint32_t         adv_since_ms;    /* start of the current disconnected period */
    uint32_t         window_until_ms; /* primary-only until */
    bool             returning;       /* left a backup on purpose: short primary window */
    uint32_t         conn_at_ms;
    uint32_t         ready_at_ms;
    bool             ever_ready;
    bool             lost;            /* was ready, not ready again yet */
    bool             low_batt;
    bool             phone_only;      /* commissioned without gateways */
    bool             install;         /* connected in install mode: gw[0] is provisional */
    uint32_t         install_until;   /* fast install advertising until */
    uint8_t          challenge[SLB_CHALLENGE_LEN];
    /* requested connection parameters */
    uint16_t         conn_interval_ms;
    uint16_t         conn_latency;
    uint16_t         supervision_ms;
    /* statistics */
    uint32_t         connects, disconnects, auth_fail, rejected, backup_takeovers, returns;
} ble_link_t;

void ble_link_init(ble_link_t *l);

/* Replaces the bound gateways (factory binding or CFG_BLE_GW). Drops a
 * connection to a gateway that is no longer bound. */
unsigned ble_link_bind(ble_link_t *l, const ble_gw_t *gws, uint8_t n, uint32_t now);

/* Install mode: the AUTH_RSP of the provisional gateway named its EUI. */
void ble_link_install_peer(ble_link_t *l, uint64_t gw_eui);

/* Keypad touch / boot: unbound locks advertise fast again for
 * SLB_INSTALL_WINDOW_MS. */
unsigned ble_link_install_wake(ble_link_t *l, uint32_t now);

/* A central connected. challenge is fresh randomness for AUTH_REQ. */
unsigned ble_link_on_connect(ble_link_t *l, const uint8_t addr[6], uint32_t now,
                             const uint8_t challenge[SLB_CHALLENGE_LEN]);

/* AUTH_RSP verified (MIC, replay, challenge echo) by the caller. */
unsigned ble_link_on_auth_ok(ble_link_t *l, uint32_t now);

/* The link dropped (supervision timeout, either side disconnected). */
unsigned ble_link_on_disconnect(ble_link_t *l, uint32_t now);

/* The gateway sent RELEASE: leave and give the primary a head start. */
unsigned ble_link_on_release(ble_link_t *l, uint32_t now);

/* Periodic: auth deadline, advertising tiers, primary window, return from a
 * backup (only when idle = nothing in flight). */
unsigned ble_link_tick(ble_link_t *l, uint32_t now, bool idle);

/* Critical battery: slower advertising and a larger peripheral latency. */
unsigned ble_link_set_low_battery(ble_link_t *l, bool low, uint32_t now);

/* SLB_ADV_F_ANY / SLB_ADV_F_RETURN / SLB_ADV_F_LOW_BATT for the payload. */
uint8_t ble_link_adv_flags(const ble_link_t *l);

/* The connected gateway, or NULL. */
const ble_gw_t *ble_link_peer(const ble_link_t *l);

/* Next time ble_link_tick has something to do. */
uint32_t ble_link_next_deadline(const ble_link_t *l, uint32_t now);

#ifdef __cplusplus
}
#endif

#endif /* LOCK_BLE_LINK_H */
