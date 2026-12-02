#include "ble_node.h"

#include <stdio.h>
#include <string.h>

#include "slp/app.h"
#include "slp/ble.h"
#include "slp/frame.h"
#include "slp/secure.h"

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

static void send_adv(ble_node_t *n)
{
    if (n->link.state != BLE_LS_ADV || n->link.adv_ms == 0) {
        n->ops->adv(n->ctx, 0, 0, NULL, 0);
        return;
    }
    uint8_t flags = ble_link_adv_flags(&n->link);
    if (n->alarm_pending) {
        flags |= SLB_ADV_F_ALARM;
    }
    uint32_t ctr;
    uint8_t data[SLB_ADV_LEN];
    if (!take_fc(n, &ctr) || slb_adv_build(n->k_link, n->eui, flags, ctr, data) != SLP_OK) {
        return;
    }
    n->adv_flags = flags;
    n->ops->adv(n->ctx, n->link.adv_ms, n->link.allow, data, sizeof(data));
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
    while (ble_node_ready(n) && lock_upq_free(&n->upq) > 0 &&
           (len = lock_app_pop_event(n->app, m, sizeof(m))) > 0) {
        lock_upq_push(&n->upq, m, len);
    }
    upq_service(n, now);
}

static void heartbeat(ble_node_t *n, slp_hb_reason_t why, uint32_t now)
{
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
        send_adv(n);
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
    for (unsigned i = 0; i < SLB_MAX_GW; i++) {
        /* A new gateway in a slot restarts its replay window. */
        if (i >= count || i >= n->link.ngw || n->link.gw[i].eui != gws[i].eui) {
            slp_replay_reset(&n->rx[i]);
            slp_replay_reset(&n->grp_rx[i]);
        }
    }
    apply(n, ble_link_bind(&n->link, gws, count, now), now);
}

void ble_node_on_connect(ble_node_t *n, const uint8_t addr[6], uint32_t now)
{
    uint8_t ch[SLB_CHALLENGE_LEN];
    for (unsigned i = 0; i < SLB_CHALLENGE_LEN; i += 4) {
        uint32_t r = rnd(n) ^ now;
        memcpy(ch + i, &r, 4);
    }
    apply(n, ble_link_on_connect(&n->link, addr, now, ch), now);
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

/* CONFIG with CFG_BLE_GW entries: new binding, authenticated end to end by
 * the platform (K_app). */
static void config_binding(ble_node_t *n, const uint8_t *msg, size_t len, uint32_t now)
{
    slp_app_reader_t r;
    slp_app_hdr_t h;
    if (slp_app_parse(&r, msg, len, &h) != SLP_OK || h.cmd != SLP_CMD_CONFIG) {
        return;
    }
    ble_gw_t gws[SLB_MAX_GW];
    uint8_t cnt = 0, type, l;
    const uint8_t *v;
    while (slp_app_next(&r, &type, &v, &l) == 1) {
        if (type != SLP_TLV_CFG_BLE_GW || l != 15 || cnt >= SLB_MAX_GW) {
            continue;
        }
        ble_gw_t *g = &gws[cnt++];
        g->eui = 0;
        for (int i = 0; i < 8; i++) {
            g->eui |= (uint64_t)v[i] << (8 * i);
        }
        memcpy(g->addr, v + 8, 6);
        g->role = v[14];
    }
    if (cnt == 0) {
        return;
    }
    if (n->ops->persist_binding) {
        n->ops->persist_binding(n->ctx, gws, cnt);
    }
    nlog(n, "gateway binding replaced by platform CONFIG");
    ble_node_bind(n, gws, cnt, now);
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
    size_t rn = lock_app_handle_command(n->app, msg, plain, rsp, sizeof(rsp));
    if (!group) {
        config_binding(n, msg, plain, now);
    }
    if (rn) {
        lock_upq_push(&n->upq, rsp, rn);
    }
    flush_events(n, now);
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
    if (f.dst_mode != SLP_ADDR_NONE || slp_frame_open_secure(n->k_link, peer->eui, buf, &f) != SLP_OK) {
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
            apply(n, ble_link_on_auth_ok(&n->link, now), now);
        } else {
            nlog(n, "AUTH_RSP with a wrong challenge: ignored");
        }
        break;
    case SLB_MAC_RELEASE:
        apply(n, ble_link_on_release(&n->link, now), now);
        break;
    default:
        break;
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
    apply(n, act, now);
    if (ble_node_ready(n)) {
        if ((int32_t)(now - n->hb_due_ms) >= 0) {
            heartbeat(n, SLP_HB_PERIODIC, now);
        } else {
            flush_events(n, now);
        }
    } else {
        upq_service(n, now);
    }
}

uint32_t ble_node_next_wakeup(const ble_node_t *n, uint32_t now)
{
    uint32_t t = ble_link_next_deadline(&n->link, now);
    if (ble_node_ready(n)) {
        if ((int32_t)(n->hb_due_ms - t) < 0) {
            t = n->hb_due_ms;
        }
        if (n->upq.count && n->upq.retry_at_ms && (int32_t)(n->upq.retry_at_ms - t) < 0) {
            t = n->upq.retry_at_ms;
        }
    }
    return (int32_t)(t - now) < 0 ? now : t;
}
