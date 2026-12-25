/*
 * Lock application layer: executes decrypted end-to-end platform commands
 * and local events at the door (card, keypad, BLE phone, door sensor,
 * inside double lock, tamper switch, call button), keeps the record log,
 * and queues the uplink events the platform should hear about.
 *
 * Feature list and the reasoning behind each behaviour: docs/lock-features.md.
 */
#ifndef LOCK_APP_H
#define LOCK_APP_H

#include <stddef.h>
#include <stdint.h>

#include "credential.h"
#include "lock_core.h"
#include "offline_pwd.h"
#include "slp/app.h"
#include "slp/ops.h"
#include "slp/security.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 4 x AA alkaline: 6.0 V new, ~1.1 V/cell = low, ~1.0 V/cell = critical. */
#define LOCK_BATT_LOW_MV      4400u
#define LOCK_BATT_CRITICAL_MV 4000u
/* Hysteresis so a level does not flap around a threshold under load. */
#define LOCK_BATT_HYST_MV     100u

/* Events waiting for the radio; the log ring keeps more for READ_LOG. */
#define LOCK_EVT_QUEUE 16u
#define LOCK_LOG_SIZE  128u

/* How long a visitor's unlock request stays answerable. */
#define LOCK_REQ_WINDOW_S 60u

/* BLE offline token: USER_ID(4) VALID_TO(4) FLAGS(1) MAC(8). */
#define LOCK_BLE_TOKEN_LEN 17u

/* Install mode (not bound yet): the experience code that opens the door
 * (docs/ble/lock-protocol.md 4.2). */
#define LOCK_TRIAL_PIN "123456"

/* LOG_SEQ is persisted in blocks so a reboot never reuses one. */
#define LOCK_LOG_SEQ_BLOCK 64u
/* Credential prompts (hal_prompt): the same prompt again within this long
 * is not repeated, so a platform sync of many cards says it once. */
#define LOCK_PROMPT_QUIET_MS 3000u

/* Persisted lock state that survives a factory reset (LOCK_NVM_SYS). */
typedef struct {
    uint32_t magic;
    uint32_t auth_no;       /* highest FACTORY_RESET AUTH_NO accepted */
    uint32_t log_seq_bound; /* LOG_SEQ never restarts below this */
    uint8_t  reset_pending; /* RESET_SCOPE of a reset that has to be finished */
    uint8_t  pad[3];
} lock_sys_nv_t;

/* The clock is lost with the battery, and so is the MSG_ID cache. These two
 * bounds stay, so commands recorded earlier cannot be played back then.
 * A record of its own: growing lock_sys_nv_t would drop AUTH_NO on update. */
#define LOCK_TIME_SAVE_S 3600u /* store the clock once per hour (flash wear) */
#define LOCK_TIME_SLACK_S 600u /* TIME_SYNC may correct a fast clock by this much */
typedef struct {
    uint32_t magic;
    uint32_t floor;     /* the real time is not before this, 0 = unknown */
    uint32_t last_sync; /* UNIX_TIME of the newest TIME_SYNC command accepted */
} lock_time_nv_t;

typedef struct lock_app lock_app_t;

/* Commands lock_app hands to the layer above (BLE node: DEV_INFO, OTA,
 * FACTORY_RESET). exec returns true if it knows the command and sets *res;
 * reply appends the TLVs after RESULT. */
typedef struct {
    bool (*exec)(void *ctx, const slp_app_hdr_t *h, const slp_app_reader_t *r, uint8_t *res);
    int (*reply)(void *ctx, const slp_app_hdr_t *h, uint8_t res, slp_app_writer_t *w);
    void *ctx;
} lock_app_ext_t;

typedef struct {
    uint16_t autolock_s;    /* open time before auto relock */
    uint8_t  volume;        /* 0 mute .. 3 */
    uint8_t  remote_allowed;/* 0: remote unlock only as answer to a request */
    uint8_t  wrong_limit;   /* failed attempts before lockout, 0 = off */
    uint16_t lockout_s;
    uint16_t heartbeat_s;
    uint16_t door_alarm_s;  /* door-left-open alarm, 0 = off */
    int16_t  tz_offset_min; /* local time for weekly schedules (China: +480) */
} lock_cfg_t;

typedef struct {
    uint8_t  type;        /* SLP_EVT_ACCESS / ALARM / BATTERY / DOOR / UNLOCK_REQ */
    uint8_t  result;      /* access: slp_result_t */
    uint8_t  cred_type;
    uint8_t  source;      /* access: lock_source_t */
    uint8_t  alarm;       /* slp_alarm_t */
    uint8_t  door;
    uint8_t  double_lock;
    uint8_t  replayed;
    uint8_t  id_len;
    uint8_t  id[CRED_ID_MAX];
    uint16_t req_id;
    uint16_t battery_mv;
    uint8_t  batt_level;  /* slp_batt_level_t */
    uint32_t user_id;
    uint32_t at_unix;
    uint32_t log_seq;
    /* SLP_EVT_OTA (not a record: no LOG_SEQ) */
    uint32_t ota_id;
    uint8_t  ota_state, ota_reason;
    uint8_t  fw_ver[4];
} lock_event_t;

struct lock_app {
    lock_core_t       core;
    lock_cfg_t        cfg;
    cred_store_t      creds;
    ofp_state_t       ofp;
    slp_msgid_cache_t dedup;
    uint8_t           batt_level;
    /* uplink queue */
    lock_event_t      evq[LOCK_EVT_QUEUE];
    uint8_t           evq_head;
    uint8_t           evq_count;
    uint32_t          evt_dropped;
    uint32_t          evt_seq;
    /* record log (NVM ring on EFR32) */
    lock_event_t      log[LOCK_LOG_SIZE];
    uint32_t          log_seq;      /* seq of the newest record, 0 = none */
    /* door and security */
    bool              door_open;
    uint32_t          door_open_ms;
    bool              door_alarmed;
    uint8_t           wrong_count;
    uint32_t          locked_out_until_ms; /* 0 = not locked out */
    /* visitor unlock request */
    uint16_t          req_id;
    uint32_t          req_until_ms;        /* 0 = none pending */
    uint32_t          clock_fixes;         /* beacon time corrections */
    /* v1.1 */
    bool              install_mode;        /* not bound: experience mode (4.2) */
    uint8_t           prompt_last;         /* hal_prompt_t + 1 of the last credential prompt, 0 = none */
    uint8_t           prompt_last_type;
    uint32_t          prompt_at_ms;
    lock_sys_nv_t     sys;
    lock_time_nv_t    tm;
    uint8_t           fw_ver[4];           /* FW_VER of this firmware */
    uint8_t           reset_cause;         /* RESET_CAUSE of the last boot */
    const lock_app_ext_t *ext;
};

void lock_app_init(lock_app_t *a);
/* Restores the persisted configuration and LOG_SEQ / AUTH_NO (hal_nvm). */
void lock_app_load(lock_app_t *a);
void lock_app_save_sys(lock_app_t *a);
/* Factory reset scope (SLP_RESET_*) on what lock_app holds: credentials,
 * configuration (back to defaults, stored copy deleted), record log and
 * event queue. LOG_SEQ and AUTH_NO stay. */
void lock_app_erase(lock_app_t *a, uint8_t scope);
/* Queues an EVT_OTA (not a record). */
void lock_app_ota_event(lock_app_t *a, uint32_t ota_id, uint8_t state, uint8_t reason, const uint8_t fw_ver[4]);
/* Records a maintenance login (SOURCE admin/maintenance, no opening). */
void lock_app_maint_login(lock_app_t *a, uint32_t user_id);
/* Bound lock: the setup key was held 10 s. Alarm 8, no reset. */
void lock_app_reset_attempt(lock_app_t *a);

/* Executes one plaintext app message (after the end-to-end MIC check) and
 * writes the SLP_RSP_RESULT message into rsp. Returns the response length,
 * or 0 if no response can be built. */
size_t lock_app_handle_command(lock_app_t *a, const uint8_t *req, size_t req_len,
                               uint8_t *rsp, size_t rsp_cap);

/* ---- local events at the door ---- */

/* Card / fingerprint / face presented. Queues an SLP_EVT_ACCESS record. */
slp_result_t lock_app_access(lock_app_t *a, uint8_t cred_type, const uint8_t *id, uint8_t id_len);
/* Digits typed on the keypad then '#': stored passwords (decoy digits
 * allowed) and offline passwords. */
slp_result_t lock_app_keypad(lock_app_t *a, const uint8_t *digits, uint8_t len);
/* Phone at the door over BLE presenting a platform-issued token (works with
 * no gateway at all). */
slp_result_t lock_app_ble(lock_app_t *a, const uint8_t *token, uint8_t len);
/* Same decision once the BLE layer has checked the phone's proof itself
 * (BLE edition challenge-response, slp/ble.h): proof_ok false records a
 * denied attempt. */
slp_result_t lock_app_ble_open(lock_app_t *a, uint32_t user, uint32_t valid_to, uint8_t flags, bool proof_ok);
void lock_app_door(lock_app_t *a, bool open);
void lock_app_double_lock(lock_app_t *a, bool on);
/* The radio's fake-wake-up guard reduced the sniff rate (battery drain attack). */
void lock_app_rf_jam(lock_app_t *a);
void lock_app_tamper(lock_app_t *a);
void lock_app_mech_key(lock_app_t *a);
/* Visitor pressed the call button: returns the request id. */
uint16_t lock_app_doorbell(lock_app_t *a);

/* Call on every wake-up: auto relock, lockout expiry, door-open alarm. */
void lock_app_tick(lock_app_t *a);

/* Wall clock from the gateway beacon. Corrects drift above 2 s; returns the
 * applied correction in seconds (0 = none). */
/* A FACTORY_RESET authorised until expires_at was accepted: if the stored
 * time lies beyond that, it was wrong; forget it so the lock can be set up. */
void lock_app_time_on_reset(lock_app_t *a, uint32_t expires_at);
int32_t lock_app_time_sync(lock_app_t *a, uint32_t unix_s);
/* Time that was signed for a nonce of this lock a moment ago (phone, 11.8). */
void lock_app_time_fresh(lock_app_t *a, uint32_t unix_s);

/* Samples the battery; queues SLP_EVT_BATTERY when the level changes. */
slp_batt_level_t lock_app_battery_check(lock_app_t *a);

/* Pops the oldest queued event as a plaintext app message. Returns its
 * length, or 0 when the queue is empty. */
size_t lock_app_pop_event(lock_app_t *a, uint8_t *buf, size_t cap);

/* Builds the SLP_EVT_HEARTBEAT message. */
size_t lock_app_heartbeat(lock_app_t *a, uint8_t *buf, size_t cap, slp_hb_reason_t reason);
/* Next heartbeat interval in ms: configured interval, x4 on critical
 * battery, with +-10 % jitter from `rnd` so a building does not report in
 * lock step. */
uint32_t lock_app_heartbeat_ms(const lock_app_t *a, uint32_t rnd);

/* Status flags (SLP_LF_*). */
uint8_t lock_app_flags(const lock_app_t *a);
/* Minutes since Monday 00:00, local time. */
uint16_t lock_app_local_min_of_week(const lock_app_t *a, uint32_t unix_s);

#ifdef __cplusplus
}
#endif

#endif /* LOCK_APP_H */
