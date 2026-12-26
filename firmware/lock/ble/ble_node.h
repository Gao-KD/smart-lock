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
#include "lock_ota.h"
#include "slp/crypto_port.h"
#include "slp/security.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Who a new central is (ble_node_on_connect). REJECT: the port drops that
 * connection (only that one: the gateway link, if any, stays). */
typedef enum { BLE_CONN_REJECT = 0, BLE_CONN_GATEWAY, BLE_CONN_PHONE } ble_conn_kind_t;

typedef enum { BLE_PH_NONE = 0, BLE_PH_CHALLENGED, BLE_PH_DONE, BLE_PH_MAINT } ble_phone_state_t;

/* What the port tells the node about the device (protocol v1.1: DEV_INFO,
 * FACTORY_RESET, OTA). Optional: without it the node answers those with
 * defaults and has no OTA. */
typedef struct {
    uint8_t     fw_ver[4];   /* major, minor, patch, build */
    uint8_t     hw_ver;
    const char *model;       /* ASCII, at most 10 characters fit in DEV_INFO */
    uint8_t     reset_cause; /* RESET_CAUSE of this boot (slp/ops.h, 20.2) */
    /* Software reset (factory reset done). NULL: the node carries on. */
    void (*reboot)(void *ctx);
    /* Factory reset of what only the port stores (credentials in flash, ...).
     * The binding goes through ble_node_ops_t.persist_binding(NULL, 0). */
    void (*factory_erase)(void *ctx, uint8_t scope);
    const lock_ota_ops_t *ota; /* NULL: no firmware update */
} ble_node_sys_t;

/* Waiting before a restart (factory reset, OTA apply). */
typedef enum { BLE_PEND_NONE = 0, BLE_PEND_RESET, BLE_PEND_OTA } ble_pend_t;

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
    /* Return 0 once the binding is durable. Required for phone-only mode. */
    int (*persist_binding)(void *ctx, const ble_gw_t *gws, uint8_t n);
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
    bool                  phone_timed;    /* this connection has had its TIME */
    uint32_t              phone_until;    /* phone-connectable until (keypad touch + 30 s) */
    bool                  adv_phone;      /* advertisement on air includes SLB_ADV_F_PHONE */
    /* v1.1: device, maintenance channel, factory reset, OTA */
    const ble_node_sys_t *sys;
    void                 *sys_ctx;
    lock_app_ext_t        ext;
    lock_ota_t            ota;
    bool                  ota_fast;       /* peripheral latency 0 while image data flows */
    bool                  cmd_from_phone; /* command being executed came by RELAY_DOWN */
    bool                  field_ready;    /* one board proof per indoor button press */
    uint32_t              field_until;
    /* Stop-and-wait transport, one bounded buffer reused in either direction. */
    struct {
        uint8_t data[1 + SLP_MAX_FRAME_LEN];
        uint8_t id, used, total;
        bool sending;
        uint32_t until;
    } part;
    uint32_t              maint_idle_at, maint_end_at;
    uint8_t               maint_fails;
    uint32_t              maint_block_until;
    uint8_t               pend;           /* ble_pend_t */
    uint8_t               pend_scope;
    uint32_t              pend_at;        /* go at the latest */
    uint32_t              pend_min;       /* not before (phone: RELAY_UP on its way) */
    /* statistics */
    uint32_t              rx_frames, mic_fail, replays, cmds, acks_sent, uplinks;
    uint32_t              phone_opens, phone_denied, phone_timeouts;
    uint32_t              maint_logins, maint_denied, relays;
} ble_node_t;

void ble_node_init(ble_node_t *n, const ble_node_ops_t *ops, void *ctx, uint64_t eui, lock_app_t *app,
                   slp_key_handle_t k_link, slp_key_handle_t k_app, uint32_t seed, uint32_t stored_txctr);

/* Group keys of the gateway at binding index idx (K_grp link + app). */
void ble_node_set_group_keys(ble_node_t *n, uint8_t idx, slp_key_handle_t k_grp_link,
                             slp_key_handle_t k_grp_app);

/* Device information, factory reset and OTA (protocol v1.1). Call after
 * ble_node_init and before the binding is restored: finishes a factory
 * reset that a power cut interrupted, restores configuration and LOG_SEQ,
 * and works out how the last firmware update ended. */
void ble_node_set_sys(ble_node_t *n, const ble_node_sys_t *sys, void *ctx, uint32_t now);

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
/* Setup key: phone-connectable for SLB_MAINT_WINDOW_MS (installer app). */
void ble_node_maint_window(ble_node_t *n, uint32_t now);
/* Install mode: the central that connected wrote the PHONE_TX CCCD first,
 * so it is a phone, not a gateway (docs/ble/lock-protocol.md 11.2). The
 * port moves the connection to its phone slot, then calls this. */
void ble_node_install_to_phone(ble_node_t *n, uint32_t now);
static inline bool ble_node_install_pending(const ble_node_t *n)
{
    return n->link.install && n->link.state == BLE_LS_CONNECTED && n->link.gw[0].eui == 0;
}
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
