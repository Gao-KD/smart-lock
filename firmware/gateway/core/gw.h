/*
 * BLE gateway engine in portable C (docs/ble/protocol.md): the same
 * behaviour as gateway/internal/blegw (Go), sized for a microcontroller
 * (nRF52832: 64 KB RAM). One BLE connection per lock, authentication,
 * a priority queue of platform commands per lock with one in flight,
 * ACK timeout and retries, broadcasts, uplinks, up/link, up/status, and
 * the lock list with wrapped keys from down/gw.
 *
 * The port supplies the radio (connect by BLE address, write, events) and
 * the uplink (publish JSON); see port/nrf52 (SoftDevice + W5500) and
 * port/host (blesim + TCP MQTT on a PC).
 *
 * Time: the engine does not connect to any lock before the wall clock is
 * known (SNTP on the board): AUTH_RSP and every ACK set the lock's clock.
 */
#ifndef GW_H
#define GW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "slp/crypto_port.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef GW_MAX_LOCKS
#define GW_MAX_LOCKS 24u /* list entries: primaries + locks this gateway backs up */
#endif
#ifndef GW_MAX_CONNS
#define GW_MAX_CONNS 15u /* simultaneous BLE links (nRF52832 + S132: see README) */
#endif
#ifndef GW_CMD_POOL
#define GW_CMD_POOL 32u  /* queued platform commands, all locks together */
#endif
#define GW_PAYLOAD_MAX 112u /* K_app-sealed app message in one SLP frame */
#define GW_JOBS 4u          /* broadcasts in progress */
#define GW_ID_MAX 32u

/* Key handles (crypto_port): K_link of lock slot i = GW_KEY_LINK(i). */
#define GW_KEY_LINK(i) ((slp_key_handle_t)(i))
#define GW_KEY_GRP     ((slp_key_handle_t)GW_MAX_LOCKS)
#define GW_KEY_WRAP    ((slp_key_handle_t)(GW_MAX_LOCKS + 1u))
#define GW_KEYS        (GW_MAX_LOCKS + 2u)

typedef enum { GW_UP_ACK = 0, GW_UP_RESULT, GW_UP_EVENT, GW_UP_STATUS, GW_UP_LINK, GW_UP_OTA } gw_up_t;
extern const char *const gw_up_topic[]; /* "up/ack" ... */

/* OTA relay (docs/ble/lock-protocol.md 18.5, 25.3): image blocks from
 * down/ota, at most GW_OTA_SESSIONS locks at once, one block each. */
#ifndef GW_OTA_SESSIONS
#define GW_OTA_SESSIONS 2u
#endif
#define GW_OTA_BLOCK 2048u          /* largest down/ota block (fits MQTT_RX_MAX as base64) */
#define GW_OTA_CHUNK 96u            /* OTA_DATA bytes per frame */
#define GW_OTA_ACK_TIMEOUT_MS 2000u
#define GW_OTA_RETRIES 5u

typedef struct {
    /* Radio. addr = 6 bytes LSB first + address type. */
    int (*connect)(void *ctx, uint8_t idx, uint64_t eui, const uint8_t addr[7]);
    int (*disconnect)(void *ctx, uint8_t idx, uint64_t eui);
    int (*write)(void *ctx, uint8_t idx, uint64_t eui, const uint8_t *frame, size_t n);
    /* Uplink JSON (status: retained, latest only; others: through the outbox). */
    void (*publish)(void *ctx, gw_up_t kind, const char *json, size_t n);
    /* Installs a 16-byte key under a crypto_port handle. */
    void (*key_set)(void *ctx, slp_key_handle_t h, const uint8_t key[16]);
    /* Wall clock in Unix ms, or 0 while unknown. */
    int64_t (*unix_ms)(void *ctx);
    void (*log)(void *ctx, const char *msg);
    void *ctx;
    void *pub_ctx; /* ctx of publish (NULL = ctx): lets gw_app own the uplink */
} gw_ops_t;

typedef enum { GW_IDLE = 0, GW_CONNECTING, GW_LINKED, GW_READY } gw_lock_state_t;

typedef struct {
    bool     used;
    uint64_t eui;
    uint8_t  role;       /* SLB_ROLE_PRIMARY / SLB_ROLE_BACKUP */
    uint8_t  st;         /* gw_lock_state_t */
    uint32_t since;
    uint32_t down_ms;    /* link down since */
    bool     rx_valid;
    uint32_t rx_last;
    int8_t   rssi;
    bool     adv_seen;
    uint32_t adv_at;
    uint8_t  adv_flags;
    uint32_t adv_ctr;
    bool     has_addr;
    uint8_t  addr[7];
    uint32_t retry_at;
    bool     low_batt;
    int8_t   q_head;     /* command pool index, -1 */
    int8_t   inflight;
    uint32_t deadline;
} gw_lock_t;

typedef struct {
    bool     used;
    uint32_t msg_id;
    uint64_t lock_eui;
    uint16_t group;
    uint8_t  priority;
    int64_t  expires_ms; /* 0 = none */
    uint8_t  len;
    uint8_t  payload[GW_PAYLOAD_MAX];
    uint8_t  attempts, seq;
    int8_t   next, job;
    uint32_t order;
} gw_cmd_t;

typedef struct {
    bool     used;
    uint32_t msg_id;
    uint16_t pending, acked;
} gw_job_t;

typedef struct {
    bool     used;
    int8_t   lock; /* slot */
    uint8_t  retries;
    uint16_t len;
    uint32_t id, base, size, acked, sent, deadline;
    uint8_t  data[GW_OTA_BLOCK];
} gw_ota_t;

typedef struct {
    uint32_t connects, auth_ok, auth_fail, disconnects, delivered, retries, failed, uplinks, rejected, dropped_cmds;
} gw_stats_t;

typedef struct {
    char     id[GW_ID_MAX];
    uint64_t eui;
    uint8_t  max_conns;
    uint32_t connect_timeout_ms, auth_timeout_ms, ack_timeout_ms, ack_timeout_low_ms, link_down_fail_ms;
    uint8_t  max_attempts;
} gw_cfg_t;

/* Unbound locks heard recently (install mode): reported on up/link with
 * state "unbound" at most every GW_UNBOUND_REPORT_MS per lock. */
#define GW_UNBOUND_SEEN 8u
#define GW_UNBOUND_REPORT_MS 30000u
typedef struct {
    uint64_t eui;
    uint32_t at;
} gw_seen_t;

typedef struct {
    gw_ops_t   ops;
    gw_cfg_t   cfg;
    gw_lock_t  locks[GW_MAX_LOCKS];
    gw_cmd_t   cmds[GW_CMD_POOL];
    gw_job_t   jobs[GW_JOBS];
    int8_t     connecting;
    uint32_t   fc;
    uint8_t    seq;
    uint32_t   order;
    bool       grp_key;
    uint64_t   cfg_version;
    gw_seen_t  seen[GW_UNBOUND_SEEN];
    gw_stats_t stats;
    gw_ota_t   ota[GW_OTA_SESSIONS];
} gw_t;

/* cfg fields left 0 take the protocol defaults. fc_start: first link frame
 * counter; never reuse one across restarts (board: from the Unix time,
 * (unix - 1.7e9) * 64, as the Go gateway does). */
void gw_init(gw_t *g, const gw_ops_t *ops, const gw_cfg_t *cfg, uint32_t fc_start);

/* Lock list without the platform (bench): K_link installed by the caller. */
int gw_add_lock(gw_t *g, uint64_t eui, uint8_t role, const uint8_t k_link[16], uint32_t now);
int gw_find(const gw_t *g, uint64_t eui); /* slot or -1 */

/* down/gw (JSON). Keys are unwrapped with K_wrap (handle GW_KEY_WRAP,
 * installed by the port). Returns 1 if applied (persist the raw JSON),
 * 0 if ignored (old version), -1 if malformed. */
int gw_apply_config(gw_t *g, const char *json, size_t n, uint32_t now);
/* down/cmd (JSON batch). Returns the number of items, -1 if malformed. */
int gw_handle_batch(gw_t *g, const char *json, size_t n, uint32_t now);

/* down/ota (JSON: lock_eui, ota_id, offset, size, data base64). Returns 1 if
 * taken, 0 if refused (progress published), -1 if malformed. */
int gw_handle_ota(gw_t *g, const char *json, size_t n, uint32_t now);

/* Radio events. */
void gw_on_adv(gw_t *g, const uint8_t addr[7], int8_t rssi, const uint8_t *ad, size_t n, uint32_t now);
void gw_on_connected(gw_t *g, uint8_t idx, int8_t rssi, uint32_t now);
void gw_on_connect_failed(gw_t *g, uint8_t idx, uint32_t now);
void gw_on_disconnected(gw_t *g, uint8_t idx, uint8_t reason, uint32_t now);
void gw_on_notify(gw_t *g, uint8_t idx, const uint8_t *frame, size_t n, uint32_t now);

/* Every 100 ms. */
void gw_tick(gw_t *g, uint32_t now);
/* Retained up/status JSON (every 5 s and on connect). */
void gw_publish_status(gw_t *g, bool online);
size_t gw_status_json(gw_t *g, bool online, char *out, size_t cap);

int gw_ready_count(const gw_t *g);
bool gw_ready(const gw_t *g, uint64_t eui);
/* Asks a connected lock to leave and return to its primary. */
int gw_release(gw_t *g, uint64_t eui);

/* K_wrap unwrapping (also used by the port for the stored config). */
int gw_unwrap(slp_key_handle_t k_wrap, uint64_t gw_eui, uint64_t subject, const uint8_t *wrapped, size_t n,
              uint8_t key[16]);

#ifdef __cplusplus
}
#endif

#endif
