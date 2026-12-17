#include "lock_ota.h"

#include <string.h>

#include "hal.h"
#include "lock_nvm.h"
#include "slp/app.h"

#define OTA_MAGIC 0x4F544131u /* "OTA1" */

static void save(lock_ota_t *o) { (void)hal_nvm_write(LOCK_NVM_OTA, &o->nv, sizeof(o->nv)); }

static void event(lock_ota_t *o, uint8_t state, uint8_t reason, const uint8_t ver[4])
{
    o->evt_state = state;
    o->evt_reason = reason;
    memcpy(o->evt_ver, ver, 4);
    o->evt_pending = true;
}

static void fail(lock_ota_t *o, uint8_t reason)
{
    o->nv.state = SLP_OTA_FAILED;
    o->nv.reason = reason;
    o->writing = false;
    save(o);
    event(o, SLP_OTA_FAILED, reason, o->running);
}

bool lock_ota_supported(const lock_ota_t *o) { return o->ops != NULL; }

uint32_t lock_ota_slot_size(const lock_ota_t *o) { return o->ops ? o->ops->slot_size(o->ctx) : 0; }

void lock_ota_init(lock_ota_t *o, const lock_ota_ops_t *ops, void *ctx, const uint8_t running[4], uint32_t now)
{
    memset(o, 0, sizeof(*o));
    o->ops = ops;
    o->ctx = ctx;
    o->boot_ms = now;
    memcpy(o->running, running, 4);
    if (!ops) {
        o->nv.magic = OTA_MAGIC; /* no update slot on this build */
        return;
    }
    if (hal_nvm_read(LOCK_NVM_OTA, &o->nv, sizeof(o->nv)) != (int)sizeof(o->nv) || o->nv.magic != OTA_MAGIC) {
        memset(&o->nv, 0, sizeof(o->nv));
        o->nv.magic = OTA_MAGIC;
        return;
    }
    o->next = o->nv.offset;
    if (o->nv.state != SLP_OTA_APPLYING) {
        return;
    }
    if (memcmp(running, o->nv.fw_ver, 4) == 0 && memcmp(running, o->nv.prev_ver, 4) != 0) {
        /* The trial image is running: remember it ran (a reboot before the
         * confirmation brings the old one back: reason 6), self-test and
         * confirm once the gateway accepts it. */
        if (!o->nv.booted_new) {
            o->nv.booted_new = 1;
            save(o);
        }
        o->confirm_pending = true;
        return;
    }
    /* The old image again: the bootloader refused the new one (signature),
     * or the trial image failed before confirming. */
    uint8_t reason = o->nv.booted_new ? LOCK_OTA_R_SELFTEST : LOCK_OTA_R_SIGNATURE;
    o->nv.state = SLP_OTA_ROLLED_BACK;
    o->nv.reason = reason;
    save(o);
    event(o, SLP_OTA_ROLLED_BACK, reason, running);
}

static bool session_alive(const lock_ota_t *o, uint32_t unix_now)
{
    if (o->nv.state == SLP_OTA_IDLE || o->nv.state == SLP_OTA_FAILED || o->nv.state == SLP_OTA_ROLLED_BACK ||
        o->nv.state == SLP_OTA_CONFIRMED) {
        return false;
    }
    if (o->nv.state == SLP_OTA_RECEIVING && o->nv.started_unix && unix_now > o->nv.started_unix &&
        unix_now - o->nv.started_unix > LOCK_OTA_KEEP_S) {
        return false; /* unfinished for a week: start over */
    }
    return true;
}

uint8_t lock_ota_begin(lock_ota_t *o, uint32_t ota_id, const uint8_t fw_ver[4], uint32_t size,
                       const uint8_t hash[SLP_SHA256_LEN], uint8_t batt_level, uint32_t unix_now,
                       uint32_t *offset_out)
{
    *offset_out = 0;
    if (!o->ops) {
        return SLP_RESULT_UNKNOWN; /* this lock has no update slot */
    }
    if (o->nv.state == SLP_OTA_APPLYING) {
        return SLP_RESULT_BUSY;
    }
    if (batt_level != 0) {
        return SLP_RESULT_LOW_BATTERY;
    }
    if (size == 0 || size > o->ops->slot_size(o->ctx)) {
        o->nv.ota_id = ota_id;
        o->nv.size = size;
        o->nv.state = SLP_OTA_FAILED;
        o->nv.reason = LOCK_OTA_R_SIZE;
        save(o);
        return SLP_RESULT_BAD_PARAM;
    }
    if (memcmp(fw_ver, o->running, 4) == 0) {
        *offset_out = size; /* already running it */
        o->nv.ota_id = ota_id;
        o->nv.state = SLP_OTA_CONFIRMED;
        o->nv.reason = 0;
        save(o);
        return SLP_RESULT_OK;
    }
    if (session_alive(o, unix_now) && o->nv.ota_id == ota_id && o->nv.size == size &&
        memcmp(o->nv.hash, hash, SLP_SHA256_LEN) == 0) {
        *offset_out = o->nv.offset; /* resume */
        o->next = o->nv.offset;
        o->writing = false;
        o->src = LOCK_OTA_SRC_NONE;
        return SLP_RESULT_OK;
    }
    /* new session: the old one (if any) is dropped */
    memset(&o->nv, 0, sizeof(o->nv));
    o->nv.magic = OTA_MAGIC;
    o->nv.ota_id = ota_id;
    o->nv.size = size;
    memcpy(o->nv.hash, hash, SLP_SHA256_LEN);
    memcpy(o->nv.fw_ver, fw_ver, 4);
    o->nv.started_unix = unix_now;
    o->nv.state = SLP_OTA_RECEIVING;
    o->next = 0;
    o->writing = false;
    o->src = LOCK_OTA_SRC_NONE;
    save(o);
    return SLP_RESULT_OK;
}

static void put_ack(uint8_t ack[7], uint16_t id16, uint32_t next, uint8_t status)
{
    ack[0] = (uint8_t)id16;
    ack[1] = (uint8_t)(id16 >> 8);
    ack[2] = (uint8_t)next;
    ack[3] = (uint8_t)(next >> 8);
    ack[4] = (uint8_t)(next >> 16);
    ack[5] = (uint8_t)(next >> 24);
    ack[6] = status;
}

bool lock_ota_data(lock_ota_t *o, uint8_t src, const uint8_t *b, size_t len, uint32_t now, uint8_t ack[7])
{
    if (len < 6) {
        return false;
    }
    uint16_t id16 = (uint16_t)(b[0] | b[1] << 8);
    uint32_t off = slp_le32(b + 2);
    const uint8_t *d = b + 6;
    size_t n = len - 6;
    bool active = o->ops && o->nv.state == SLP_OTA_RECEIVING && (uint16_t)o->nv.ota_id == id16;
    bool other = o->src != LOCK_OTA_SRC_NONE && o->src != src && now - o->last_data_ms < LOCK_OTA_IDLE_MS;
    if (!active || other) {
        o->stale++;
        put_ack(ack, id16, active ? o->next : 0, SLB_OTA_ACK_STALE);
        return true;
    }
    if (n == 0 || off != o->next || off + n > o->nv.size) {
        o->gaps++;
        put_ack(ack, id16, o->next, SLB_OTA_ACK_GAP);
        return true;
    }
    o->src = src;
    o->last_data_ms = now;
    if (!o->writing) {
        if (o->ops->open(o->ctx, o->next) != 0) {
            fail(o, LOCK_OTA_R_FLASH);
            put_ack(ack, id16, o->next, SLB_OTA_ACK_FLASH);
            return true;
        }
        o->writing = true;
    }
    if (o->ops->write(o->ctx, d, n) != 0) {
        fail(o, LOCK_OTA_R_FLASH);
        put_ack(ack, id16, o->next, SLB_OTA_ACK_FLASH);
        return true;
    }
    o->chunks++;
    uint32_t before = o->next;
    o->next += (uint32_t)n;
    if (o->next == o->nv.size) {
        if (o->ops->flush(o->ctx) != 0) {
            fail(o, LOCK_OTA_R_FLASH);
            put_ack(ack, id16, before, SLB_OTA_ACK_FLASH);
            return true;
        }
        o->writing = false;
        o->nv.offset = o->next;
        o->nv.state = SLP_OTA_RECEIVED;
        save(o);
        event(o, SLP_OTA_RECEIVED, 0, o->running);
        put_ack(ack, id16, o->next, SLB_OTA_ACK_DONE);
        return true;
    }
    if (o->next / LOCK_OTA_PERSIST_EVERY != before / LOCK_OTA_PERSIST_EVERY) {
        /* progress made durable at the 4 KB boundary just crossed */
        if (o->ops->flush(o->ctx) != 0) {
            fail(o, LOCK_OTA_R_FLASH);
            put_ack(ack, id16, before, SLB_OTA_ACK_FLASH);
            return true;
        }
        o->nv.offset = o->next / LOCK_OTA_PERSIST_EVERY * LOCK_OTA_PERSIST_EVERY;
        save(o);
    }
    if (o->next / SLB_OTA_ACK_EVERY != before / SLB_OTA_ACK_EVERY) {
        put_ack(ack, id16, o->next, SLB_OTA_ACK_OK);
        return true;
    }
    return false;
}

static bool hash_ok(lock_ota_t *o)
{
    slp_sha256_t s;
    uint8_t buf[256], h[SLP_SHA256_LEN];
    slp_sha256_init(&s);
    for (uint32_t off = 0; off < o->nv.size;) {
        size_t n = o->nv.size - off < sizeof(buf) ? o->nv.size - off : sizeof(buf);
        if (o->ops->read(o->ctx, off, buf, n) != 0) {
            return false;
        }
        slp_sha256_update(&s, buf, n);
        off += (uint32_t)n;
    }
    slp_sha256_final(&s, h);
    return memcmp(h, o->nv.hash, SLP_SHA256_LEN) == 0;
}

uint8_t lock_ota_apply(lock_ota_t *o, uint32_t ota_id, uint32_t at_unix, uint32_t now)
{
    if (!o->ops || o->nv.ota_id != ota_id) {
        return SLP_RESULT_DENIED;
    }
    if (o->nv.state == SLP_OTA_VERIFIED) {
        o->nv.apply_at = at_unix; /* a new time for the same image */
        save(o);
        return SLP_RESULT_OK;
    }
    if (o->nv.state != SLP_OTA_RECEIVED) {
        return o->nv.state == SLP_OTA_APPLYING ? SLP_RESULT_BUSY : SLP_RESULT_DENIED;
    }
    if (!hash_ok(o)) {
        fail(o, LOCK_OTA_R_HASH);
        o->nv.offset = 0; /* the same OTA_BEGIN downloads again from 0 */
        save(o);
        return SLP_RESULT_VERIFY_FAIL;
    }
    int why = o->ops->check ? o->ops->check(o->ctx, o->nv.size, o->nv.fw_ver) : 0;
    if (why) {
        fail(o, (uint8_t)why);
        o->nv.offset = 0;
        save(o);
        return SLP_RESULT_VERIFY_FAIL;
    }
    o->nv.state = SLP_OTA_VERIFIED;
    o->nv.apply_at = at_unix;
    o->verified_ms = now;
    save(o);
    return SLP_RESULT_OK;
}

uint8_t lock_ota_abort(lock_ota_t *o, uint32_t ota_id)
{
    if (ota_id != 0 && ota_id != o->nv.ota_id) {
        return SLP_RESULT_OK; /* nothing of that id: idempotent */
    }
    if (o->nv.state == SLP_OTA_APPLYING) {
        return SLP_RESULT_BUSY;
    }
    if (o->nv.state == SLP_OTA_RECEIVING || o->nv.state == SLP_OTA_RECEIVED || o->nv.state == SLP_OTA_VERIFIED) {
        o->nv.state = SLP_OTA_IDLE;
        o->nv.reason = LOCK_OTA_R_ABORTED;
        o->nv.offset = 0;
        o->writing = false;
        save(o);
    }
    return SLP_RESULT_OK;
}

bool lock_ota_due(const lock_ota_t *o, uint32_t unix_now)
{
    return o->nv.state == SLP_OTA_VERIFIED && (o->nv.apply_at == 0 || unix_now >= o->nv.apply_at);
}

bool lock_ota_wait_expired(lock_ota_t *o, uint32_t now)
{
    if (o->nv.state != SLP_OTA_VERIFIED || now - o->verified_ms < LOCK_OTA_APPLY_WAIT_MS) {
        return false;
    }
    if (o->nv.apply_at) {
        return false; /* waiting for a time the platform chose */
    }
    fail(o, LOCK_OTA_R_TIMEOUT);
    return true;
}

void lock_ota_start_apply(lock_ota_t *o)
{
    o->nv.state = SLP_OTA_APPLYING;
    o->nv.booted_new = 0;
    memcpy(o->nv.prev_ver, o->running, 4);
    save(o);
    event(o, SLP_OTA_APPLYING, 0, o->running);
}

void lock_ota_reboot_into(lock_ota_t *o)
{
    if (o->ops && o->nv.state == SLP_OTA_APPLYING) {
        o->ops->apply(o->ctx);
    }
}

void lock_ota_tick(lock_ota_t *o, uint32_t now, bool link_ready)
{
    if (!o->confirm_pending || !o->ops) {
        return;
    }
    if (!link_ready && now - o->boot_ms < LOCK_OTA_CONFIRM_MS) {
        return;
    }
    o->confirm_pending = false;
    if (o->ops->selftest && o->ops->selftest(o->ctx) != 0) {
        /* not confirmed: the bootloader brings the old image back, which
         * then reports ROLLED_BACK (reason 6) */
        if (o->ops->reboot) {
            o->ops->reboot(o->ctx);
        }
        return;
    }
    o->ops->confirm(o->ctx);
    o->nv.state = SLP_OTA_CONFIRMED;
    o->nv.reason = 0;
    save(o);
    event(o, SLP_OTA_CONFIRMED, 0, o->running);
}

bool lock_ota_take_event(lock_ota_t *o, uint32_t *ota_id, uint8_t *state, uint8_t *reason, uint8_t ver[4])
{
    if (!o->evt_pending) {
        return false;
    }
    o->evt_pending = false;
    *ota_id = o->nv.ota_id;
    *state = o->evt_state;
    *reason = o->evt_reason;
    memcpy(ver, o->evt_ver, 4);
    return true;
}

bool lock_ota_busy(const lock_ota_t *o) { return o->nv.state == SLP_OTA_APPLYING; }

bool lock_ota_streaming(const lock_ota_t *o, uint32_t now)
{
    return o->nv.state == SLP_OTA_RECEIVING && o->src != LOCK_OTA_SRC_NONE && now - o->last_data_ms < LOCK_OTA_IDLE_MS;
}
