/*
 * Firmware update on the lock (docs/ble/lock-protocol.md section 18):
 * receives a signed image into the update slot while the old firmware keeps
 * working, resumes after a lost link or a power cut, checks the SHA-256 the
 * platform sent in OTA_BEGIN, and hands the image to the bootloader for a
 * trial run that the new firmware confirms (or the bootloader rolls back).
 *
 * Portable state machine: the slot and the bootloader are reached through
 * lock_ota_ops_t (nRF54L15: MCUboot secondary slot, port/ncs/src/ota_ncs.c;
 * host tests: a RAM slot). Progress is kept with hal_nvm (LOCK_NVM_OTA).
 *
 *   IDLE --BEGIN--> RECEIVING --last byte--> RECEIVED --APPLY ok--> VERIFIED
 *   VERIFIED --conditions met--> APPLYING (reboot into the trial image)
 *   trial image: self-test + gateway (or 10 min) --> CONFIRMED
 *   old image back after APPLYING --> ROLLED_BACK
 */
#ifndef LOCK_OTA_H
#define LOCK_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "slp/ops.h"
#include "slp/sha256.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOCK_OTA_PERSIST_EVERY  4096u                 /* progress made durable at least this often */
#define LOCK_OTA_KEEP_S         (7u * 86400u)         /* an unfinished session is kept this long */
#define LOCK_OTA_CONFIRM_MS     (10u * 60u * 1000u)   /* confirm without a gateway after this */
#define LOCK_OTA_APPLY_WAIT_MS  (24u * 3600u * 1000u) /* VERIFIED waiting for the apply conditions */
#define LOCK_OTA_IDLE_MS        10000u                /* no data this long: back to the normal latency */

/* OTA_REASON */
enum {
    LOCK_OTA_R_BATTERY = 1, LOCK_OTA_R_HASH = 2, LOCK_OTA_R_SIGNATURE = 3, LOCK_OTA_R_SIZE = 4,
    LOCK_OTA_R_FLASH = 5, LOCK_OTA_R_SELFTEST = 6, LOCK_OTA_R_ABORTED = 7, LOCK_OTA_R_HARDWARE = 8,
    LOCK_OTA_R_TIMEOUT = 9
};

/* Where the data comes from (one at a time). */
enum { LOCK_OTA_SRC_NONE = 0, LOCK_OTA_SRC_GATEWAY, LOCK_OTA_SRC_PHONE };

typedef struct {
    /* Largest image the update slot holds. */
    uint32_t (*slot_size)(void *ctx);
    /* Start writing the slot sequentially at offset (0: a new image, the
     * port erases what it needs; > 0: resume, offset is a multiple of
     * LOCK_OTA_PERSIST_EVERY). 0 or <0. */
    int (*open)(void *ctx, uint32_t offset);
    int (*write)(void *ctx, const uint8_t *data, size_t n);
    /* Everything written so far is in flash. */
    int (*flush)(void *ctx);
    int (*read)(void *ctx, uint32_t offset, uint8_t *buf, size_t n);
    /* Optional: bootloader format and signature pre-check of the image.
     * 0 = fine, else an OTA_REASON (signature, hardware). */
    int (*check)(void *ctx, uint32_t size, const uint8_t fw_ver[4]);
    /* Mark the slot for a trial boot and restart (does not return on a
     * real chip; host tests return). */
    void (*apply)(void *ctx);
    /* The running (trial) image is fine: keep it. */
    void (*confirm)(void *ctx);
    /* Optional: 0 if the new firmware's self-test passes (storage, keys,
     * motor driver, radio, hardware id). Without it: passes. */
    int (*selftest)(void *ctx);
    /* Restart without confirming: the bootloader goes back to the old image. */
    void (*reboot)(void *ctx);
} lock_ota_ops_t;

/* Persisted session (hal_nvm LOCK_NVM_OTA). */
typedef struct {
    uint32_t magic;
    uint32_t ota_id;
    uint32_t size;
    uint8_t  hash[SLP_SHA256_LEN];
    uint8_t  fw_ver[4];    /* version of the image in the slot */
    uint8_t  prev_ver[4];  /* version that ran when APPLYING started */
    uint32_t offset;       /* bytes durably in the slot */
    uint32_t started_unix; /* 0 = clock was not set */
    uint32_t apply_at;     /* unix, 0 = as soon as possible */
    uint8_t  state;        /* SLP_OTA_* */
    uint8_t  reason;
    uint8_t  booted_new;   /* the trial image ran at least once */
    uint8_t  pad;
} lock_ota_nv_t;

typedef struct {
    const lock_ota_ops_t *ops;
    void                 *ctx;
    lock_ota_nv_t         nv;
    uint8_t               running[4]; /* FW_VER of this firmware */
    uint32_t              next;       /* next expected byte (>= nv.offset) */
    bool                  writing;    /* slot opened at next */
    uint8_t               src;        /* LOCK_OTA_SRC_* sending data now */
    uint32_t              last_data_ms;
    uint32_t              verified_ms;
    bool                  confirm_pending; /* trial image: confirm when the link is up */
    uint32_t              boot_ms;
    /* EVT_OTA to report (lock_ota_take_event) */
    uint8_t               evt_state, evt_reason;
    uint8_t               evt_ver[4];
    bool                  evt_pending;
    /* statistics */
    uint32_t              chunks, gaps, stale;
} lock_ota_t;

/* Loads the session and works out what happened across the reboot (trial
 * image running, rollback). ops may be NULL: OTA not supported. */
void lock_ota_init(lock_ota_t *o, const lock_ota_ops_t *ops, void *ctx, const uint8_t running[4], uint32_t now);
bool lock_ota_supported(const lock_ota_t *o);
uint32_t lock_ota_slot_size(const lock_ota_t *o);

/* Commands (end to end, K_app). Return an slp_result_t. */
uint8_t lock_ota_begin(lock_ota_t *o, uint32_t ota_id, const uint8_t fw_ver[4], uint32_t size,
                       const uint8_t hash[SLP_SHA256_LEN], uint8_t batt_level, uint32_t unix_now,
                       uint32_t *offset_out);
uint8_t lock_ota_apply(lock_ota_t *o, uint32_t ota_id, uint32_t at_unix, uint32_t now);
uint8_t lock_ota_abort(lock_ota_t *o, uint32_t ota_id);

/* OTA_DATA (MAC command through a gateway or phone opcode, body after the
 * opcode). Returns true when an OTA_ACK is due: ack = ota_id u16 |
 * next_offset u32 | status u8 (7 bytes, the caller puts the opcode first). */
bool lock_ota_data(lock_ota_t *o, uint8_t src, const uint8_t *body, size_t len, uint32_t now, uint8_t ack[7]);

/* VERIFIED and the requested time has come (the caller checks door, lock,
 * phone, battery). */
bool lock_ota_due(const lock_ota_t *o, uint32_t unix_now);
/* VERIFIED for longer than LOCK_OTA_APPLY_WAIT_MS: gives up (FAILED 9). */
bool lock_ota_wait_expired(lock_ota_t *o, uint32_t now);
/* Persist APPLYING and queue EVT_OTA(APPLYING); then the caller waits for
 * the uplink to be acknowledged and calls lock_ota_reboot_into(). */
void lock_ota_start_apply(lock_ota_t *o);
void lock_ota_reboot_into(lock_ota_t *o);

/* Trial image: self-test and confirm once link_ready (or after
 * LOCK_OTA_CONFIRM_MS). Call on every wake-up. */
void lock_ota_tick(lock_ota_t *o, uint32_t now, bool link_ready);

/* An EVT_OTA waiting to go up: state, reason (0 = none), FW_VER. */
bool lock_ota_take_event(lock_ota_t *o, uint32_t *ota_id, uint8_t *state, uint8_t *reason, uint8_t ver[4]);

/* Busy with something a factory reset must not interrupt (APPLYING). */
bool lock_ota_busy(const lock_ota_t *o);
/* Receiving and data seen within LOCK_OTA_IDLE_MS (fast link wanted). */
bool lock_ota_streaming(const lock_ota_t *o, uint32_t now);

#ifdef __cplusplus
}
#endif

#endif
