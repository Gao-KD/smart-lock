/*
 * Lock node for the BLE edition: ties the link manager (ble_link.c), the
 * SLP link-layer security (K_link frames, anti-replay, frame counter), the
 * reliable uplink queue (lock_mac.c: lock_upq_*) and the application
 * (lock_app.c) together. Portable: the BLE stack (Silicon Labs Bluetooth
 * on EFR32BG, or the simulator) is reached only through ble_node_ops_t.
 *
 * Opening the door never goes through this module: cards, passwords,
 * offline passwords and phone tokens are checked by lock_app on their own.
 * This module only carries platform commands in and records out.
 *
 * Protocol: docs/ble/protocol.md.
 */
#ifndef LOCK_BLE_NODE_H
#define LOCK_BLE_NODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ble_link.h"
#include "lock_app.h"
#include "lock_mac.h"
#include "slp/crypto_port.h"
#include "slp/security.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Who a new central is (ble_node_on_connect). REJECT: the port drops that
 * connection (only that one: the gateway link, if any, stays). */
typedef enum { BLE_CONN_REJECT = 0, BLE_CONN_GATEWAY, BLE_CONN_PHONE } ble_conn_kind_t;

typedef enum { BLE_PH_NONE = 0, BLE_PH_CHALLENGED, BLE_PH_DONE } ble_phone_state_t;

typedef struct {
    /* One SLP frame to the connected gateway (GATT notification on TX). */
    void (*send)(void *ctx, const uint8_t *frame, size_t len);
    /* Start (interval_ms > 0) or stop advertising. allow_mask: roles whose
     * addresses go on the filter accept list now (SLB_ROLE_*). */
    void (*adv)(void *ctx, uint16_t interval_ms, uint8_t allow_mask, const uint8_t *data, size_t len);
    void (*disconnect)(void *ctx);
    void (*conn_params)(void *ctx, uint16_t interval_ms, uint16_t latency, uint16_t supervision_ms);
    /* Durably store a transmit-counter bound before the frame using it goes
     * out (slp_txctr_take). Optional. */
    void (*persist_txctr)(void *ctx, uint32_t value);
    /* Store the gateway binding (NVM). Optional. */
    void (*persist_binding)(void *ctx, const ble_gw_t *gws, uint8_t n);
    /* Group keys of the gateway bound at index idx. With k_link/k_app: new
     * keys from the platform (CFG_BLE_GRP), store them durably by gateway
     * EUI. With NULL: the binding changed, install what is stored for that
     * EUI. Returns 0 and the key handles to use, or -1 (nothing stored).
     * Optional: without it group keys come only from the port at boot. */
    int (*group_keys)(void *ctx, uint8_t idx, uint64_t gw_eui, const uint8_t *k_link, const uint8_t *k_app,
                      slp_key_handle_t *h_link, slp_key_handle_t *h_app);
    /* Diagnostics. Optional. */
    void (*log)(void *ctx, const char *msg);
    /* Phone key (second central, PHONE_TX notify / drop that link only).
     * Optional: without them phones are never let in. */
    void (*phone_send)(void *ctx, const uint8_t *data, size_t len);
    void (*phone_disconnect)(void *ctx);
} ble_node_ops_t;

typedef struct {
    const ble_node_ops_t *ops;
    void                 *ctx;
    uint64_t              eui;
    slp_key_handle_t      k_link, k_app;
    slp_key_handle_t      k_grp_link[SLB_MAX_GW], k_grp_app[SLB_MAX_GW]; /* per gateway, by gw[] index */
    lock_app_t           *app;
    ble_link_t            link;
    lock_upq_t            upq;
    slp_txctr_t           txc;
    uint32_t              upseq;    /* end-to-end uplink counter */
    uint8_t               seq;      /* SLP frame SEQ of uplinks */
    slp_replay_t          rx[SLB_MAX_GW], grp_rx[SLB_MAX_GW];
    uint32_t              hb_due_ms;
    uint32_t              rnd;
    uint8_t               adv_flags; /* flags in the advertisement now on air */
    bool                  alarm_pending;
    /* phone key */
    ble_phone_state_t     phone;
    uint8_t               phone_nonce[SLB_PH_NONCE_LEN];
    uint32_t              phone_deadline; /* drop the phone at */
    uint32_t              phone_until;    /* phone-connectable until (keypad touch + 30 s) */
    bool                  adv_phone;      /* advertisement on air includes SLB_ADV_F_PHONE */
    /* statistics */
    uint32_t              rx_frames, mic_fail, replays, cmds, acks_sent, uplinks;
    uint32_t              phone_opens, phone_denied, phone_timeouts;
} ble_node_t;

void ble_node_init(ble_node_t *n, const ble_node_ops_t *ops, void *ctx, uint64_t eui, lock_app_t *app,
                   slp_key_handle_t k_link, slp_key_handle_t k_app, uint32_t seed, uint32_t stored_txctr);

/* Group keys of the gateway at binding index idx (K_grp link + app). */
void ble_node_set_group_keys(ble_node_t *n, uint8_t idx, slp_key_handle_t k_grp_link,
                             slp_key_handle_t k_grp_app);

/* Binding from the factory / installer, or restored from NVM at boot.
 * count 0: not bound yet, install mode (docs/manufacturing.md). */
void ble_node_bind(ble_node_t *n, const ble_gw_t *gws, uint8_t count, uint32_t now);

/* BLE stack events. A central connected: a bound gateway goes to the link
 * manager, anyone else is a phone if the phone window is open. */
ble_conn_kind_t ble_node_on_connect(ble_node_t *n, const uint8_t addr[6], uint32_t now);
void ble_node_on_disconnect(ble_node_t *n, uint32_t now);
void ble_node_on_rx(ble_node_t *n, const uint8_t *frame, size_t len, uint32_t now);

/* Phone key: someone touched the keypad / call button, so a phone may want
 * in: advertise phone-connectable for SLB_PHONE_WINDOW_MS, also while the
 * gateway link is up. */
void ble_node_phone_wake(ble_node_t *n, uint32_t now);
void ble_node_on_phone_rx(ble_node_t *n, const uint8_t *data, size_t len, uint32_t now);
void ble_node_on_phone_disconnect(ble_node_t *n, uint32_t now);

/* Call after a local event at the door (card, keypad, alarm ...) and on
 * every wake-up: link timers, uplink queue, heartbeat, advertisement. */
void ble_node_tick(ble_node_t *n, uint32_t now);

/* When ble_node_tick next has work. */
uint32_t ble_node_next_wakeup(const ble_node_t *n, uint32_t now);

static inline bool ble_node_ready(const ble_node_t *n) { return n->link.state == BLE_LS_READY; }

#ifdef __cplusplus
}
#endif

#endif /* LOCK_BLE_NODE_H */
