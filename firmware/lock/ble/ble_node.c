#include "ble_node.h"

#include <stdio.h>
#include <string.h>

#include "slp/app.h"
#include "slp/ble.h"
#include "slp/frame.h"
#include "slp/secure.h"
#include "hal.h"

#define PHONE_PART_TIMEOUT_MS 3000u

static void nlog(ble_node_t *n, const char *msg)
{
    if (n->ops->log) {
        n->ops->log(n->ctx, msg);
    }
}

static uint32_t rnd(ble_node_t *n)
{
    uint32_t x = n->rnd ? n->rnd : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    n->rnd = x;
    return x;
}

static bool take_fc(ble_node_t *n, uint32_t *fc)
{
    bool persist;
    uint32_t pv;
    if (slp_txctr_take(&n->txc, fc, &persist, &pv) != SLP_OK) {
        nlog(n, "link frame counter exhausted: K_link must be rotated");
        return false;
    }
    if (persist && n->ops->persist_txctr) {
        n->ops->persist_txctr(n->ctx, pv);
    }
    return true;
}

static uint64_t peer_eui(const ble_node_t *n)
{
    const ble_gw_t *g = ble_link_peer(&n->link);
    return g ? g->eui : 0;
}

/* Secured unicast frame to the connected gateway. */
static bool send_frame(ble_node_t *n, uint8_t type, bool ack_req, uint8_t seq, const uint8_t *pl,
                       size_t plen)
{
    if (!ble_link_peer(&n->link)) {
        return false;
    }
    uint32_t fc;
    if (!take_fc(n, &fc)) {
        return false;
    }
    slp_frame_t f = {
        .type = type, .security = true, .ack_request = ack_req, .seq = seq, .pan_id = SLB_PAN,
        .dst_mode = SLP_ADDR_NONE, .src_mode = SLP_ADDR_NONE, .frame_counter = fc,
        .key_id = SLP_KEY_LINK, .payload = pl, .payload_len = plen,
    };
    uint8_t frame[SLP_MAX_FRAME_LEN];
    size_t flen;
    if (slp_frame_encode_secure(n->k_link, n->eui, &f, frame, sizeof(frame), &flen) != SLP_OK) {
        nlog(n, "uplink frame too long");
        return false;
    }
    n->ops->send(n->ctx, frame, flen);
    return true;
}

static bool phone_window(const ble_node_t *n, uint32_t now)
{
    /* install mode: the installer app may come at any time (4.3) */
    bool open = (int32_t)(n->phone_until - now) > 0 || n->link.state == BLE_LS_UNBOUND;
    return n->ops->phone_send && n->phone == BLE_PH_NONE && open;
}

/* One advertisement serves both audiences: gateways (link manager, filter
 * accept list) while the link is down, phones (no filter) in the window
 * after a keypad touch, also while the gateway link is up. */
static void send_adv(ble_node_t *n, uint32_t now)
{
    bool gw = (n->link.state == BLE_LS_ADV || n->link.state == BLE_LS_UNBOUND) && n->link.adv_ms != 0;
    bool ph = phone_window(n, now);
    n->adv_phone = ph;
    if (!gw && !ph) {
        n->ops->adv(n->ctx, 0, 0, NULL, 0);
        return;
    }
    uint8_t flags = gw ? ble_link_adv_flags(&n->link) : (uint8_t)(n->link.low_batt ? SLB_ADV_F_LOW_BATT : 0);
    if (n->alarm_pending) {
        flags |= SLB_ADV_F_ALARM;
    }
    uint16_t ms = gw ? n->link.adv_ms : 0;
    uint8_t allow = gw ? n->link.allow : 0;
    if (ph) {
        flags |= SLB_ADV_F_PHONE | SLB_ADV_F_SMALL;
        if (n->field_ready && (int32_t)(n->field_until - now) > 0) flags |= SLB_ADV_F_SETUP;
        allow |= SLB_ALLOW_PHONE;
        if (ms == 0 || ms > SLB_PHONE_ADV_MS) {
            ms = SLB_PHONE_ADV_MS;
        }
    }
    uint32_t ctr;
    uint8_t data[SLB_ADV_LEN];
    if (!take_fc(n, &ctr) || slb_adv_build(n->k_link, n->eui, flags, ctr, data) != SLP_OK) {
        return;
    }
    n->adv_flags = flags;
    n->ops->adv(n->ctx, ms, allow, data, sizeof(data));
}

static void send_auth_req(ble_node_t *n)
{
    uint8_t pl[SLB_AUTH_REQ_LEN];
    pl[0] = SLB_MAC_AUTH_REQ;
    memcpy(pl + 1, n->link.challenge, SLB_CHALLENGE_LEN);
    pl[9] = n->link.lost || n->link.ever_ready ? SLB_AUTH_RECONNECT : SLB_AUTH_BOOT;
    pl[10] = n->app->batt_level;
    pl[11] = (uint8_t)((n->alarm_pending ? SLB_ADV_F_ALARM : 0) | (n->link.low_batt ? SLB_ADV_F_LOW_BATT : 0));
    send_frame(n, SLP_FT_MAC_CMD, false, ++n->seq, pl, sizeof(pl));
}

/* ---- uplink queue ---- */

static void transmit_head(ble_node_t *n, const lock_upq_item_t *it, uint32_t now)
{
    uint8_t buf[SLP_MAX_FRAME_LEN];
    size_t sealed;
    memcpy(buf, it->msg, it->len);
    /* UPSEQ stays above every link counter handed out so far, so after a
     * reboot (counter restored from its persisted bound) it never repeats. */
    n->upseq = n->upseq + 1u > n->txc.next ? n->upseq + 1u : n->txc.next;
    if (slp_app_seal_up(n->k_app, n->eui, n->upseq, buf, it->len, sizeof(buf), &sealed) != SLP_OK) {
        return;
    }
    uint8_t seq = ++n->seq;
    if (send_frame(n, SLP_FT_DATA, true, seq, buf, sealed)) {
        lock_upq_sent(&n->upq, seq, now);
        n->uplinks++;
    }
}

static void upq_service(ble_node_t *n, uint32_t now)
{
    if (lock_upq_check_timeout(&n->upq, now)) {
        nlog(n, "uplink dropped after retries (still in the record log; the platform pulls gaps)");
    }
    if (!ble_node_ready(n)) {
        return;
    }
    const lock_upq_item_t *it = lock_upq_due(&n->upq, now);
    if (it) {
        transmit_head(n, it, now);
    }
}

static bool alarm_queued(const lock_app_t *a)
{
    for (uint8_t i = 0; i < a->evq_count; i++) {
        if (a->evq[(a->evq_head + i) % LOCK_EVT_QUEUE].type == SLP_EVT_ALARM) {
            return true;
        }
    }
    return false;
}

/* Recorded events move to the uplink queue only while the link is up; the
 * rest wait in lock_app (event queue + record log). */
static void flush_events(ble_node_t *n, uint32_t now)
{
    uint8_t m[LOCK_UPQ_MSG_MAX];
    size_t len;
    /* Event MSG_IDs follow the persisted frame counter, so they keep
     * growing across reboots (the platform drops a repeated CMD + MSG_ID). */
    if (n->app->evt_seq < n->txc.next) {
        n->app->evt_seq = n->txc.next;
    }
    while (ble_node_ready(n) && lock_upq_free(&n->upq) > 0 &&
           (len = lock_app_pop_event(n->app, m, sizeof(m))) > 0) {
        lock_upq_push(&n->upq, m, len);
    }
    upq_service(n, now);
}

static void heartbeat(ble_node_t *n, slp_hb_reason_t why, uint32_t now)
{
    if (n->app->evt_seq < n->txc.next) {
        n->app->evt_seq = n->txc.next;
    }
    uint8_t m[LOCK_UPQ_MSG_MAX];
    size_t len = lock_app_heartbeat(n->app, m, sizeof(m), why);
    if (len) {
        lock_upq_push(&n->upq, m, len);
    }
    n->hb_due_ms = now + lock_app_heartbeat_ms(n->app, rnd(n));
    flush_events(n, now);
}

static void apply(ble_node_t *n, unsigned act, uint32_t now)
{
    if (act & BLE_ACT_ADV) {
        send_adv(n, now);
    }
    if (act & BLE_ACT_SEND_AUTH) {
        send_auth_req(n);
    }
    if (act & BLE_ACT_CONN_PARAMS) {
        n->ops->conn_params(n->ctx, n->link.conn_interval_ms, n->link.conn_latency, n->link.supervision_ms);
    }
    if (act & BLE_ACT_READY) {
        n->alarm_pending = false;
        heartbeat(n, (act & BLE_ACT_RECONNECTED) ? SLP_HB_RECONNECT : SLP_HB_BOOT, now);
    }
    if (act & BLE_ACT_DISCONNECT) {
        n->ops->disconnect(n->ctx); /* the stack reports it back via ble_node_on_disconnect */
    }
}

/* ---- protocol v1.1: device info, factory reset, OTA (lock_app extension) ---- */

static bool find_tlv(const slp_app_reader_t *r, uint8_t type, uint8_t want_len, const uint8_t **v)
{
    uint8_t l;
    return slp_app_find(r, type, v, &l) == 1 && l == want_len;
}

static void do_reset(ble_node_t *n, uint8_t scope, uint32_t now)
{
    lock_app_erase(n->app, scope);
    if (scope & SLP_RESET_LOGS) {
        lock_upq_init(&n->upq);
    }
    if (scope & SLP_RESET_BINDING) {
        if (n->ops->persist_binding) {
            n->ops->persist_binding(n->ctx, NULL, 0); /* the port drops the group keys too */
        }
        for (uint8_t i = 0; i < SLB_MAX_GW; i++) {
            ble_node_set_group_keys(n, i, 0, 0);
        }
        ble_node_bind(n, NULL, 0, now);
    }
    if (n->sys && n->sys->factory_erase) {
        n->sys->factory_erase(n->sys_ctx, scope);
    }
    n->app->sys.reset_pending = 0;
    lock_app_save_sys(n->app);
    nlog(n, "factory reset done");
}

static uint8_t factory_reset(ble_node_t *n, const slp_app_hdr_t *h, const slp_app_reader_t *r, uint32_t now)
{
    const uint8_t *va, *vs;
    if (!find_tlv(r, SLP_TLV_AUTH_NO, 4, &va) || !find_tlv(r, SLP_TLV_RESET_SCOPE, 1, &vs) || vs[0] == 0 ||
        h->expires_at == 0) {
        return SLP_RESULT_BAD_PARAM;
    }
    uint32_t auth = slp_le32(va);
    if (auth <= n->app->sys.auth_no) {
        return SLP_RESULT_DENIED; /* an old authorisation played back */
    }
    if (n->app->batt_level == SLP_BATT_CRITICAL) {
        return SLP_RESULT_LOW_BATTERY;
    }
    if (n->pend != BLE_PEND_NONE || lock_ota_busy(&n->ota)) {
        return SLP_RESULT_BUSY;
    }
    /* one atomic write: from here a power cut finishes the reset at boot */
    lock_app_time_on_reset(n->app, h->expires_at);
    n->app->sys.auth_no = auth;
    n->app->sys.reset_pending = vs[0];
    lock_app_save_sys(n->app);
    n->pend = BLE_PEND_RESET;
    n->pend_scope = vs[0];
    if (n->cmd_from_phone) {
        n->pend_min = now + 1000u; /* RELAY_UP on its way to the app */
        n->pend_at = n->pend_min;
    } else {
        n->pend_min = now;
        n->pend_at = now + ((vs[0] & SLP_RESET_LOGS) ? 10000u : 3000u); /* result acked, records sent */
    }
    nlog(n, "factory reset authorised: finishing once the result is delivered");
    return SLP_RESULT_OK;
}

static bool mgmt_exec(void *ctx, const slp_app_hdr_t *h, const slp_app_reader_t *r, uint8_t *res)
{
    ble_node_t *n = ctx;
    uint32_t now = hal_millis();
    const uint8_t *v, *vv, *vs, *vh;
    switch (h->cmd) {
    case SLP_CMD_DEV_INFO:
    case SLP_CMD_OTA_QUERY:
        *res = SLP_RESULT_OK;
        return true;
    case SLP_CMD_PHONE_ONLY: {
        /* Persist a reserved local marker in the existing binding slot.
         * No gateway or group key is provisioned, even after reboot. */
        const ble_gw_t marker = { 0 };
        if (!n->cmd_from_phone || !n->ops->persist_binding || n->link.ngw ||
            !hal_unix_time() || !h->expires_at || n->pend == BLE_PEND_RESET) {
            *res = SLP_RESULT_DENIED;
        } else if (n->app->batt_level == SLP_BATT_CRITICAL) {
            *res = SLP_RESULT_LOW_BATTERY;
        } else if (n->ops->persist_binding(n->ctx, &marker, 1) != 0) {
            *res = SLP_RESULT_BUSY;
        } else {
            ble_node_bind(n, &marker, 1, now);
            *res = SLP_RESULT_OK;
        }
        return true;
    }
    case SLP_CMD_FACTORY_RESET:
        *res = factory_reset(n, h, r, now);
        return true;
    case SLP_CMD_OTA_BEGIN: {
        if (!find_tlv(r, SLP_TLV_OTA_ID, 4, &v) || !find_tlv(r, SLP_TLV_FW_VER, 4, &vv) ||
            !find_tlv(r, SLP_TLV_OTA_SIZE, 4, &vs) || !find_tlv(r, SLP_TLV_OTA_HASH, SLP_SHA256_LEN, &vh)) {
            *res = SLP_RESULT_BAD_PARAM;
            return true;
        }
        uint32_t off;
        *res = lock_ota_begin(&n->ota, slp_le32(v), vv, slp_le32(vs), vh, n->app->batt_level, hal_unix_time(), &off);
        return true;
    }
    case SLP_CMD_OTA_APPLY: {
        uint32_t at = 0;
        if (!find_tlv(r, SLP_TLV_OTA_ID, 4, &v)) {
            *res = SLP_RESULT_BAD_PARAM;
            return true;
        }
        if (find_tlv(r, SLP_TLV_UNIX_TIME, 4, &vv)) {
            at = slp_le32(vv);
        }
        *res = lock_ota_apply(&n->ota, slp_le32(v), at, now);
        return true;
    }
    case SLP_CMD_OTA_ABORT:
        if (!find_tlv(r, SLP_TLV_OTA_ID, 4, &v)) {
            *res = SLP_RESULT_BAD_PARAM;
            return true;
        }
        *res = lock_ota_abort(&n->ota, slp_le32(v));
        return true;
    default:
        return false;
    }
}

static uint32_t ota_offset(const lock_ota_t *o)
{
    return o->next > o->nv.offset ? o->next : o->nv.offset;
}

static int put_gw(slp_app_writer_t *w, const ble_gw_t *g)
{
    uint8_t b[15];
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)(g->eui >> (8 * i));
    }
    memcpy(b + 8, g->addr, 6);
    b[14] = g->role;
    return slp_app_put(w, SLP_TLV_CFG_BLE_GW, b, sizeof(b));
}

static int mgmt_reply(void *ctx, const slp_app_hdr_t *h, uint8_t res, slp_app_writer_t *w)
{
    ble_node_t *n = ctx;
    const lock_app_t *a = n->app;
    int rc = SLP_OK;
    switch (h->cmd) {
    case SLP_CMD_PHONE_ONLY:
        if (res == SLP_RESULT_OK) rc = slp_app_put_u8(w, SLP_TLV_BIND_STATE, SLP_BIND_PHONE_ONLY);
        break;
    case SLP_CMD_DEV_INFO: {
        const char *model = n->sys && n->sys->model ? n->sys->model : "SL-LOCK";
        size_t ml = strlen(model);
        rc = slp_app_put(w, SLP_TLV_FW_VER, a->fw_ver, 4);
        if (rc == SLP_OK) rc = slp_app_put_u8(w, SLP_TLV_HW_VER, n->sys ? n->sys->hw_ver : 0);
        if (rc == SLP_OK) rc = slp_app_put(w, SLP_TLV_MODEL, model, (uint8_t)(ml > 10 ? 10 : ml));
        if (rc == SLP_OK) rc = slp_app_put_u8(w, SLP_TLV_BIND_STATE, n->link.ngw ? 1 : (a->install_mode ? 0 : SLP_BIND_PHONE_ONLY));
        if (rc == SLP_OK) rc = slp_app_put_u32(w, SLP_TLV_UPTIME_S, hal_millis() / 1000u);
        if (rc == SLP_OK) rc = slp_app_put_u8(w, SLP_TLV_RESET_CAUSE, a->reset_cause);
        if (rc == SLP_OK) rc = slp_app_put_u32(w, SLP_TLV_OTA_SIZE, lock_ota_slot_size(&n->ota));
        for (uint8_t i = 0; rc == SLP_OK && i < n->link.ngw; i++) {
            rc = put_gw(w, &n->link.gw[i]);
        }
        break;
    }
    case SLP_CMD_OTA_BEGIN:
        if (res == SLP_RESULT_OK || res == SLP_RESULT_BAD_PARAM) {
            uint32_t off = n->ota.nv.state == SLP_OTA_CONFIRMED ? n->ota.nv.size : ota_offset(&n->ota);
            if (res == SLP_RESULT_OK) rc = slp_app_put_u32(w, SLP_TLV_OTA_OFFSET, off);
            if (rc == SLP_OK) rc = slp_app_put_u8(w, SLP_TLV_OTA_STATE, n->ota.nv.state);
        }
        break;
    case SLP_CMD_OTA_APPLY:
        rc = slp_app_put_u8(w, SLP_TLV_OTA_STATE, n->ota.nv.state);
        break;
    case SLP_CMD_OTA_QUERY:
        rc = slp_app_put_u32(w, SLP_TLV_OTA_ID, n->ota.nv.ota_id);
        if (rc == SLP_OK) rc = slp_app_put_u32(w, SLP_TLV_OTA_OFFSET, ota_offset(&n->ota));
        if (rc == SLP_OK) rc = slp_app_put_u8(w, SLP_TLV_OTA_STATE, n->ota.nv.state);
        if (rc == SLP_OK) rc = slp_app_put(w, SLP_TLV_FW_VER, a->fw_ver, 4);
        break;
    default:
        break;
    }
    return rc;
}

void ble_node_set_sys(ble_node_t *n, const ble_node_sys_t *sys, void *ctx, uint32_t now)
{
    n->sys = sys;
    n->sys_ctx = ctx;
    memcpy(n->app->fw_ver, sys->fw_ver, 4);
    n->app->reset_cause = sys->reset_cause;
    lock_app_load(n->app);
    if (n->app->sys.reset_pending) {
        nlog(n, "finishing a factory reset interrupted by a restart");
        do_reset(n, n->app->sys.reset_pending, now);
    }
    lock_ota_init(&n->ota, sys->ota, ctx, sys->fw_ver, now);
}

void ble_node_init(ble_node_t *n, const ble_node_ops_t *ops, void *ctx, uint64_t eui, lock_app_t *app,
                   slp_key_handle_t k_link, slp_key_handle_t k_app, uint32_t seed, uint32_t stored_txctr)
{
    memset(n, 0, sizeof(*n));
    n->ops = ops;
    n->ctx = ctx;
    n->eui = eui;
    n->app = app;
    n->k_link = k_link;
    n->k_app = k_app;
    n->rnd = seed ? seed : 1u;
    ble_link_init(&n->link);
    lock_upq_init(&n->upq);
    slp_txctr_restore(&n->txc, stored_txctr);
    /* The end-to-end UPSEQ must also never repeat under K_app: resume above
     * the link counter bound, which is persisted and only grows. */
    n->upseq = stored_txctr;
    for (unsigned i = 0; i < SLB_MAX_GW; i++) {
        slp_replay_reset(&n->rx[i]);
        slp_replay_reset(&n->grp_rx[i]);
    }
    n->ext = (lock_app_ext_t){ .exec = mgmt_exec, .reply = mgmt_reply, .ctx = n };
    app->ext = &n->ext;
    static const uint8_t none[4] = { 0 };
    lock_ota_init(&n->ota, NULL, NULL, none, 0);
}

void ble_node_set_group_keys(ble_node_t *n, uint8_t idx, slp_key_handle_t k_grp_link,
                             slp_key_handle_t k_grp_app)
{
    if (idx < SLB_MAX_GW) {
        n->k_grp_link[idx] = k_grp_link;
        n->k_grp_app[idx] = k_grp_app;
    }
}

void ble_node_bind(ble_node_t *n, const ble_gw_t *gws, uint8_t count, uint32_t now)
{
    n->app->install_mode = count == 0;
    if (count == 1 && gws[0].role == 0 && gws[0].eui == 0) {
        ble_link_init(&n->link); /* no advertising until keypad or service wake */
        n->link.phone_only = true;
        n->link.state = BLE_LS_ADV;
        send_adv(n, now);
        return;
    }
    n->link.phone_only = false;
    for (unsigned i = 0; i < SLB_MAX_GW; i++) {
        /* A new gateway in a slot restarts its replay window. */
        if (i >= count || i >= n->link.ngw || n->link.gw[i].eui != gws[i].eui) {
            slp_replay_reset(&n->rx[i]);
            slp_replay_reset(&n->grp_rx[i]);
        }
    }
    apply(n, ble_link_bind(&n->link, gws, count, now), now);
}

static void fill_random(ble_node_t *n, uint8_t *out, size_t len, uint32_t now);

static void start_phone(ble_node_t *n, uint32_t now)
{
    memset(&n->part, 0, sizeof(n->part));
    n->phone = BLE_PH_CHALLENGED;
    n->phone_timed = false;
    n->phone_deadline = now + SLB_PHONE_TIMEOUT_MS;
    fill_random(n, n->phone_nonce, SLB_PH_NONCE_LEN, now);
    uint8_t c[SLB_PH_CHALLENGE_LEN];
    c[0] = SLB_PH_CHALLENGE;
    c[1] = SLB_PH_VERSION;
    for (int i = 0; i < 8; i++) {
        c[2 + i] = (uint8_t)(n->eui >> (8 * i));
    }
    memcpy(c + 10, n->phone_nonce, SLB_PH_NONCE_LEN);
    n->ops->phone_send(n->ctx, c, sizeof(c));
    send_adv(n, now); /* one phone at a time: stop the phone advertisement */
}

static bool is_gateway(const ble_node_t *n, const uint8_t addr[6])
{
    for (uint8_t i = 0; i < n->link.ngw; i++) {
        if (memcmp(n->link.gw[i].addr, addr, 6) == 0) {
            return true;
        }
    }
    return false;
}

static void fill_random(ble_node_t *n, uint8_t *out, size_t len, uint32_t now)
{
    for (size_t i = 0; i < len; i += 4) {
        uint32_t r = rnd(n) ^ now;
        memcpy(out + i, &r, len - i < 4 ? len - i : 4);
    }
}

ble_conn_kind_t ble_node_on_connect(ble_node_t *n, const uint8_t addr[6], uint32_t now)
{
    bool install = n->link.state == BLE_LS_UNBOUND && n->link.adv_ms != 0;
    if (install || is_gateway(n, addr)) {
        uint8_t ch[SLB_CHALLENGE_LEN];
        fill_random(n, ch, sizeof(ch), now);
        unsigned act = ble_link_on_connect(&n->link, addr, now, ch);
        if (act & BLE_ACT_DISCONNECT) {
            /* role not allowed now: refuse this connection only */
            apply(n, act & ~BLE_ACT_DISCONNECT, now);
            return BLE_CONN_REJECT;
        }
        apply(n, act | BLE_ACT_ADV, now); /* gateway part of the advertisement stops */
        return BLE_CONN_GATEWAY;
    }
    if (phone_window(n, now)) {
        start_phone(n, now);
        return BLE_CONN_PHONE;
    }
    n->link.rejected++;
    return BLE_CONN_REJECT;
}

void ble_node_install_to_phone(ble_node_t *n, uint32_t now)
{
    if (!ble_node_install_pending(n) || !n->ops->phone_send) {
        return;
    }
    /* not a gateway after all: back to install-mode advertising (the
     * connection itself stays, as the phone's) */
    n->link.disconnects--; /* not a lost link */
    apply(n, ble_link_on_disconnect(&n->link, now) & ~BLE_ACT_DISCONNECT, now);
    start_phone(n, now);
}

void ble_node_maint_window(ble_node_t *n, uint32_t now)
{
    n->field_ready = true;
    n->field_until = now + SLB_FIELD_MS;
    (void)ble_link_install_wake(&n->link, now);
    if ((int32_t)(now + SLB_MAINT_WINDOW_MS - n->phone_until) > 0) {
        n->phone_until = now + SLB_MAINT_WINDOW_MS;
    }
    send_adv(n, now);
}

void ble_node_phone_wake(ble_node_t *n, uint32_t now)
{
    bool unbound_adv = ble_link_install_wake(&n->link, now) != 0; /* install mode: fast again */
    if (!n->ops->phone_send) {
        if (unbound_adv) {
            send_adv(n, now);
        }
        return;
    }
    if (!n->field_ready || (int32_t)(n->phone_until - now) <= 0)
        n->phone_until = now + SLB_PHONE_WINDOW_MS;
    if (n->phone == BLE_PH_NONE || unbound_adv) {
        send_adv(n, now);
    }
}

static uint8_t config_binding(ble_node_t *n, const uint8_t *msg, size_t len, uint32_t now);

/* Only apply a CONFIG if the application accepted it. Report storage
 * failure in the same RESULT before sealing it for either transport. */
static void finish_binding(ble_node_t *n, const uint8_t *msg, size_t len, uint32_t now,
                           uint8_t *rsp, size_t rn)
{
    slp_app_reader_t r;
    slp_app_hdr_t h;
    const uint8_t *v;
    if (slp_app_parse(&r, rsp, rn, &h) == SLP_OK && h.cmd == SLP_RSP_RESULT &&
        find_tlv(&r, SLP_TLV_RESULT, 1, &v) && *v == SLP_RESULT_OK) {
        rsp[v - rsp] = config_binding(n, msg, len, now);
    }
}

static void ota_data(ble_node_t *n, uint8_t src, const uint8_t *body, size_t len, uint32_t now);

static bool same8(const uint8_t *a, const uint8_t *b)
{
    uint8_t d = 0;
    for (int i = 0; i < 8; i++) {
        d |= (uint8_t)(a[i] ^ b[i]);
    }
    return d == 0;
}

/* K_ph from the token's public part, checked proof (OPEN "BKO" / MAINT_AUTH "BKM"). */
static bool phone_check(ble_node_t *n, const uint8_t *d, bool maint, slp_key_handle_t *kh, bool *have)
{
    const uint8_t *pub = d + 1, *nonce_p = d + 1 + SLB_PH_PUB_LEN, *proof = nonce_p + SLB_PH_NONCE_LEN;
    uint8_t raw[16], mac[8];
    *kh = 0;
    *have = slb_phone_key(n->k_app, n->eui, pub, raw) == SLP_OK && slp_key_session_import(raw, kh) == SLP_OK;
    memset(raw, 0, sizeof(raw));
    if (!*have) {
        return false;
    }
    int rc = maint ? slb_phone_maint_proof(*kh, n->eui, pub, n->phone_nonce, nonce_p, mac)
                   : slb_phone_proof(*kh, n->eui, pub, n->phone_nonce, nonce_p, mac);
    return rc == SLP_OK && same8(mac, proof);
}

static void phone_result(ble_node_t *n, const uint8_t *d, slp_key_handle_t kh, bool have, uint8_t res)
{
    const uint8_t *nonce_p = d + 1 + SLB_PH_PUB_LEN;
    uint8_t r[SLB_PH_RESULT_LEN] = { SLB_PH_RESULT, res };
    uint8_t mac[8];
    if (have) {
        if (slb_phone_result_mac(kh, n->eui, res, n->phone_nonce, nonce_p, mac) == SLP_OK) {
            memcpy(r + 2, mac, 4);
        }
        slp_key_session_destroy(kh);
    }
    n->ops->phone_send(n->ctx, r, sizeof(r));
}

static void maint_deadline(ble_node_t *n, uint32_t now)
{
    n->maint_idle_at = now + SLB_MAINT_IDLE_MS;
    n->phone_deadline = (int32_t)(n->maint_end_at - n->maint_idle_at) < 0 ? n->maint_end_at : n->maint_idle_at;
}

static void phone_open(ble_node_t *n, const uint8_t *d)
{
    const uint8_t *pub = d + 1;
    slp_key_handle_t kh;
    bool have, ok = phone_check(n, d, false, &kh, &have);
    slp_result_t res = lock_app_ble_open(n->app, slp_le32(pub), slp_le32(pub + 4), pub[8], ok);
    if (res == SLP_RESULT_OK) {
        n->phone_opens++;
    } else {
        n->phone_denied++;
    }
    phone_result(n, d, kh, have, (uint8_t)res);
    nlog(n, ok ? "phone key checked" : "phone key: wrong proof");
}

/* MAINT_AUTH (11.5): maintenance token, no door opening. */
static void phone_maint_auth(ble_node_t *n, const uint8_t *d, uint32_t now)
{
    const uint8_t *pub = d + 1;
    uint32_t user = slp_le32(pub), valid_to = slp_le32(pub + 4), unix_now = hal_unix_time();
    uint8_t flags = pub[8];
    slp_key_handle_t kh;
    bool have, ok = phone_check(n, d, true, &kh, &have);
    uint8_t res = SLP_RESULT_OK;
    if (n->maint_block_until && (int32_t)(n->maint_block_until - now) > 0) {
        res = SLP_RESULT_DENIED; /* too many failed logins: wait */
    } else if (!ok || !(flags & SLB_TOKEN_F_MAINT) || (flags & SLP_CRED_F_FROZEN)) {
        res = SLP_RESULT_DENIED;
    } else if (unix_now != 0 && unix_now > valid_to) {
        res = SLP_RESULT_EXPIRED; /* clock not set yet (install mode): not checked */
    }
    phone_result(n, d, kh, have, res);
    if (res != SLP_RESULT_OK) {
        n->maint_denied++;
        if (!n->maint_block_until || (int32_t)(n->maint_block_until - now) <= 0) {
            n->maint_block_until = 0;
            if (++n->maint_fails >= SLB_MAINT_FAIL_LIMIT) {
                n->maint_fails = 0;
                n->maint_block_until = now + SLB_MAINT_BLOCK_MS;
                if (n->maint_block_until == 0) {
                    n->maint_block_until = 1;
                }
                nlog(n, "maintenance login: too many failures, refused for 3 min");
            }
        }
        nlog(n, "maintenance login refused");
        return;
    }
    n->maint_fails = 0;
    n->maint_logins++;
    n->phone = BLE_PH_MAINT;
    n->maint_end_at = now + SLB_MAINT_MAX_MS;
    maint_deadline(n, now);
    lock_app_maint_login(n->app, user);
    nlog(n, "maintenance session open");
}

/* TIME (11.8): the platform's clock, signed for the nonce of this very
 * connection. It cannot have been stored, so unlike TIME_SYNC it may also move
 * the clock back. One try per connection; the login follows on the same one. */
static void phone_time(ble_node_t *n, const uint8_t *d, uint32_t now)
{
    uint8_t in[3 + 4 + SLB_PH_NONCE_LEN] = { 'B', 'T', 'M' }, mac[8];
    uint8_t rsp[2] = { SLB_PH_TIME_RSP, SLP_RESULT_DENIED };
    n->phone_timed = true;
    memcpy(in + 3, d + 1, 4);
    memcpy(in + 7, n->phone_nonce, SLB_PH_NONCE_LEN);
    if (slp_app_mac(n->k_app, n->eui, in, sizeof(in), mac) == SLP_OK && same8(mac, d + 5)) {
        lock_app_time_fresh(n->app, slp_le32(d + 1));
        n->phone_deadline = now + SLB_PHONE_TIMEOUT_MS;
        rsp[1] = SLP_RESULT_OK;
    }
    n->ops->phone_send(n->ctx, rsp, sizeof(rsp));
}

/* No retransmission of an already assembled command. Only the complete
 * message goes to the normal proof / MIC and anti-replay checks. */
static void send_part(ble_node_t *n, uint32_t now)
{
    uint8_t b[20] = {SLB_PH_PART, n->part.id, n->part.used, n->part.total};
    uint8_t count = n->part.total - n->part.used;
    if (count > 16) count = 16;
    memcpy(b + 4, n->part.data + n->part.used, count);
    n->part.used += count;
    n->part.until = now + PHONE_PART_TIMEOUT_MS;
    if (n->part.used == n->part.total) n->part.id = 0;
    n->ops->phone_send(n->ctx, b, 4 + count);
}

/* RELAY_DOWN (11.5): the same downlink ciphertext a gateway would carry; the
 * reply goes back only to the phone, outside the reliable uplink queue. */
static void phone_relay(ble_node_t *n, const uint8_t *d, size_t len, uint32_t now, uint8_t tx)
{
    uint8_t msg[SLP_MAX_FRAME_LEN];
    size_t mlen = len - 1, plain;
    if (mlen == 0 || mlen > sizeof(msg)) {
        return;
    }
    memcpy(msg, d + 1, mlen);
    if (slp_app_open_down(n->k_app, n->eui, msg, mlen, &plain) != SLP_OK) {
        nlog(n, "relayed message: end-to-end MIC failed, refused");
        return;
    }
    n->relays++;
    n->cmds++;
    uint8_t rsp[1 + SLP_MAX_FRAME_LEN];
    n->cmd_from_phone = true;
    bool idle = n->pend == BLE_PEND_NONE;
    size_t rn = lock_app_handle_command(n->app, msg, plain, rsp + 1, LOCK_UPQ_MSG_MAX);
    finish_binding(n, msg, plain, now, rsp + 1, rn);
    n->cmd_from_phone = false;
    if (rn) {
        size_t sealed;
        uint32_t reserved;
        if (!take_fc(n, &reserved)) return; /* relay traffic also reserves counter space across reboot */
        n->upseq = n->upseq + 1u > n->txc.next ? n->upseq + 1u : n->txc.next;
        if (slp_app_seal_up(n->k_app, n->eui, n->upseq, rsp + 1, rn, sizeof(rsp) - 1, &sealed) == SLP_OK) {
            rsp[0] = SLB_PH_RELAY_UP;
            if (tx && sealed + 1 > 20) {
                if (idle && n->pend == BLE_PEND_RESET) {
                    /* The 25-byte reset receipt needs one NEXT. Allow its
                     * 3 s timeout plus the original 1 s notification grace.
                     * A missing pull or later commands cannot extend it. */
                    n->pend_min += PHONE_PART_TIMEOUT_MS;
                    n->pend_at = n->pend_min;
                }
                memcpy(n->part.data, rsp, sealed + 1);
                n->part.id = tx;
                n->part.sending = true;
                n->part.used = 0;
                n->part.total = (uint8_t)(sealed + 1);
                send_part(n, now);
            } else {
                n->ops->phone_send(n->ctx, rsp, sealed + 1);
            }
        }
    }
}

void ble_node_on_phone_rx(ble_node_t *n, const uint8_t *d, size_t len, uint32_t now)
{
    if (!len || len > sizeof(n->part.data) ||
        (n->phone != BLE_PH_CHALLENGED && n->phone != BLE_PH_MAINT) ||
        (int32_t)(now - n->phone_deadline) >= 0) return;
    if (n->part.id && (int32_t)(now - n->part.until) >= 0) n->part.id = 0;
    uint8_t tx = 0;
    if (d[0] == SLB_PH_NEXT) {
        if (len == 3 && n->part.id && n->part.sending && d[1] == n->part.id &&
            d[2] == n->part.used) send_part(n, now);
        return;
    }
    if (d[0] == SLB_PH_PART) {
        if (len < 5 || len > 20 || !d[1] || !d[3] || d[3] > sizeof(n->part.data) ||
            d[2] + len - 4 > d[3] || (len < 20 && d[2] + len - 4 != d[3])) return;
        if (!n->part.id) {
            if (d[2] || (d[4] != SLB_PH_OPEN && d[4] != SLB_PH_MAINT_AUTH && d[4] != SLB_PH_RELAY_DOWN)) return;
            n->part.id = d[1];
            n->part.sending = false;
            n->part.total = d[3];
            n->part.used = 0;
        }
        if (n->part.sending || n->part.id != d[1] || n->part.used != d[2] || n->part.total != d[3]) return;
        memcpy(n->part.data + n->part.used, d + 4, len - 4);
        n->part.used += (uint8_t)(len - 4);
        n->part.until = now + PHONE_PART_TIMEOUT_MS;
        if (n->part.used < n->part.total) {
            uint8_t ack[] = {SLB_PH_NEXT, n->part.id, n->part.used};
            n->ops->phone_send(n->ctx, ack, sizeof(ack));
            return;
        }
        tx = n->part.id;
        n->part.id = 0;
        d = n->part.data;
        len = n->part.total;
    } else if (n->part.id) {
        return; /* no mixing plain and segmented messages */
    }
    if (n->phone == BLE_PH_CHALLENGED && d[0] == SLB_PH_FIELD && len == 17) {
        if (!n->field_ready || (int32_t)(now - n->field_until) >= 0) return;
        n->field_ready = false;
        uint8_t mode = n->app->install_mode ? 0 : (n->link.phone_only ? SLP_BIND_PHONE_ONLY : 1);
        uint8_t input[20] = {'B','F','P',mode}, rsp[10] = {SLB_PH_FIELD_RSP,mode};
        memcpy(input + 4, d + 1, 16);
        if (slp_app_mac(n->k_app, n->eui, input, sizeof(input), rsp + 2) == SLP_OK) {
            n->ops->phone_send(n->ctx, rsp, sizeof(rsp));
            /* Several doors may have had their button pressed: the one the
             * phone picked beeps and shows green, and the installer confirms
             * that before anything is registered. */
            hal_indicate(HAL_IND_OK);
        }
        return;
    }
    if (n->phone == BLE_PH_CHALLENGED && d[0] == SLB_PH_TIME && len == SLB_PH_TIME_LEN) {
        if (!n->phone_timed) phone_time(n, d, now);
        return;
    }
    if (n->phone == BLE_PH_CHALLENGED && len == SLB_PH_OPEN_LEN &&
        (d[0] == SLB_PH_OPEN || d[0] == SLB_PH_MAINT_AUTH)) {
        n->phone = BLE_PH_DONE; /* one attempt per connection */
        n->phone_deadline = now + SLB_PHONE_LINGER_MS;
        if (d[0] == SLB_PH_OPEN) {
            phone_open(n, d);
        } else {
            phone_maint_auth(n, d, now);
        }
        flush_events(n, now);
        return;
    }
    if (n->phone != BLE_PH_MAINT) {
        return;
    }
    maint_deadline(n, now);
    if (d[0] == SLB_PH_RELAY_DOWN) {
        phone_relay(n, d, len, now, tx);
    } else if (d[0] == SLB_PH_OTA_DATA) {
        ota_data(n, LOCK_OTA_SRC_PHONE, d + 1, len - 1u, now);
    }
    flush_events(n, now);
}

void ble_node_on_phone_disconnect(ble_node_t *n, uint32_t now)
{
    n->phone = BLE_PH_NONE;
    memset(&n->part, 0, sizeof(n->part));
    send_adv(n, now);
}

void ble_node_on_disconnect(ble_node_t *n, uint32_t now)
{
    /* An uplink in flight is sent again after the reconnect instead of
     * burning its retries while nobody can hear it. */
    if (n->upq.inflight) {
        n->upq.inflight = false;
        n->upq.retry_at_ms = 0;
    }
    apply(n, ble_link_on_disconnect(&n->link, now), now);
}

static void install_group_keys(ble_node_t *n, uint8_t idx, uint64_t gw_eui, const uint8_t *kl, const uint8_t *ka)
{
    slp_key_handle_t hl, ha;
    if (n->ops->group_keys && n->ops->group_keys(n->ctx, idx, gw_eui, kl, ka, &hl, &ha) == 0) {
        ble_node_set_group_keys(n, idx, hl, ha);
        slp_replay_reset(&n->grp_rx[idx]);
    }
}

/* CONFIG with CFG_BLE_GW entries: new binding; CFG_BLE_GRP: group keys of a
 * bound gateway. Both authenticated end to end by the platform (K_app). */
static uint8_t config_binding(ble_node_t *n, const uint8_t *msg, size_t len, uint32_t now)
{
    slp_app_reader_t r;
    slp_app_hdr_t h;
    if (slp_app_parse(&r, msg, len, &h) != SLP_OK || h.cmd != SLP_CMD_CONFIG) {
        return SLP_RESULT_OK;
    }
    slp_app_reader_t r2 = r;
    ble_gw_t gws[SLB_MAX_GW];
    uint8_t cnt = 0, type, l;
    const uint8_t *v;
    while (slp_app_next(&r, &type, &v, &l) == 1) {
        if (type != SLP_TLV_CFG_BLE_GW) continue;
        if (l != 15 || cnt >= SLB_MAX_GW) return SLP_RESULT_BAD_PARAM;
        ble_gw_t *g = &gws[cnt++];
        g->eui = 0;
        for (int i = 0; i < 8; i++) {
            g->eui |= (uint64_t)v[i] << (8 * i);
        }
        memcpy(g->addr, v + 8, 6);
        g->role = v[14];
        if (!g->eui || (g->role != SLB_ROLE_PRIMARY && g->role != SLB_ROLE_BACKUP)) {
            return SLP_RESULT_BAD_PARAM; /* never accept the local phone-only marker over CONFIG */
        }
    }
    if (cnt > 0) {
        if (n->ops->persist_binding && n->ops->persist_binding(n->ctx, gws, cnt) != 0) {
            return SLP_RESULT_BUSY;
        }
        nlog(n, "gateway binding replaced by platform CONFIG");
        ble_node_bind(n, gws, cnt, now);
        for (uint8_t i = 0; i < cnt; i++) {
            install_group_keys(n, i, gws[i].eui, NULL, NULL); /* stored ones follow their gateway */
        }
    }
    /* group keys after the binding they refer to (same message or later) */
    while (slp_app_next(&r2, &type, &v, &l) == 1) {
        if (type != SLP_TLV_CFG_BLE_GRP || l != 40) {
            continue;
        }
        uint64_t ge = 0;
        for (int i = 0; i < 8; i++) {
            ge |= (uint64_t)v[i] << (8 * i);
        }
        for (uint8_t i = 0; i < n->link.ngw; i++) {
            if (n->link.gw[i].eui == ge) {
                install_group_keys(n, i, ge, v + 8, v + 24);
                nlog(n, "group keys of a bound gateway set by platform CONFIG");
            }
        }
    }
    return SLP_RESULT_OK;
}

static void on_data(ble_node_t *n, uint8_t *buf, slp_frame_t *f, int idx, uint32_t now)
{
    bool group = f->dst_mode == SLP_ADDR_SHORT;
    if (group && ((uint16_t)f->dst != SLP_SHORT_BROADCAST && (uint16_t)f->dst < SLP_GROUP_BASE)) {
        return;
    }
    slp_key_handle_t lk = group ? n->k_grp_link[idx] : n->k_link;
    if (slp_frame_open_secure(lk, peer_eui(n), buf, f) != SLP_OK) {
        n->mic_fail++;
        nlog(n, "link MIC failed: frame dropped");
        return;
    }
    if (slp_replay_check_and_update(group ? &n->grp_rx[idx] : &n->rx[idx], f->frame_counter) != SLP_OK) {
        n->replays++;
        nlog(n, "replayed frame counter: dropped");
        return;
    }
    if (f->ack_request) {
        send_frame(n, SLP_FT_ACK, false, f->seq, NULL, 0);
        n->acks_sent++;
    }
    uint8_t msg[SLP_MAX_FRAME_LEN];
    size_t mlen = f->payload_len, plain;
    memcpy(msg, f->payload, mlen);
    int rc = group ? slp_app_open_down(n->k_grp_app[idx], peer_eui(n), msg, mlen, &plain)
                   : slp_app_open_down(n->k_app, n->eui, msg, mlen, &plain);
    if (rc != SLP_OK) {
        nlog(n, "end-to-end MIC failed: not a platform command, refused");
        return;
    }
    n->cmds++;
    uint8_t rsp[LOCK_UPQ_MSG_MAX];
    n->cmd_from_phone = false;
    size_t rn = lock_app_handle_command(n->app, msg, plain, rsp, sizeof(rsp));
    if (!group) finish_binding(n, msg, plain, now, rsp, rn);
    if (rn) {
        lock_upq_push(&n->upq, rsp, rn);
    }
    flush_events(n, now);
}

/* ---- OTA data (MAC command through the gateway, opcode through a phone) ---- */

static void ota_data(ble_node_t *n, uint8_t src, const uint8_t *body, size_t len, uint32_t now)
{
    uint8_t ack[8];
    if (!lock_ota_data(&n->ota, src, body, len, now, ack + 1)) {
        return;
    }
    if (src == LOCK_OTA_SRC_PHONE) {
        ack[0] = SLB_PH_OTA_ACK;
        n->ops->phone_send(n->ctx, ack, sizeof(ack));
        return;
    }
    ack[0] = SLB_MAC_OTA_ACK;
    send_frame(n, SLP_FT_MAC_CMD, false, ++n->seq, ack, sizeof(ack));
    if (!n->ota_fast && ble_node_ready(n)) {
        n->ota_fast = true; /* listen at every connection event while the image flows */
        n->ops->conn_params(n->ctx, n->link.conn_interval_ms, 0, n->link.supervision_ms);
    }
}

void ble_node_on_rx(ble_node_t *n, const uint8_t *frame, size_t len, uint32_t now)
{
    const ble_gw_t *peer = ble_link_peer(&n->link);
    if (!peer || len > SLP_MAX_FRAME_LEN) {
        return;
    }
    int idx = n->link.cur;
    uint8_t buf[SLP_MAX_FRAME_LEN];
    memcpy(buf, frame, len);
    slp_frame_t f;
    if (slp_frame_decode(buf, len, &f) != SLP_OK || !f.security || f.pan_id != SLB_PAN) {
        return;
    }
    n->rx_frames++;
    if (f.type == SLP_FT_DATA) {
        if (ble_node_ready(n)) {
            on_data(n, buf, &f, idx, now);
        }
        return;
    }
    /* Install mode: the provisional gateway names itself in the AUTH_RSP
     * (SRC = LONG); the MIC under this lock's K_link proves the platform put
     * this lock on that gateway. */
    uint64_t peer_e = peer->eui;
    bool naming = n->link.install && peer_e == 0;
    if (naming) {
        if (f.src_mode != SLP_ADDR_LONG || f.src == 0) {
            n->mic_fail++;
            return;
        }
        peer_e = f.src;
    }
    if (f.dst_mode != SLP_ADDR_NONE || slp_frame_open_secure(n->k_link, peer_e, buf, &f) != SLP_OK) {
        n->mic_fail++;
        return;
    }
    if (slp_replay_check_and_update(&n->rx[idx], f.frame_counter) != SLP_OK) {
        n->replays++;
        return;
    }
    if (f.type == SLP_FT_ACK) {
        if (f.payload_len >= SLB_ACK_PAYLOAD_LEN) {
            lock_app_time_sync(n->app, slp_le32(f.payload));
        }
        if (lock_upq_on_ack(&n->upq, f.seq)) {
            flush_events(n, now);
        }
        return;
    }
    if (f.type != SLP_FT_MAC_CMD || f.payload_len < 1) {
        return;
    }
    switch (f.payload[0]) {
    case SLB_MAC_AUTH_RSP:
        if (f.payload_len >= SLB_AUTH_RSP_LEN && n->link.state == BLE_LS_CONNECTED &&
            memcmp(f.payload + 1, n->link.challenge, SLB_CHALLENGE_LEN) == 0) {
            lock_app_time_sync(n->app, slp_le32(f.payload + 9));
            if (naming) {
                ble_link_install_peer(&n->link, peer_e);
                nlog(n, "install mode: gateway authenticated, waiting for the binding");
            }
            apply(n, ble_link_on_auth_ok(&n->link, now), now);
        } else {
            nlog(n, "AUTH_RSP with a wrong challenge: ignored");
        }
        break;
    case SLB_MAC_RELEASE:
        apply(n, ble_link_on_release(&n->link, now), now);
        break;
    case SLB_MAC_OTA_DATA:
        if (ble_node_ready(n)) {
            ota_data(n, LOCK_OTA_SRC_GATEWAY, f.payload + 1, f.payload_len - 1u, now);
        }
        break;
    default:
        break;
    }
}

/* ---- v1.1 background work: OTA progress, restarts waiting for their result ---- */

static bool drained(const ble_node_t *n)
{
    return !n->upq.inflight && n->upq.count == 0 && n->app->evq_count == 0;
}

static void ota_service(ble_node_t *n, uint32_t now)
{
    lock_ota_t *o = &n->ota;
    uint32_t id;
    uint8_t st, why, ver[4];
    lock_ota_tick(o, now, ble_node_ready(n));
    if (o->nv.state == SLP_OTA_VERIFIED && n->pend == BLE_PEND_NONE && !lock_ota_wait_expired(o, now)) {
        const lock_app_t *a = n->app;
        bool quiet = !a->door_open && a->core.state == LOCK_ST_LOCKED && n->phone == BLE_PH_NONE &&
                     a->batt_level != SLP_BATT_CRITICAL && a->batt_level != SLP_BATT_LOW;
        if (quiet && lock_ota_due(o, hal_unix_time())) {
            lock_ota_start_apply(o); /* persists APPLYING, queues EVT_OTA(APPLYING) */
            n->pend = BLE_PEND_OTA;
            n->pend_min = now;
            n->pend_at = now + 3000u; /* the gateway's ACK for EVT_OTA, at most 3 s */
            nlog(n, "firmware update: conditions met, restarting into the new image");
        }
    }
    while (lock_ota_take_event(o, &id, &st, &why, ver)) {
        lock_app_ota_event(n->app, id, st, why, ver);
    }
    if (n->ota_fast && !lock_ota_streaming(o, now)) {
        n->ota_fast = false;
        if (ble_node_ready(n)) {
            n->ops->conn_params(n->ctx, n->link.conn_interval_ms, n->link.conn_latency, n->link.supervision_ms);
        }
    }
}

static void pend_service(ble_node_t *n, uint32_t now)
{
    if (n->pend == BLE_PEND_NONE || (int32_t)(now - n->pend_min) < 0) {
        return;
    }
    if (!drained(n) && (int32_t)(now - n->pend_at) < 0) {
        return;
    }
    uint8_t what = n->pend;
    n->pend = BLE_PEND_NONE;
    if (what == BLE_PEND_RESET) {
        do_reset(n, n->pend_scope, now);
        if (n->sys && n->sys->reboot) {
            n->sys->reboot(n->sys_ctx);
        }
    } else {
        lock_ota_reboot_into(&n->ota);
    }
}

void ble_node_tick(ble_node_t *n, uint32_t now)
{
    bool idle = !n->upq.inflight && n->upq.count == 0 && n->app->evq_count == 0;
    unsigned act = ble_link_tick(&n->link, now, idle);
    act |= ble_link_set_low_battery(&n->link, n->app->batt_level == SLP_BATT_CRITICAL, now);
    if (n->link.state == BLE_LS_ADV) {
        /* Advertise "alarm pending" so the gateway (or a passing phone)
         * learns about it even before a connection comes back. */
        bool alarm = alarm_queued(n->app);
        if (alarm != n->alarm_pending) {
            n->alarm_pending = alarm;
            act |= BLE_ACT_ADV;
        }
    }
    if (n->field_ready && (int32_t)(now - n->field_until) >= 0) {
        n->field_ready = false;
        if (n->adv_phone) act |= BLE_ACT_ADV;
    }
    if (n->adv_phone && !phone_window(n, now)) {
        act |= BLE_ACT_ADV; /* phone window over */
    }
    apply(n, act, now);
    if (n->phone != BLE_PH_NONE && (int32_t)(now - n->phone_deadline) >= 0) {
        if (n->phone == BLE_PH_CHALLENGED) {
            n->phone_timeouts++;
        }
        n->ops->phone_disconnect(n->ctx); /* reported back via ble_node_on_phone_disconnect */
    }
    ota_service(n, now);
    if (ble_node_ready(n)) {
        if ((int32_t)(now - n->hb_due_ms) >= 0) {
            heartbeat(n, SLP_HB_PERIODIC, now);
        } else {
            flush_events(n, now);
        }
    } else {
        upq_service(n, now);
    }
    pend_service(n, now);
}

uint32_t ble_node_next_wakeup(const ble_node_t *n, uint32_t now)
{
    uint32_t t = ble_link_next_deadline(&n->link, now);
    if (n->phone != BLE_PH_NONE && (int32_t)(n->phone_deadline - t) < 0) {
        t = n->phone_deadline;
    }
    if (n->field_ready && (int32_t)(n->field_until - t) < 0) t = n->field_until;
    if (n->adv_phone && n->link.state != BLE_LS_UNBOUND && (int32_t)(n->phone_until - t) < 0) {
        t = n->phone_until;
    }
    if (ble_node_ready(n)) {
        if ((int32_t)(n->hb_due_ms - t) < 0) {
            t = n->hb_due_ms;
        }
        if (n->upq.count && n->upq.retry_at_ms && (int32_t)(n->upq.retry_at_ms - t) < 0) {
            t = n->upq.retry_at_ms;
        }
    }
    if (n->pend != BLE_PEND_NONE) {
        uint32_t p = (int32_t)(now - n->pend_min) < 0 ? n->pend_min : n->pend_at;
        if ((int32_t)(p - t) < 0) {
            t = p;
        }
    }
    /* OTA: idle data stream, trial image waiting to confirm, VERIFIED
     * waiting for its moment; coarse polling is enough */
    uint32_t step = 0;
    if (n->ota_fast) {
        step = 1000u;
    } else if (n->ota.confirm_pending || n->ota.nv.state == SLP_OTA_VERIFIED) {
        step = 10000u;
    }
    if (step && (int32_t)(now + step - t) < 0) {
        t = now + step;
    }
    return (int32_t)(t - now) < 0 ? now : t;
}
