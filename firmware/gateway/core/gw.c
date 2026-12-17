/* BLE gateway engine, see gw.h. Mirrors gateway/internal/blegw/blegw.go. */
#include "gw.h"

#include <stdio.h>
#include <string.h>

#include "gw_json.h"
#include "slp/app.h"
#include "slp/ble.h"
#include "slp/ops.h"
#include "slp/frame.h"
#include "slp/secure.h"
#include "slp/security.h"

const char *const gw_up_topic[] = { "up/ack", "up/result", "up/event", "up/status", "up/link", "up/ota" };

#define NONE (-1)
#define LOG_MAX 120

static void glog(gw_t *g, const char *fmt, uint64_t eui, long v)
{
    if (!g->ops.log) return;
    char b[LOG_MAX];
    snprintf(b, sizeof(b), fmt, (unsigned long)(eui >> 32), (unsigned long)(eui & 0xFFFFFFFFu), v);
    g->ops.log(g->ops.ctx, b);
}

static int64_t unix_ms(gw_t *g) { return g->ops.unix_ms ? g->ops.unix_ms(g->ops.ctx) : 0; }
static bool clock_ok(gw_t *g) { return unix_ms(g) > 1600000000000LL; }
static bool after(uint32_t now, uint32_t t) { return (int32_t)(now - t) > 0; }

void gw_init(gw_t *g, const gw_ops_t *ops, const gw_cfg_t *cfg, uint32_t fc_start)
{
    memset(g, 0, sizeof(*g));
    g->ops = *ops;
    g->cfg = *cfg;
    if (!g->cfg.max_conns || g->cfg.max_conns > GW_MAX_CONNS) g->cfg.max_conns = GW_MAX_CONNS;
    if (!g->cfg.connect_timeout_ms) g->cfg.connect_timeout_ms = 3000;
    if (!g->cfg.auth_timeout_ms) g->cfg.auth_timeout_ms = 3000;
    if (!g->cfg.ack_timeout_ms) g->cfg.ack_timeout_ms = 1500;
    if (!g->cfg.ack_timeout_low_ms) g->cfg.ack_timeout_low_ms = 3500;
    if (!g->cfg.link_down_fail_ms) g->cfg.link_down_fail_ms = 30000;
    if (!g->cfg.max_attempts) g->cfg.max_attempts = 5;
    g->connecting = NONE;
    g->fc = fc_start;
}

int gw_find(const gw_t *g, uint64_t eui)
{
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
        if (g->locks[i].used && g->locks[i].eui == eui) return (int)i;
    }
    return NONE;
}

static const char *role_name(uint8_t r) { return r == SLB_ROLE_BACKUP ? "backup" : "primary"; }

/* ---------------- uplink JSON ---------------- */

static void pub(gw_t *g, gw_up_t k, jw_t *w)
{
    if (w->ok && g->ops.publish) g->ops.publish(g->ops.pub_ctx ? g->ops.pub_ctx : g->ops.ctx, k, w->buf, w->n);
}

static void ack(gw_t *g, uint32_t msg_id, const char *state, uint64_t lock, int attempts, const char *reason, int cells)
{
    char b[256];
    jw_t w;
    jw_init(&w, b, sizeof(b));
    jw_obj_begin(&w);
    jw_int(&w, "msg_id", msg_id);
    jw_str(&w, "state", state);
    if (lock) jw_hex64(&w, "lock_eui", lock);
    if (attempts) jw_int(&w, "attempts", attempts);
    if (reason && *reason) jw_str(&w, "reason", reason);
    if (cells) jw_int(&w, "cells", cells);
    jw_int(&w, "at_ms", unix_ms(g));
    jw_obj_end(&w);
    pub(g, GW_UP_ACK, &w);
}

static void link_msg(gw_t *g, const gw_lock_t *l, const char *state, const char *reason)
{
    char b[256];
    jw_t w;
    jw_init(&w, b, sizeof(b));
    jw_obj_begin(&w);
    jw_hex64(&w, "lock_eui", l->eui);
    jw_str(&w, "state", state);
    jw_str(&w, "role", role_name(l->role));
    if (l->rssi && !strcmp(state, "up")) jw_int(&w, "rssi", l->rssi);
    if (reason && *reason) jw_str(&w, "reason", reason);
    jw_int(&w, "at_ms", unix_ms(g));
    jw_obj_end(&w);
    pub(g, GW_UP_LINK, &w);
    if (g->ops.log) {
        char m[LOG_MAX];
        snprintf(m, sizeof(m), "lock %08lx%08lx link %s (%s, %s, rssi %d)", (unsigned long)(l->eui >> 32),
                 (unsigned long)(l->eui & 0xFFFFFFFFu), state, role_name(l->role), reason ? reason : "",
                 (int)l->rssi);
        g->ops.log(g->ops.ctx, m);
    }
}

static void uplink(gw_t *g, const gw_lock_t *l, const uint8_t *p, size_t n, bool result)
{
    char b[512];
    jw_t w;
    jw_init(&w, b, sizeof(b));
    jw_obj_begin(&w);
    jw_hex64(&w, "lock_eui", l->eui);
    jw_b64(&w, "app_payload", p, n);
    jw_int(&w, "rssi", l->rssi);
    jw_int(&w, "at_ms", unix_ms(g));
    jw_obj_end(&w);
    pub(g, result ? GW_UP_RESULT : GW_UP_EVENT, &w);
}

size_t gw_status_json(gw_t *g, bool online, char *out, size_t cap)
{
    int ready = 0, conns = 0, pending = 0, locks = 0;
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
        const gw_lock_t *l = &g->locks[i];
        if (!l->used) continue;
        locks++;
        if (l->st == GW_READY) ready++;
        if (l->st != GW_IDLE) conns++;
        if (l->inflight != NONE) pending++;
        for (int c = l->q_head; c != NONE; c = g->cmds[c].next) pending++;
    }
    jw_t w;
    jw_init(&w, out, cap);
    jw_obj_begin(&w);
    jw_str(&w, "gateway", g->cfg.id);
    jw_bool(&w, "online", online);
    jw_str(&w, "radio", "ble");
    jw_int(&w, "locks", locks);
    jw_int(&w, "online_locks", ready);
    jw_int(&w, "pending", pending);
    jw_int(&w, "connections", conns);
    jw_int(&w, "max_conns", g->cfg.max_conns);
    jw_int(&w, "at_ms", unix_ms(g));
    jw_obj_end(&w);
    return w.ok ? w.n : 0;
}

void gw_publish_status(gw_t *g, bool online)
{
    char b[320];
    size_t n = gw_status_json(g, online, b, sizeof(b));
    if (n && g->ops.publish) g->ops.publish(g->ops.pub_ctx ? g->ops.pub_ctx : g->ops.ctx, GW_UP_STATUS, b, n);
}

/* ---------------- command pool ---------------- */

static int cmd_alloc(gw_t *g)
{
    for (unsigned i = 0; i < GW_CMD_POOL; i++) {
        if (!g->cmds[i].used) {
            memset(&g->cmds[i], 0, sizeof(g->cmds[i]));
            g->cmds[i].used = true;
            g->cmds[i].next = NONE;
            g->cmds[i].job = NONE;
            return (int)i;
        }
    }
    return NONE;
}

static void cmd_free(gw_t *g, int c) { g->cmds[c].used = false; }

/* priority order (lower first), FIFO within a priority */
static void enqueue(gw_t *g, gw_lock_t *l, int c)
{
    gw_cmd_t *x = &g->cmds[c];
    x->order = ++g->order;
    int8_t *pp = &l->q_head;
    while (*pp != NONE && g->cmds[*pp].priority <= x->priority) pp = &g->cmds[*pp].next;
    x->next = *pp;
    *pp = (int8_t)c;
}

static void push_front(gw_t *g, gw_lock_t *l, int c)
{
    g->cmds[c].next = l->q_head;
    l->q_head = (int8_t)c;
}

static void group_done(gw_t *g, int c, bool acked)
{
    gw_job_t *j = &g->jobs[(int)g->cmds[c].job];
    if (j->pending) j->pending--;
    if (acked) j->acked++;
    if (j->pending == 0) {
        ack(g, j->msg_id, "delivered", 0, 0, "broadcast", j->acked);
        j->used = false;
    }
}

static void expire(gw_t *g, int c)
{
    if (g->cmds[c].job != NONE) group_done(g, c, false);
    else ack(g, g->cmds[c].msg_id, "expired", g->cmds[c].lock_eui, 0, NULL, 0);
    cmd_free(g, c);
}

static void fail(gw_t *g, int c, const char *reason)
{
    g->stats.failed++;
    if (g->cmds[c].job != NONE) group_done(g, c, false);
    else ack(g, g->cmds[c].msg_id, "failed", g->cmds[c].lock_eui, g->cmds[c].attempts, reason, 0);
    cmd_free(g, c);
}

/* ---------------- frames ---------------- */

static uint32_t next_fc(gw_t *g) { return ++g->fc; }

static int write_frame_src(gw_t *g, uint8_t idx, uint8_t type, bool ack_req, uint8_t seq, bool group, uint16_t dst,
                           const uint8_t *p, size_t n, bool name_self)
{
    slp_frame_t f;
    memset(&f, 0, sizeof(f));
    f.type = type;
    f.security = true;
    f.ack_request = ack_req;
    f.seq = seq;
    f.pan_id = SLB_PAN;
    f.dst_mode = group ? SLP_ADDR_SHORT : SLP_ADDR_NONE;
    f.dst = dst;
    /* AUTH_RSP names the gateway (install mode: the lock does not know it) */
    f.src_mode = name_self ? SLP_ADDR_LONG : SLP_ADDR_NONE;
    f.src = name_self ? g->cfg.eui : 0;
    f.frame_counter = next_fc(g);
    f.key_id = group ? SLP_KEY_GRP : SLP_KEY_LINK;
    f.payload = p;
    f.payload_len = n;
    uint8_t buf[SLP_MAX_FRAME_LEN];
    size_t len;
    if (slp_frame_encode_secure(group ? GW_KEY_GRP : GW_KEY_LINK(idx), g->cfg.eui, &f, buf, sizeof(buf), &len) != SLP_OK) {
        return -1;
    }
    return g->ops.write(g->ops.ctx, idx, g->locks[idx].eui, buf, len);
}

static int write_frame(gw_t *g, uint8_t idx, uint8_t type, bool ack_req, uint8_t seq, bool group, uint16_t dst,
                       const uint8_t *p, size_t n)
{
    return write_frame_src(g, idx, type, ack_req, seq, group, dst, p, n, false);
}

static void send_cmd(gw_t *g, uint8_t idx, int c, uint32_t now)
{
    gw_lock_t *l = &g->locks[idx];
    gw_cmd_t *x = &g->cmds[c];
    x->seq = ++g->seq;
    x->attempts++;
    bool group = x->job != NONE;
    if (group && !g->grp_key) {
        fail(g, c, "no group key");
        return;
    }
    if (write_frame(g, idx, SLP_FT_DATA, true, x->seq, group, x->group, x->payload, x->len) < 0) {
        glog(g, "write to %08lx%08lx failed (%ld)", l->eui, 0);
    }
    l->inflight = (int8_t)c;
    l->deadline = now + (l->low_batt ? g->cfg.ack_timeout_low_ms : g->cfg.ack_timeout_ms);
}

static void pump(gw_t *g, uint8_t idx, uint32_t now)
{
    gw_lock_t *l = &g->locks[idx];
    if (l->st != GW_READY || l->inflight != NONE) return;
    int64_t t = unix_ms(g);
    while (l->q_head != NONE) {
        int c = l->q_head;
        l->q_head = g->cmds[c].next;
        g->cmds[c].next = NONE;
        if (g->cmds[c].expires_ms && t > g->cmds[c].expires_ms) {
            expire(g, c);
            continue;
        }
        send_cmd(g, idx, c, now);
        return;
    }
}

/* ---------------- connections ---------------- */

static bool eligible(const gw_t *g, const gw_lock_t *l, uint32_t now)
{
    (void)g;
    if (l->st != GW_IDLE || !l->adv_seen || now - l->adv_at > 3000u || !after(now, l->retry_at) || !l->has_addr) {
        return false;
    }
    /* an unbound lock (install mode) takes whichever listed gateway comes */
    return l->role == SLB_ROLE_PRIMARY || (l->adv_flags & (SLB_ADV_F_ANY | SLB_ADV_F_UNBOUND));
}

static void try_connect(gw_t *g, uint32_t now)
{
    if (g->connecting != NONE || !clock_ok(g)) return;
    unsigned conns = 0;
    int best = NONE;
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
        gw_lock_t *l = &g->locks[i];
        if (!l->used) continue;
        if (l->st != GW_IDLE) {
            conns++;
            continue;
        }
        if (!eligible(g, l, now)) continue;
        if (best == NONE) {
            best = (int)i;
            continue;
        }
        const gw_lock_t *b = &g->locks[best];
        bool la = l->adv_flags & SLB_ADV_F_ALARM, ba = b->adv_flags & SLB_ADV_F_ALARM;
        if (la != ba) {
            if (la) best = (int)i;
        } else if (l->role != b->role) {
            if (l->role == SLB_ROLE_PRIMARY) best = (int)i;
        } else if (l->rssi != b->rssi) {
            if (l->rssi > b->rssi) best = (int)i;
        } else if (l->eui < b->eui) {
            best = (int)i;
        }
    }
    if (best == NONE || conns >= g->cfg.max_conns) return;
    gw_lock_t *l = &g->locks[best];
    if (g->ops.connect(g->ops.ctx, (uint8_t)best, l->eui, l->addr) < 0) return;
    l->st = GW_CONNECTING;
    l->since = now;
    g->connecting = (int8_t)best;
}

static void ota_link_down(gw_t *g, uint8_t idx, const char *state);
static void ota_on_ack(gw_t *g, uint8_t idx, const uint8_t *p, uint32_t now);
static void ota_tick(gw_t *g, uint8_t idx, uint32_t now);

static void on_link_lost(gw_t *g, uint8_t idx, uint8_t reason, uint32_t now)
{
    gw_lock_t *l = &g->locks[idx];
    ota_link_down(g, idx, "link_down");
    if (g->connecting == (int8_t)idx) g->connecting = NONE;
    uint8_t was = l->st;
    l->st = GW_IDLE;
    l->since = now;
    if (l->inflight != NONE) {
        int c = l->inflight;
        l->inflight = NONE;
        if (g->cmds[c].job != NONE) {
            group_done(g, c, false);
            cmd_free(g, c);
        } else {
            push_front(g, l, c); /* sent again after the reconnect, the lock de-duplicates */
        }
    }
    if (was == GW_READY) {
        char why[32];
        g->stats.disconnects++;
        l->down_ms = now;
        snprintf(why, sizeof(why), "disconnected (0x%02x)", reason);
        link_msg(g, l, "down", why);
    }
}

/* Install mode: tell the platform which unbound locks this gateway hears and
 * how well, so it can choose primary and backup. Unverified (the gateway may
 * not hold the lock's K_link): only a hint; binding still needs K_link. */
static void report_unbound(gw_t *g, uint64_t eui, int8_t rssi, uint32_t now)
{
    gw_seen_t *slot = &g->seen[0];
    for (unsigned k = 0; k < GW_UNBOUND_SEEN; k++) {
        gw_seen_t *s = &g->seen[k];
        if (s->eui == eui) {
            if (now - s->at < GW_UNBOUND_REPORT_MS) return;
            slot = s;
            break;
        }
        if (now - s->at > now - slot->at || !s->eui) slot = s; /* oldest or free */
    }
    slot->eui = eui;
    slot->at = now;
    char b[160];
    jw_t w;
    jw_init(&w, b, sizeof(b));
    jw_obj_begin(&w);
    jw_hex64(&w, "lock_eui", eui);
    jw_str(&w, "state", "unbound");
    jw_int(&w, "rssi", rssi);
    jw_int(&w, "at_ms", unix_ms(g));
    jw_obj_end(&w);
    pub(g, GW_UP_LINK, &w);
}

void gw_on_adv(gw_t *g, const uint8_t addr[7], int8_t rssi, const uint8_t *ad, size_t n, uint32_t now)
{
    slb_adv_t a;
    if (slb_adv_parse(ad, n, &a) != SLP_OK) return;
    if (a.flags & SLB_ADV_F_UNBOUND) report_unbound(g, a.eui, rssi, now);
    int i = gw_find(g, a.eui);
    if (i == NONE) return;
    gw_lock_t *l = &g->locks[i];
    if (slb_adv_verify(GW_KEY_LINK(i), &a) != SLP_OK) {
        g->stats.rejected++; /* forged: not from the lock holding K_link */
        return;
    }
    if (l->adv_seen && a.ctr < l->adv_ctr) return; /* replayed */
    l->adv_ctr = a.ctr;
    l->adv_flags = a.flags;
    l->adv_at = now;
    l->adv_seen = true;
    l->rssi = rssi;
    memcpy(l->addr, addr, 7);
    l->has_addr = true;
    try_connect(g, now);
}

void gw_on_connected(gw_t *g, uint8_t idx, int8_t rssi, uint32_t now)
{
    if (idx >= GW_MAX_LOCKS || !g->locks[idx].used) return;
    gw_lock_t *l = &g->locks[idx];
    if (g->connecting == (int8_t)idx) g->connecting = NONE;
    l->st = GW_LINKED;
    l->since = now;
    if (rssi) l->rssi = rssi;
    l->rx_valid = false; /* new connection: the lock's counter continues, but accept any above what we saw */
    g->stats.connects++;
    try_connect(g, now);
}

void gw_on_connect_failed(gw_t *g, uint8_t idx, uint32_t now)
{
    if (idx >= GW_MAX_LOCKS) return;
    gw_lock_t *l = &g->locks[idx];
    if (g->connecting == (int8_t)idx) g->connecting = NONE;
    if (l->st == GW_CONNECTING) {
        l->st = GW_IDLE;
        l->since = now;
    }
    l->retry_at = now + 1000u;
    try_connect(g, now);
}

void gw_on_disconnected(gw_t *g, uint8_t idx, uint8_t reason, uint32_t now)
{
    if (idx >= GW_MAX_LOCKS || !g->locks[idx].used) return;
    on_link_lost(g, idx, reason, now);
    try_connect(g, now);
}

void gw_on_notify(gw_t *g, uint8_t idx, const uint8_t *frame, size_t n, uint32_t now)
{
    if (idx >= GW_MAX_LOCKS || n > SLP_MAX_FRAME_LEN) return;
    gw_lock_t *l = &g->locks[idx];
    if (!l->used || (l->st != GW_LINKED && l->st != GW_READY)) return;
    uint8_t buf[SLP_MAX_FRAME_LEN];
    memcpy(buf, frame, n);
    slp_frame_t f;
    if (slp_frame_decode(buf, n, &f) != SLP_OK || !f.security || f.pan_id != SLB_PAN || f.dst_mode != SLP_ADDR_NONE
        || slp_frame_open_secure(GW_KEY_LINK(idx), l->eui, buf, &f) != SLP_OK) {
        glog(g, "frame from %08lx%08lx failed link MIC (%ld)", l->eui, 0);
        return;
    }
    if (l->rx_valid && f.frame_counter <= l->rx_last) {
        glog(g, "replayed frame from %08lx%08lx, counter %ld", l->eui, (long)f.frame_counter);
        return;
    }
    l->rx_valid = true;
    l->rx_last = f.frame_counter;
    uint32_t unix_s = (uint32_t)(unix_ms(g) / 1000);
    switch (f.type) {
    case SLP_FT_MAC_CMD:
        if (f.payload_len == 8 && f.payload[0] == SLB_MAC_OTA_ACK) {
            if (l->st == GW_READY) ota_on_ack(g, idx, f.payload, now);
            break;
        }
        if (f.payload_len >= SLB_AUTH_REQ_LEN && f.payload[0] == SLB_MAC_AUTH_REQ && l->st == GW_LINKED) {
            uint8_t rsp[SLB_AUTH_RSP_LEN] = { SLB_MAC_AUTH_RSP };
            uint8_t reason = f.payload[9], flags = f.payload[11];
            memcpy(rsp + 1, f.payload + 1, SLB_CHALLENGE_LEN);
            rsp[9] = (uint8_t)unix_s;
            rsp[10] = (uint8_t)(unix_s >> 8);
            rsp[11] = (uint8_t)(unix_s >> 16);
            rsp[12] = (uint8_t)(unix_s >> 24);
            rsp[13] = l->role;
            if (write_frame_src(g, idx, SLP_FT_MAC_CMD, false, ++g->seq, false, 0, rsp, sizeof(rsp), true) < 0) return;
            l->st = GW_READY;
            l->since = now;
            l->low_batt = (flags & SLB_ADV_F_LOW_BATT) || (l->adv_flags & SLB_ADV_F_LOW_BATT);
            g->stats.auth_ok++;
            char why[40];
            snprintf(why, sizeof(why), "%s%s%s", reason == SLB_AUTH_RECONNECT ? "reconnect" : "boot",
                     (flags & SLB_ADV_F_ALARM) ? ", alarm pending" : "",
                     (l->adv_flags & SLB_ADV_F_UNBOUND) ? ", unbound" : "");
            link_msg(g, l, "up", why);
            pump(g, idx, now);
        }
        break;
    case SLP_FT_ACK: {
        int c = l->inflight;
        if (c == NONE || f.seq != g->cmds[c].seq) return;
        l->inflight = NONE;
        g->stats.delivered++;
        if (g->cmds[c].job != NONE) group_done(g, c, true);
        else ack(g, g->cmds[c].msg_id, "delivered", g->cmds[c].lock_eui, g->cmds[c].attempts, NULL, 0);
        cmd_free(g, c);
        pump(g, idx, now);
        break;
    }
    case SLP_FT_DATA:
        if (l->st != GW_READY) return;
        if (f.ack_request) {
            uint8_t p[4] = { (uint8_t)unix_s, (uint8_t)(unix_s >> 8), (uint8_t)(unix_s >> 16), (uint8_t)(unix_s >> 24) };
            (void)write_frame(g, idx, SLP_FT_ACK, false, f.seq, false, 0, p, sizeof(p));
        }
        if (f.payload_len < SLP_UPSEQ_LEN + SLP_APP_HDR_LEN) return;
        g->stats.uplinks++;
        uplink(g, l, f.payload, f.payload_len, f.payload[SLP_UPSEQ_LEN] == SLP_RSP_RESULT);
        break;
    default:
        break;
    }
}

/* ---------------- timers ---------------- */

void gw_tick(gw_t *g, uint32_t now)
{
    int64_t t = unix_ms(g);
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
        gw_lock_t *l = &g->locks[i];
        if (!l->used) continue;
        switch (l->st) {
        case GW_CONNECTING:
            if (now - l->since > g->cfg.connect_timeout_ms) {
                (void)g->ops.disconnect(g->ops.ctx, (uint8_t)i, l->eui);
                l->st = GW_IDLE;
                l->since = now;
                l->retry_at = now + 1000u;
                if (g->connecting == (int8_t)i) g->connecting = NONE;
            }
            break;
        case GW_LINKED:
            if (now - l->since > g->cfg.auth_timeout_ms) {
                g->stats.auth_fail++;
                (void)g->ops.disconnect(g->ops.ctx, (uint8_t)i, l->eui);
                l->st = GW_IDLE;
                l->since = now;
            }
            break;
        case GW_READY:
            ota_tick(g, (uint8_t)i, now);
            if (l->inflight != NONE && after(now, l->deadline)) {
                int c = l->inflight;
                l->inflight = NONE;
                if (g->cmds[c].attempts >= g->cfg.max_attempts) {
                    fail(g, c, "no ACK after retries");
                } else {
                    g->stats.retries++;
                    if (g->cmds[c].job == NONE) {
                        ack(g, g->cmds[c].msg_id, "retrying", g->cmds[c].lock_eui, g->cmds[c].attempts, "no ACK", 0);
                    }
                    send_cmd(g, (uint8_t)i, c, now);
                    break;
                }
            }
            pump(g, (uint8_t)i, now);
            break;
        default: { /* idle: expire, and hand everything back after link_down_fail */
            int8_t *pp = &l->q_head;
            while (*pp != NONE) {
                int c = *pp;
                if (g->cmds[c].expires_ms && t > g->cmds[c].expires_ms) {
                    *pp = g->cmds[c].next;
                    expire(g, c);
                } else if (now - l->down_ms > g->cfg.link_down_fail_ms) {
                    *pp = g->cmds[c].next;
                    fail(g, c, "lock link down");
                } else {
                    pp = &g->cmds[c].next;
                }
            }
            break;
        }
        }
    }
    try_connect(g, now);
}

/* ---------------- lock list ---------------- */

static int add_or_update(gw_t *g, uint64_t eui, uint8_t role, const uint8_t key[16], uint32_t now)
{
    int i = gw_find(g, eui);
    if (i == NONE) {
        for (unsigned k = 0; k < GW_MAX_LOCKS; k++) {
            if (!g->locks[k].used) {
                i = (int)k;
                break;
            }
        }
        if (i == NONE) return NONE;
        gw_lock_t *l = &g->locks[i];
        memset(l, 0, sizeof(*l));
        l->used = true;
        l->eui = eui;
        l->q_head = l->inflight = NONE;
        l->down_ms = now; /* since boot: commands for a lock that never shows up here go back after link_down_fail */
    }
    g->locks[i].role = role;
    g->ops.key_set(g->ops.ctx, GW_KEY_LINK(i), key);
    return i;
}

int gw_add_lock(gw_t *g, uint64_t eui, uint8_t role, const uint8_t k_link[16], uint32_t now)
{
    return add_or_update(g, eui, role, k_link, now);
}

static void remove_lock(gw_t *g, int i, uint32_t now)
{
    gw_lock_t *l = &g->locks[i];
    (void)now;
    if (l->st != GW_IDLE) (void)g->ops.disconnect(g->ops.ctx, (uint8_t)i, l->eui);
    if (g->connecting == i) g->connecting = NONE;
    ota_link_down(g, (uint8_t)i, "not_bound");
    if (l->inflight != NONE) fail(g, l->inflight, "lock not bound to this gateway");
    while (l->q_head != NONE) {
        int c = l->q_head;
        l->q_head = g->cmds[c].next;
        fail(g, c, "lock not bound to this gateway");
    }
    l->used = false;
}

int gw_unwrap(slp_key_handle_t k_wrap, uint64_t gw_eui, uint64_t subject, const uint8_t *wrapped, size_t n,
              uint8_t key[16])
{
    if (n != 24) return -1;
    uint8_t nonce[SLP_NONCE_LEN], aad[12] = { 'S', 'L', 'K', 'W' }, buf[24];
    for (int i = 0; i < 8; i++) aad[4 + i] = (uint8_t)(subject >> (8 * (7 - i)));
    slp_ccm_nonce(gw_eui, (uint32_t)subject, SLP_SEC_ENC_MIC64, nonce);
    memcpy(buf, wrapped, 24);
    if (slp_ccm_decrypt(k_wrap, nonce, aad, sizeof(aad), buf, sizeof(buf), 8) != SLP_OK) return -1;
    memcpy(key, buf, 16);
    memset(buf, 0, sizeof(buf));
    return 0;
}

#define MAX_TOK   (8 + 7 * GW_MAX_LOCKS + 16)
#define BATCH_TOK (4 + 15 * GW_CMD_POOL)
#define POOL_TOK  (MAX_TOK > BATCH_TOK ? MAX_TOK : BATCH_TOK)
/* One token pool for down/gw and down/cmd (never parsed at the same time);
 * static: keeps the stack small on the MCU. */
static jtok_t tok_pool[POOL_TOK];

int gw_apply_config(gw_t *g, const char *js, size_t n, uint32_t now)
{
    jtok_t *t = tok_pool;
    int nt = jt_parse(js, n, t, POOL_TOK);
    if (nt < 1 || t[0].type != JT_OBJ) return -1;
    int r = jt_get(js, t, 0, "radio");
    if (r < 0 || !jt_eq(js, t, r, "ble")) return -1;
    uint64_t version = 0, maxc = 0;
    if (!jt_u64(js, t, jt_get(js, t, 0, "version"), 10, &version)) return -1;
    if (version <= g->cfg_version) return 0;
    if (jt_u64(js, t, jt_get(js, t, 0, "max_conns"), 10, &maxc) && maxc > 0) {
        g->cfg.max_conns = (uint8_t)(maxc > GW_MAX_CONNS ? GW_MAX_CONNS : maxc);
    }
    uint8_t wrapped[32], key[16];
    int gk = jt_get(js, t, 0, "group_key");
    if (gk >= 0) {
        int wl = b64_decode(js + t[gk].start, (size_t)(t[gk].end - t[gk].start), wrapped, sizeof(wrapped));
        if (wl == 24 && gw_unwrap(GW_KEY_WRAP, g->cfg.eui, g->cfg.eui, wrapped, 24, key) == 0) {
            g->ops.key_set(g->ops.ctx, GW_KEY_GRP, key);
            g->grp_key = true;
        }
    }
    int arr = jt_get(js, t, 0, "locks");
    if (arr < 0 || t[arr].type != JT_ARR) return -1;
    bool keep[GW_MAX_LOCKS] = { false };
    int bad = 0, j = arr + 1;
    for (unsigned k = 0; k < t[arr].size; k++, j = jt_skip(t, j)) {
        uint64_t eui;
        if (!jt_u64(js, t, jt_get(js, t, j, "lock_eui"), 16, &eui)) {
            bad++;
            continue;
        }
        int rl = jt_get(js, t, j, "role"), lk = jt_get(js, t, j, "link_key");
        if (lk < 0) {
            bad++;
            continue;
        }
        int wl = b64_decode(js + t[lk].start, (size_t)(t[lk].end - t[lk].start), wrapped, sizeof(wrapped));
        if (wl != 24 || gw_unwrap(GW_KEY_WRAP, g->cfg.eui, eui, wrapped, 24, key) != 0) {
            bad++; /* wrapped for another gateway */
            continue;
        }
        uint8_t role = (rl >= 0 && jt_eq(js, t, rl, "backup")) ? SLB_ROLE_BACKUP : SLB_ROLE_PRIMARY;
        int i = add_or_update(g, eui, role, key, now);
        if (i == NONE) {
            bad++; /* list longer than GW_MAX_LOCKS */
            continue;
        }
        keep[i] = true;
    }
    memset(key, 0, sizeof(key));
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
        if (g->locks[i].used && !keep[i]) remove_lock(g, (int)i, now);
    }
    g->cfg_version = version;
    if (bad) glog(g, "config: %08lx%08lx %ld locks skipped (key not for this gateway / list full)", 0, bad);
    return 1;
}

int gw_handle_batch(gw_t *g, const char *js, size_t n, uint32_t now)
{
    jtok_t *t = tok_pool;
    int nt = jt_parse(js, n, t, POOL_TOK);
    if (nt < 1 || t[0].type != JT_OBJ) return -1;
    int arr = jt_get(js, t, 0, "items");
    if (arr < 0 || t[arr].type != JT_ARR) return -1;
    int j = arr + 1, count = 0;
    for (unsigned k = 0; k < t[arr].size; k++, j = jt_skip(t, j)) {
        uint64_t msg_id = 0, eui = 0, group = 0, prio = 3;
        if (!jt_u64(js, t, jt_get(js, t, j, "msg_id"), 10, &msg_id)) continue;
        count++;
        (void)jt_u64(js, t, jt_get(js, t, j, "lock_eui"), 16, &eui);
        (void)jt_u64(js, t, jt_get(js, t, j, "group"), 10, &group);
        (void)jt_u64(js, t, jt_get(js, t, j, "priority"), 10, &prio);
        int64_t exp = 0;
        int e = jt_get(js, t, j, "expires_at");
        if (e >= 0 && t[e].type == JT_STR) {
            int64_t v;
            /* Go's zero time "0001-01-01T00:00:00Z" means none */
            if (rfc3339_ms(js + t[e].start, (size_t)(t[e].end - t[e].start), &v) && v > 0) exp = v;
        }
        uint8_t payload[GW_PAYLOAD_MAX];
        int p = jt_get(js, t, j, "app_payload"), pl = -1;
        if (p >= 0) pl = b64_decode(js + t[p].start, (size_t)(t[p].end - t[p].start), payload, sizeof(payload));
        if (pl <= 0) {
            ack(g, (uint32_t)msg_id, "failed", eui, 0, "bad app_payload", 0);
            continue;
        }
        if (group) {
            int jb = NONE;
            for (unsigned q = 0; q < GW_JOBS; q++) {
                if (!g->jobs[q].used) {
                    jb = (int)q;
                    break;
                }
            }
            if (jb == NONE) {
                ack(g, (uint32_t)msg_id, "failed", 0, 0, "gateway busy", 0);
                continue;
            }
            gw_job_t *job = &g->jobs[jb];
            memset(job, 0, sizeof(*job));
            job->used = true;
            job->msg_id = (uint32_t)msg_id;
            for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
                gw_lock_t *l = &g->locks[i];
                if (!l->used || l->st != GW_READY) continue;
                int c = cmd_alloc(g);
                if (c == NONE) {
                    g->stats.dropped_cmds++;
                    break;
                }
                gw_cmd_t *x = &g->cmds[c];
                x->msg_id = (uint32_t)msg_id;
                x->group = (uint16_t)group;
                x->priority = (uint8_t)prio;
                x->expires_ms = exp;
                x->len = (uint8_t)pl;
                memcpy(x->payload, payload, (size_t)pl);
                x->job = (int8_t)jb;
                job->pending++;
                enqueue(g, l, c);
            }
            char why[48];
            snprintf(why, sizeof(why), "broadcast to %u connected locks", job->pending);
            ack(g, (uint32_t)msg_id, "accepted", 0, 0, why, 0);
            if (job->pending == 0) {
                ack(g, (uint32_t)msg_id, "delivered", 0, 0, "broadcast", 0);
                job->used = false;
            }
            continue;
        }
        int i = gw_find(g, eui);
        if (i == NONE) {
            ack(g, (uint32_t)msg_id, "failed", eui, 0, "lock not bound to this gateway", 0);
            continue;
        }
        int c = cmd_alloc(g);
        if (c == NONE) {
            g->stats.dropped_cmds++;
            ack(g, (uint32_t)msg_id, "failed", eui, 0, "gateway queue full", 0);
            continue;
        }
        gw_cmd_t *x = &g->cmds[c];
        x->msg_id = (uint32_t)msg_id;
        x->lock_eui = eui;
        x->priority = (uint8_t)prio;
        x->expires_ms = exp;
        x->len = (uint8_t)pl;
        memcpy(x->payload, payload, (size_t)pl);
        ack(g, (uint32_t)msg_id, "accepted", eui, 0, g->locks[i].st == GW_READY ? NULL : "lock link down, queued", 0);
        enqueue(g, &g->locks[i], c);
    }
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
        if (g->locks[i].used) pump(g, (uint8_t)i, now);
    }
    return count;
}

/* ---------------- queries ---------------- */

int gw_ready_count(const gw_t *g)
{
    int n = 0;
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) n += g->locks[i].used && g->locks[i].st == GW_READY;
    return n;
}

bool gw_ready(const gw_t *g, uint64_t eui)
{
    int i = gw_find(g, eui);
    return i != NONE && g->locks[i].st == GW_READY;
}

int gw_release(gw_t *g, uint64_t eui)
{
    int i = gw_find(g, eui);
    if (i == NONE || g->locks[i].st != GW_READY) return -1;
    uint8_t p = SLB_MAC_RELEASE;
    return write_frame(g, (uint8_t)i, SLP_FT_MAC_CMD, false, ++g->seq, false, 0, &p, 1);
}

/* ---------------- OTA relay (mirrors gateway/internal/blegw/ota.go) ---------------- */

static gw_ota_t *ota_of(gw_t *g, uint8_t idx)
{
    for (unsigned k = 0; k < GW_OTA_SESSIONS; k++) {
        if (g->ota[k].used && g->ota[k].lock == (int8_t)idx) return &g->ota[k];
    }
    return NULL;
}

static void ota_progress(gw_t *g, uint64_t lock, uint32_t id, uint32_t next, const char *state, const char *reason)
{
    char b[200];
    jw_t w;
    jw_init(&w, b, sizeof(b));
    jw_obj_begin(&w);
    jw_hex64(&w, "lock_eui", lock);
    jw_int(&w, "ota_id", id);
    jw_int(&w, "next_offset", next);
    jw_str(&w, "state", state);
    if (reason && *reason) jw_str(&w, "reason", reason);
    jw_int(&w, "at_ms", unix_ms(g));
    jw_obj_end(&w);
    pub(g, GW_UP_OTA, &w);
}

static void ota_end(gw_t *g, gw_ota_t *x, uint32_t next, const char *state, const char *reason)
{
    ota_progress(g, g->locks[x->lock].eui, x->id, next, state, reason);
    x->used = false;
}

static void ota_pump(gw_t *g, uint8_t idx, gw_ota_t *x, uint32_t now)
{
    uint32_t end = x->base + x->len;
    for (int k = 0; k < 4 && x->sent < end && x->sent - x->acked < SLB_OTA_WINDOW; k++) {
        uint32_t off = x->sent - x->base, n = x->len - off;
        if (n > GW_OTA_CHUNK) n = GW_OTA_CHUNK;
        uint8_t p[7 + GW_OTA_CHUNK] = { SLB_MAC_OTA_DATA, (uint8_t)x->id, (uint8_t)(x->id >> 8), (uint8_t)x->sent,
                                        (uint8_t)(x->sent >> 8), (uint8_t)(x->sent >> 16), (uint8_t)(x->sent >> 24) };
        memcpy(p + 7, x->data + off, n);
        if (write_frame(g, idx, SLP_FT_MAC_CMD, false, ++g->seq, false, 0, p, 7 + n) < 0) break;
        x->sent += n;
        x->deadline = now + GW_OTA_ACK_TIMEOUT_MS;
    }
}

int gw_handle_ota(gw_t *g, const char *js, size_t n, uint32_t now)
{
    jtok_t *t = tok_pool;
    int nt = jt_parse(js, n, t, POOL_TOK);
    if (nt < 1 || t[0].type != JT_OBJ) return -1;
    uint64_t lock, id, off, size;
    int d = jt_get(js, t, 0, "data");
    if (!jt_u64(js, t, jt_get(js, t, 0, "lock_eui"), 16, &lock) || !jt_u64(js, t, jt_get(js, t, 0, "ota_id"), 10, &id)
        || !jt_u64(js, t, jt_get(js, t, 0, "offset"), 10, &off) || !jt_u64(js, t, jt_get(js, t, 0, "size"), 10, &size)
        || d < 0) {
        return -1;
    }
    int i = gw_find(g, lock);
    if (i == NONE) {
        ota_progress(g, lock, (uint32_t)id, (uint32_t)off, "not_bound", "");
        return 0;
    }
    if (g->locks[i].st != GW_READY) {
        ota_progress(g, lock, (uint32_t)id, (uint32_t)off, "link_down", "lock not connected");
        return 0;
    }
    gw_ota_t *x = ota_of(g, (uint8_t)i);
    for (unsigned k = 0; !x && k < GW_OTA_SESSIONS; k++) {
        if (!g->ota[k].used) x = &g->ota[k];
    }
    if (!x) {
        ota_progress(g, lock, (uint32_t)id, (uint32_t)off, "busy", "gateway already relaying OTA to other locks");
        return 0;
    }
    int len = b64_decode(js + t[d].start, (size_t)(t[d].end - t[d].start), x->data, sizeof(x->data));
    if (len <= 0 || off + (uint64_t)len > size) {
        x->used = false;
        ota_progress(g, lock, (uint32_t)id, (uint32_t)off, "failed", "bad block");
        return -1;
    }
    x->used = true;
    x->lock = (int8_t)i;
    x->id = (uint32_t)id;
    x->base = x->acked = x->sent = (uint32_t)off;
    x->size = (uint32_t)size;
    x->len = (uint16_t)len;
    x->retries = 0;
    ota_pump(g, (uint8_t)i, x, now);
    return 1;
}

static void ota_on_ack(gw_t *g, uint8_t idx, const uint8_t *p, uint32_t now)
{
    gw_ota_t *x = ota_of(g, idx);
    if (!x || (uint16_t)(p[1] | p[2] << 8) != (uint16_t)x->id) return;
    uint32_t next = slp_le32(p + 3), end = x->base + x->len;
    switch (p[7]) {
    case SLB_OTA_ACK_STALE: ota_end(g, x, next, "stale", "lock has no such OTA session"); return;
    case SLB_OTA_ACK_FLASH: ota_end(g, x, next, "failed", "lock flash write failed"); return;
    case SLB_OTA_ACK_DONE: ota_end(g, x, next, "done", ""); return;
    default: break;
    }
    if (next < x->base || next > end) {
        ota_end(g, x, next, "need", "lock expects another block");
        return;
    }
    x->acked = next;
    x->retries = 0;
    if (p[7] == SLB_OTA_ACK_GAP || x->sent < x->acked) x->sent = x->acked;
    if (x->acked >= end) {
        ota_end(g, x, x->acked, "need", "");
        return;
    }
    ota_pump(g, idx, x, now);
}

static void ota_tick(gw_t *g, uint8_t idx, uint32_t now)
{
    gw_ota_t *x = ota_of(g, idx);
    if (!x) return;
    if (x->sent > x->acked && after(now, x->deadline)) {
        if (++x->retries > GW_OTA_RETRIES) {
            ota_end(g, x, x->acked, "failed", "no OTA_ACK after retries");
            return;
        }
        x->sent = x->acked;
    }
    ota_pump(g, idx, x, now);
}

static void ota_link_down(gw_t *g, uint8_t idx, const char *state)
{
    gw_ota_t *x = ota_of(g, idx);
    if (x) ota_end(g, x, x->acked, state, "lock disconnected");
}
