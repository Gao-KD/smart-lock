/*
 * blesim: the BLE edition on a PC. Hundreds of virtual locks run the real
 * firmware logic (lock_app + the BLE node: firmware/lock/ble) over a
 * simulated BLE air, and each gateway host (gateway/cmd/blegw) reaches the
 * air over UDP as if it were its BLE controller (wire format:
 * common/slpgo/simnet/blesim.go).
 *
 * Air model (docs/ble/protocol.md, section 9):
 *   - a lock is in range of its primary and its backup gateway (RSSI about
 *     -62 / -78 dBm), and of nobody else;
 *   - an advertising lock is heard by both at its advertising interval; the
 *     lock's filter accept list (allow mask) decides who may connect;
 *   - while a lock is shadowed (ctrl "block") or its gateway is down (ctrl
 *     "gw <n> off", or no HELLO for 3 s), frames are lost and after the
 *     supervision timeout both sides see a disconnect;
 *   - "peak": a burst of students opening their doors at once.
 *
 *   blesim --building 1 --floors 4 --rooms 40 --locks-per-gw 20 --port 9300 --ctrl 9400
 *
 * Control (UDP text on --ctrl, one command per datagram, text reply):
 *   stats | state <room> | card <room> | block <room> <s> | gw <n> on|off
 *   peak <seconds> <percent>
 */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE /* macOS: keep BSD extensions (MSG_DONTWAIT) visible */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "ble_node.h"
#include "hal_sim.h"
#include "lock_app.h"
#include "sim_net.h"
#include "slp/ble.h"
#include "slp/crypto_host.h"

#define MAX_GW    64
#define MAX_LOCKS 3900
#define AIRQ      6     /* frames in flight per direction per link */
#define AIR_MAX   200   /* largest GATT value we carry (ATT MTU 247) */
#define H_LINK(i)     ((slp_key_handle_t)(2 * (i)))
#define H_APP(i)      ((slp_key_handle_t)(2 * (i) + 1))
#define H_GRP_LINK(g) ((slp_key_handle_t)(8000 + 2 * (g)))
#define H_GRP_APP(g)  ((slp_key_handle_t)(8001 + 2 * (g)))

/* wire format: common/slpgo/simnet/blesim.go */
enum {
    BLE_HELLO = 0x11, BLE_CONNECT = 0x12, BLE_DISCONNECT = 0x13, BLE_WRITE = 0x14,
    BLE_ADV = 0x91, BLE_CONNECTED = 0x92, BLE_CONNECT_FAILED = 0x93, BLE_DISCONNECTED = 0x94, BLE_NOTIFY = 0x95
};

typedef struct {
    int                fd;
    int                port;
    uint64_t           eui;
    struct sockaddr_in peer;
    bool               have_peer;
    uint32_t           hello_ms;
    bool               off; /* ctrl: power cut */
} gw_t;

/* A frame waiting for its connection event. */
typedef struct {
    uint32_t due;
    uint8_t  len;
    uint8_t  d[AIR_MAX];
} airq_t;

typedef struct {
    airq_t  q[AIRQ];
    uint8_t n;
} airfifo_t;

typedef struct {
    uint64_t       eui;
    int            floor, room;
    int            gw[SLB_MAX_GW]; /* gateway index (0-based) per binding slot, -1 none */
    int8_t         rssi[SLB_MAX_GW];
    hal_sim_lock_t hw;
    lock_app_t     app;
    ble_node_t     node;
    /* BLE controller state */
    int            conn;          /* binding slot of the connected gateway, -1 */
    uint32_t       lost_ms;       /* link silent since (0 = fine) */
    uint16_t       adv_ms;
    uint8_t        adv_allow;
    uint8_t        adv[SLB_ADV_LEN];
    uint32_t       next_adv_ms;
    uint32_t       blocked_until;
    bool           want_disc;     /* node asked to disconnect */
    uint32_t       peak_at_ms;    /* scheduled door opening */
    /* connection-event timing: the gateway (central) has an event every
     * ci_ms; the lock (peripheral) skips up to `lat` of them while idle, so a
     * gateway write waits for the lock's next wake-up, up to (lat+1)*ci_ms */
    uint32_t       anchor_ms;
    uint32_t       awake_until;   /* lock listens on every event until then */
    uint16_t       ci_ms, lat;
    airfifo_t      dn, up;
    /* a phone at the door (ctrl "phone") */
    bool           ph_conn, ph_drop;
    uint8_t        ph_rx[32];
    size_t         ph_rx_len;
    lock_state_t   last_state;
} vlock_t;

static vlock_t *locks;
static int nlocks;
static gw_t gws[MAX_GW];
static int ngw;
static int building = 1, floors = 4, rooms = 40, per_gw = 20;
static int base_port = 9300, ctrl_port = 9400, hb_s = 30;
static const char *bind_host = "127.0.0.1";
static int ctrl_fd;
static uint32_t peak_until;
static unsigned long st_adv, st_conn, st_disc, st_notify, st_write, st_opens, st_takeover;

static uint32_t now_ms(void) { return hal_sim_now_ms(); }

static void vlog(const vlock_t *lk, const char *fmt, ...)
{
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    printf("[%8.3f] %d%02d: %s\n", now_ms() / 1000.0, lk->floor, lk->room, msg);
    fflush(stdout);
}

static bool gw_alive(int g)
{
    return g >= 0 && gws[g].have_peer && !gws[g].off && now_ms() - gws[g].hello_ms < 3000;
}

static void gw_send(int g, uint8_t typ, uint64_t eui, const uint8_t *body, size_t n)
{
    if (!gw_alive(g)) {
        return;
    }
    uint8_t buf[512];
    buf[0] = typ;
    for (int i = 0; i < 8; i++) buf[1 + i] = (uint8_t)(eui >> (8 * i));
    if (n) memcpy(buf + 9, body, n);
    sendto(gws[g].fd, buf, 9 + n, 0, (struct sockaddr *)&gws[g].peer, sizeof(gws[g].peer));
}

static bool shadowed(const vlock_t *lk) { return (int32_t)(lk->blocked_until - now_ms()) > 0; }

/* ---- node ops: this lock's BLE stack ---- */

/* First connection event at or after t, events every `step` ms from the anchor. */
static uint32_t next_event(const vlock_t *lk, uint32_t t, uint32_t step)
{
    if (!step) return t;
    uint32_t d = t - lk->anchor_ms;
    return lk->anchor_ms + (d + step - 1) / step * step;
}

static void air_push(airfifo_t *f, uint32_t due, const uint8_t *d, size_t n)
{
    if (f->n == AIRQ || n > AIR_MAX) return; /* controller buffer full: dropped, the sender retries */
    if (f->n && (int32_t)(f->q[f->n - 1].due - due) > 0) due = f->q[f->n - 1].due; /* in order */
    airq_t *e = &f->q[f->n++];
    e->due = due;
    e->len = (uint8_t)n;
    memcpy(e->d, d, n);
}

static bool air_pop(airfifo_t *f, uint32_t now, airq_t *out)
{
    if (!f->n || (int32_t)(now - f->q[0].due) < 0) return false;
    *out = f->q[0];
    memmove(f->q, f->q + 1, (size_t)(--f->n) * sizeof(airq_t));
    return true;
}

static void op_send(void *ctx, const uint8_t *f, size_t n)
{
    vlock_t *lk = ctx;
    if (lk->conn < 0 || shadowed(lk) || !gw_alive(lk->gw[lk->conn])) {
        return; /* lost on air; the link layer would retry until supervision timeout */
    }
    uint32_t t = now_ms();
    air_push(&lk->up, next_event(lk, t, lk->ci_ms), f, n);
    lk->awake_until = t + lk->ci_ms * (lk->lat + 1u); /* it has traffic: stays awake */
}

static void op_adv(void *ctx, uint16_t ms, uint8_t allow, const uint8_t *d, size_t n)
{
    vlock_t *lk = ctx;
    lk->adv_ms = ms;
    lk->adv_allow = allow;
    if (d && n == SLB_ADV_LEN) memcpy(lk->adv, d, n);
    lk->next_adv_ms = now_ms() + (uint32_t)(rand() % (ms ? ms : 1));
}

static void op_disconnect(void *ctx) { ((vlock_t *)ctx)->want_disc = true; }

static void op_params(void *ctx, uint16_t i, uint16_t lat, uint16_t to)
{
    vlock_t *lk = ctx;
    (void)to; /* the air model uses the supervision constant */
    lk->ci_ms = i ? i : SLB_CONN_INTERVAL_MS;
    lk->lat = lat;
}

static void op_log(void *ctx, const char *m) { vlog(ctx, "%s", m); }

static void op_phone_send(void *ctx, const uint8_t *d, size_t n)
{
    vlock_t *lk = ctx;
    if (n <= sizeof(lk->ph_rx)) {
        memcpy(lk->ph_rx, d, n);
        lk->ph_rx_len = n;
    }
}

static void op_phone_disconnect(void *ctx) { ((vlock_t *)ctx)->ph_drop = true; }

static void reply(const struct sockaddr_in *to, const char *s);
static void phone_at_door(vlock_t *lk, const char *mode, const struct sockaddr_in *from);

static const ble_node_ops_t ops = { .send = op_send, .adv = op_adv, .disconnect = op_disconnect,
                                    .conn_params = op_params, .log = op_log,
                                    .phone_send = op_phone_send, .phone_disconnect = op_phone_disconnect };

static void addr_of(int g, uint8_t out[6])
{
    for (int i = 0; i < 6; i++) out[i] = (uint8_t)(gws[g].eui >> (8 * i));
}

static void drop_link(vlock_t *lk, uint8_t reason, const char *why)
{
    if (lk->conn < 0) return;
    int g = lk->gw[lk->conn];
    st_disc++;
    vlog(lk, "蓝牙连接断开 (%s, 网关 gw-%d-%d)", why, building, g + 1);
    lk->conn = -1;
    lk->lost_ms = 0;
    lk->want_disc = false;
    lk->dn.n = lk->up.n = 0;
    uint8_t r = reason;
    gw_send(g, BLE_DISCONNECTED, lk->eui, &r, 1);
    hal_sim_cur = &lk->hw;
    ble_node_on_disconnect(&lk->node, now_ms());
}

/* ---- gateway messages ---- */

static vlock_t *by_eui(uint64_t eui)
{
    int b = (int)(eui >> 16 & 0xFF), f = (int)(eui >> 8 & 0xFF), r = (int)(eui & 0xFF);
    if (eui >> 56 != 0x5A || b != building || f < 1 || f > floors || r < 1 || r > rooms) return NULL;
    return &locks[(f - 1) * rooms + (r - 1)];
}

static int slot_of(const vlock_t *lk, int g)
{
    for (int s = 0; s < (int)SLB_MAX_GW; s++) {
        if (lk->gw[s] == g) return s;
    }
    return -1;
}

static void on_connect(int g, vlock_t *lk)
{
    int s = slot_of(lk, g);
    uint8_t role = s >= 0 ? lk->node.link.gw[s].role : 0;
    /* Only an advertising lock can be connected, and its controller
     * ignores CONNECT_IND from addresses not on the accept list now. */
    if (s < 0 || lk->conn >= 0 || lk->adv_ms == 0 || shadowed(lk) || !(lk->adv_allow & role)) {
        gw_send(g, BLE_CONNECT_FAILED, lk->eui, NULL, 0);
        return;
    }
    lk->conn = s;
    lk->lost_ms = 0;
    lk->adv_ms = 0;
    lk->anchor_ms = now_ms();
    lk->ci_ms = SLB_CONN_INTERVAL_MS;
    lk->lat = 0; /* until the lock asks for latency once it is ready */
    lk->awake_until = lk->anchor_ms;
    lk->dn.n = lk->up.n = 0;
    st_conn++;
    if (role == SLB_ROLE_BACKUP) {
        st_takeover++;
        vlog(lk, "主网关不可用，备用网关 gw-%d-%d 接管连接", building, g + 1);
    }
    int8_t rssi = lk->rssi[s];
    gw_send(g, BLE_CONNECTED, lk->eui, (const uint8_t *)&rssi, 1);
    uint8_t addr[6];
    addr_of(g, addr);
    hal_sim_cur = &lk->hw;
    ble_node_on_connect(&lk->node, addr, now_ms());
}

static void on_gw_msg(int g, const uint8_t *m, size_t n, const struct sockaddr_in *from)
{
    if (n < 9) return;
    uint64_t eui = 0;
    for (int i = 0; i < 8; i++) eui |= (uint64_t)m[1 + i] << (8 * i);
    if (m[0] == BLE_HELLO) {
        if (!gws[g].have_peer) printf("gateway gw-%d-%d connected on UDP %d\n", building, g + 1, gws[g].port);
        gws[g].peer = *from;
        gws[g].have_peer = true;
        gws[g].hello_ms = now_ms();
        return;
    }
    if (gws[g].off) return;
    vlock_t *lk = by_eui(eui);
    if (!lk) return;
    switch (m[0]) {
    case BLE_CONNECT:
        on_connect(g, lk);
        break;
    case BLE_DISCONNECT:
        if (lk->conn >= 0 && lk->gw[lk->conn] == g) drop_link(lk, 0x16, "网关断开");
        break;
    case BLE_WRITE:
        if (lk->conn >= 0 && lk->gw[lk->conn] == g && !shadowed(lk)) {
            uint32_t t = now_ms();
            bool awake = (int32_t)(lk->awake_until - t) > 0;
            uint32_t step = awake ? lk->ci_ms : lk->ci_ms * (lk->lat + 1u);
            air_push(&lk->dn, next_event(lk, t, step), m + 9, n - 9);
        }
        break;
    default:
        break;
    }
}

/* ---- control ---- */

static vlock_t *find_room(const char *s)
{
    int n = atoi(s);
    int f = n / 100, r = n % 100;
    if (f < 1 || f > floors || r < 1 || r > rooms) return NULL;
    return &locks[(f - 1) * rooms + (r - 1)];
}

static void room_card(const vlock_t *lk, uint8_t uid[4])
{
    /* console.RoomCardUID */
    uid[0] = (uint8_t)(0xC0 | (building & 0x0F));
    uid[1] = (uint8_t)(building >> 4);
    uid[2] = (uint8_t)lk->floor;
    uid[3] = (uint8_t)lk->room;
}

static void open_door(vlock_t *lk)
{
    uint8_t uid[4];
    room_card(lk, uid);
    hal_sim_cur = &lk->hw;
    slp_result_t r = lock_app_access(&lk->app, SLP_CRED_CARD_UID, uid, 4);
    st_opens++;
    vlog(lk, "刷卡开门 (本地校验，不经过网关): %s%s", r == SLP_RESULT_OK ? "通过" : "拒绝",
         ble_node_ready(&lk->node) ? "" : "，蓝牙未连接，记录暂存锁内");
    ble_node_tick(&lk->node, now_ms());
}

static void reply(const struct sockaddr_in *to, const char *s)
{
    sendto(ctrl_fd, s, strlen(s), 0, (const struct sockaddr *)to, sizeof(*to));
}

static void on_ctrl(char *line, const struct sockaddr_in *from)
{
    char out[1024];
    char *cmd = strtok(line, " \r\n");
    char *a1 = strtok(NULL, " \r\n");
    char *a2 = strtok(NULL, " \r\n");
    char *a3 = strtok(NULL, " \r\n");
    (void)a3;
    if (!cmd) return;
    if (!strcmp(cmd, "stats")) {
        int ready = 0, adv = 0, backup = 0, queued = 0;
        unsigned long ph_ok = 0, ph_no = 0;
        for (int k = 0; k < nlocks; k++) {
            vlock_t *lk = &locks[k];
            ph_ok += lk->node.phone_opens;
            ph_no += lk->node.phone_denied;
            if (ble_node_ready(&lk->node)) {
                ready++;
                if (lk->node.link.gw[lk->node.link.cur].role == SLB_ROLE_BACKUP) backup++;
            } else if (lk->adv_ms) {
                adv++;
            }
            queued += lk->app.evq_count + lk->node.upq.count;
        }
        snprintf(out, sizeof(out),
                 "{\"locks\":%d,\"gateways\":%d,\"ready\":%d,\"on_backup\":%d,\"advertising\":%d,\"queued_records\":%d,"
                 "\"connects\":%lu,\"disconnects\":%lu,\"takeovers\":%lu,\"door_opens\":%lu,\"notifies\":%lu,\"writes\":%lu,\"advs\":%lu,"
                 "\"phone_opens\":%lu,\"phone_denied\":%lu}",
                 nlocks, ngw, ready, backup, adv, queued, st_conn, st_disc, st_takeover, st_opens, st_notify, st_write, st_adv,
                 ph_ok, ph_no);
        reply(from, out);
        return;
    }
    if (!strcmp(cmd, "gw") && a1 && a2) {
        int g = atoi(a1) - 1;
        if (g < 0 || g >= ngw) { reply(from, "ERR gateway"); return; }
        bool was_off = gws[g].off;
        gws[g].off = !strcmp(a2, "off");
        if (was_off && !gws[g].off) {
            /* the gateway rebooted: its controller starts with no links, so
             * tell it about every link that died while it was dark */
            for (int k = 0; k < nlocks; k++) {
                vlock_t *lk = &locks[k];
                if (slot_of(lk, g) >= 0 && (lk->conn < 0 || lk->gw[lk->conn] != g)) {
                    uint8_t r = 0x08;
                    gw_send(g, BLE_DISCONNECTED, lk->eui, &r, 1);
                }
            }
        }
        printf("gateway gw-%d-%d %s\n", building, g + 1, gws[g].off ? "断电" : "恢复供电");
        fflush(stdout);
        reply(from, "OK");
        return;
    }
    if (!strcmp(cmd, "peak") && a1) {
        uint32_t span = (uint32_t)atoi(a1) * 1000u;
        int pct = a2 ? atoi(a2) : 100;
        int n = 0;
        for (int k = 0; k < nlocks; k++) {
            if (rand() % 100 < pct) {
                locks[k].peak_at_ms = now_ms() + 1u + (uint32_t)(rand() % (span ? span : 1));
                n++;
            }
        }
        peak_until = now_ms() + span + 1000u;
        snprintf(out, sizeof(out), "OK %d doors will open within %u s", n, span / 1000u);
        reply(from, out);
        return;
    }
    vlock_t *lk = a1 ? find_room(a1) : NULL;
    if (!lk) { reply(from, "ERR room"); return; }
    if (!strcmp(cmd, "state")) {
        const ble_gw_t *p = ble_link_peer(&lk->node.link);
        snprintf(out, sizeof(out),
                 "{\"room\":\"%d%02d\",\"link\":%d,\"ready\":%s,\"gateway\":\"%s%d\",\"role\":%d,\"adv_ms\":%u,\"lock_state\":%d,"
                 "\"queued\":%d,\"disconnects\":%u,\"takeovers\":%u}",
                 lk->floor, lk->room, lk->node.link.state, ble_node_ready(&lk->node) ? "true" : "false",
                 p ? "gw-1-" : "", p ? (int)(p->eui & 0xFF) : 0, p ? p->role : 0, lk->adv_ms, lk->app.core.state,
                 lk->app.evq_count + lk->node.upq.count, lk->node.link.disconnects, lk->node.link.backup_takeovers);
        reply(from, out);
    } else if (!strcmp(cmd, "card")) {
        open_door(lk);
        reply(from, "OK");
    } else if (!strcmp(cmd, "phone")) {
        phone_at_door(lk, a2, from);
    } else if (!strcmp(cmd, "block") && a2) {
        lk->blocked_until = now_ms() + (uint32_t)atoi(a2) * 1000u;
        vlog(lk, "信号被遮挡 %s 秒", a2);
        reply(from, "OK");
    } else {
        reply(from, "ERR command");
    }
}

/* A student's phone at the door: touch the keypad (phone window), connect
 * as a second central, answer the CHALLENGE with a token issued for this
 * room ("phone <room> [ok|expired|wrong|admin]"). The phone gets K_ph the way
 * the platform would derive it. */
static void phone_at_door(vlock_t *lk, const char *mode, const struct sockaddr_in *from)
{
    char out[256];
    uint32_t t = now_ms();
    hal_sim_cur = &lk->hw;
    ble_node_phone_wake(&lk->node, t);
    if (shadowed(lk) || lk->ph_conn || !(lk->adv_allow & SLB_ALLOW_PHONE)) {
        reply(from, "ERR lock not phone-connectable");
        return;
    }
    static const uint8_t paddr[6] = { 0x01, 0x45, 0x4E, 0x4F, 0x48, 0x50 };
    lk->ph_rx_len = 0;
    if (ble_node_on_connect(&lk->node, paddr, t) != BLE_CONN_PHONE || lk->ph_rx_len != SLB_PH_CHALLENGE_LEN) {
        reply(from, "ERR phone refused");
        return;
    }
    lk->ph_conn = true;
    uint8_t ch[SLB_PH_CHALLENGE_LEN];
    memcpy(ch, lk->ph_rx, sizeof(ch));
    bool expired = mode && !strcmp(mode, "expired"), wrong = mode && !strcmp(mode, "wrong");
    uint32_t user = 100000u + (uint32_t)(lk->floor * 100 + lk->room);
    uint32_t valid_to = hal_unix_time() + (expired ? (uint32_t)-60 : 3600u);
    uint8_t pub[SLB_PH_PUB_LEN], raw[16], np[SLB_PH_NONCE_LEN], open[SLB_PH_OPEN_LEN], mac[8];
    for (int i = 0; i < 4; i++) {
        pub[i] = (uint8_t)(user >> (8 * i));
        pub[4 + i] = (uint8_t)(valid_to >> (8 * i));
    }
    pub[8] = mode && !strcmp(mode, "admin") ? SLP_CRED_F_ADMIN : 0;
    for (int i = 0; i < (int)SLB_PH_NONCE_LEN; i++) np[i] = (uint8_t)rand();
    slp_key_handle_t kh;
    slb_phone_key(lk->hw.app_key, lk->eui, pub, raw);
    if (wrong) raw[0] ^= 1;
    if (slp_key_session_import(raw, &kh) != SLP_OK) {
        reply(from, "ERR no session key slot");
        return;
    }
    open[0] = SLB_PH_OPEN;
    memcpy(open + 1, pub, SLB_PH_PUB_LEN);
    memcpy(open + 1 + SLB_PH_PUB_LEN, np, SLB_PH_NONCE_LEN);
    slb_phone_proof(kh, lk->eui, pub, ch + 10, np, open + 1 + SLB_PH_PUB_LEN + SLB_PH_NONCE_LEN);
    lk->ph_rx_len = 0;
    ble_node_on_phone_rx(&lk->node, open, sizeof(open), now_ms());
    bool got = lk->ph_rx_len == SLB_PH_RESULT_LEN;
    bool mac_ok = got && slb_phone_result_mac(kh, lk->eui, lk->ph_rx[1], ch + 10, np, mac) == SLP_OK &&
                  memcmp(mac, lk->ph_rx + 2, 4) == 0;
    slp_key_session_destroy(kh);
    vlog(lk, "手机蓝牙钥匙: 结果 %d%s", got ? lk->ph_rx[1] : -1, mac_ok ? "" : " (回执校验失败)");
    snprintf(out, sizeof(out), "{\"result\":%d,\"result_mac_ok\":%s,\"lock_state\":%d,\"gateway_ready\":%s}",
             got ? lk->ph_rx[1] : -1, mac_ok ? "true" : "false", lk->app.core.state,
             ble_node_ready(&lk->node) ? "true" : "false");
    reply(from, out);
}

/* ---- time ---- */

static void tick(void)
{
    uint32_t t = now_ms();
    for (int k = 0; k < nlocks; k++) {
        vlock_t *lk = &locks[k];
        hal_sim_cur = &lk->hw;
        if (lk->peak_at_ms && (int32_t)(t - lk->peak_at_ms) >= 0) {
            lk->peak_at_ms = 0;
            open_door(lk);
        }
        lock_app_tick(&lk->app);
        if (lk->app.core.state != lk->last_state) {
            lk->last_state = lk->app.core.state;
        }
        if (lk->want_disc) {
            drop_link(lk, 0x13, "门锁断开");
        }
        if (lk->ph_drop) {
            lk->ph_drop = lk->ph_conn = false;
            ble_node_on_phone_disconnect(&lk->node, t);
        }
        /* frames whose connection event has come */
        airq_t e;
        while (lk->conn >= 0 && !shadowed(lk) && gw_alive(lk->gw[lk->conn]) && air_pop(&lk->dn, t, &e)) {
            st_write++;
            lk->awake_until = t + lk->ci_ms * 2u; /* the ACK goes out on the next event */
            ble_node_on_rx(&lk->node, e.d, e.len, t);
        }
        while (lk->conn >= 0 && !shadowed(lk) && gw_alive(lk->gw[lk->conn]) && air_pop(&lk->up, t, &e)) {
            st_notify++;
            gw_send(lk->gw[lk->conn], BLE_NOTIFY, lk->eui, e.d, e.len);
        }
        /* supervision timeout: shadowed lock or dead gateway */
        if (lk->conn >= 0) {
            bool silent = shadowed(lk) || !gw_alive(lk->gw[lk->conn]);
            if (!silent) {
                lk->lost_ms = 0;
            } else if (!lk->lost_ms) {
                lk->lost_ms = t ? t : 1;
            } else if (t - lk->lost_ms >= SLB_SUPERVISION_MS) {
                drop_link(lk, 0x08, "监督超时");
            }
        }
        ble_node_tick(&lk->node, t);
        if (lk->want_disc) {
            drop_link(lk, 0x13, "门锁断开");
        }
        /* advertising, heard by the gateways in range */
        if (lk->conn < 0 && lk->adv_ms && !shadowed(lk) && (int32_t)(t - lk->next_adv_ms) >= 0) {
            lk->next_adv_ms = t + lk->adv_ms;
            for (int s = 0; s < (int)SLB_MAX_GW; s++) {
                int g = lk->gw[s];
                if (g < 0 || !gw_alive(g)) continue;
                uint8_t body[1 + SLB_ADV_LEN];
                body[0] = (uint8_t)(lk->rssi[s] + rand() % 5 - 2);
                memcpy(body + 1, lk->adv, SLB_ADV_LEN);
                st_adv++;
                gw_send(g, BLE_ADV, lk->eui, body, sizeof(body));
            }
        }
    }
}

static int udp_bind(int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, bind_host, &a.sin_addr);
    int big = 1 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        fprintf(stderr, "bind %s:%d: %s\n", bind_host, port, strerror(errno));
        exit(1);
    }
    return fd;
}

static void usage(void)
{
    fprintf(stderr, "usage: blesim [--building N] [--floors N] [--rooms N] [--locks-per-gw N]\n"
                    "              [--port 9300] [--ctrl 9400] [--bind 127.0.0.1] [--heartbeat-s 30]\n");
    exit(2);
}

/* Same rules as simnet.Layout (BLEPrimary / BLEBackup), 0-based. */
static int primary_of(int f, int r)
{
    int gpf = (rooms + per_gw - 1) / per_gw;
    return (f - 1) * gpf + (r - 1) / per_gw;
}

static int backup_of(int f, int r)
{
    int gpf = (rooms + per_gw - 1) / per_gw;
    int seg = (r - 1) / per_gw;
    int c[2], n = 0;
    if (seg + 1 < gpf) c[n++] = (f - 1) * gpf + seg + 1;
    if (seg > 0) c[n++] = (f - 1) * gpf + seg - 1;
    if (n < 2 && f < floors) c[n++] = f * gpf + seg;
    if (n < 2 && f > 1) c[n++] = (f - 2) * gpf + seg;
    if (n < 2 && f + 2 <= floors) c[n++] = (f + 1) * gpf + seg;
    if (n < 2 && f > 2) c[n++] = (f - 3) * gpf + seg;
    return n ? c[((r - 1) % per_gw) % n] : -1;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (i + 1 >= argc) usage();
        const char *v = argv[++i];
        if (!strcmp(a, "--building")) building = atoi(v);
        else if (!strcmp(a, "--floors")) floors = atoi(v);
        else if (!strcmp(a, "--rooms")) rooms = atoi(v);
        else if (!strcmp(a, "--locks-per-gw")) per_gw = atoi(v);
        else if (!strcmp(a, "--port")) base_port = atoi(v);
        else if (!strcmp(a, "--ctrl")) ctrl_port = atoi(v);
        else if (!strcmp(a, "--bind")) bind_host = v;
        else if (!strcmp(a, "--heartbeat-s")) hb_s = atoi(v);
        else usage();
    }
    if (floors < 1 || rooms < 1 || rooms > 99 || floors > 99 || per_gw < 1 || hb_s < 1) usage();
    nlocks = floors * rooms;
    ngw = floors * ((rooms + per_gw - 1) / per_gw);
    if (nlocks > MAX_LOCKS || ngw > MAX_GW) {
        fprintf(stderr, "too many locks/gateways\n");
        return 2;
    }
    srand((unsigned)time(NULL));
    locks = calloc((size_t)nlocks, sizeof(vlock_t));
    if (!locks) return 1;

    uint8_t key[16];
    for (int g = 0; g < ngw; g++) {
        gws[g].eui = SIM_GW_EUI(building, g + 1);
        gws[g].port = base_port + g;
        gws[g].fd = udp_bind(gws[g].port);
        sim_derive_key(SIM_TAG_GRP_LINK, gws[g].eui, key);
        slp_host_key_set(H_GRP_LINK(g), key);
        sim_derive_key(SIM_TAG_GRP_APP, gws[g].eui, key);
        slp_host_key_set(H_GRP_APP(g), key);
    }
    /* Counters never repeat across restarts (real locks persist a counter
     * block); seed from the wall clock. */
    uint32_t seed_ctr = (uint32_t)(time(NULL) - 1700000000) * 64u;
    for (int f = 1, k = 0; f <= floors; f++) {
        for (int r = 1; r <= rooms; r++, k++) {
            vlock_t *lk = &locks[k];
            lk->eui = SIM_LOCK_EUI(building, f, r);
            lk->floor = f;
            lk->room = r;
            lk->conn = -1;
            lk->hw.battery_mv = (uint16_t)(5600 + rand() % 400);
            lk->hw.eui = lk->eui;
            lk->hw.app_key = H_APP(k);
            hal_sim_cur = &lk->hw;
            lock_app_init(&lk->app);
            lk->app.cfg.heartbeat_s = (uint16_t)hb_s;
            sim_derive_key(SIM_TAG_LINK, lk->eui, key);
            slp_host_key_set(H_LINK(k), key);
            sim_derive_key(SIM_TAG_APP, lk->eui, key);
            slp_host_key_set(H_APP(k), key);
            ble_node_init(&lk->node, &ops, lk, lk->eui, &lk->app, H_LINK(k), H_APP(k), (uint32_t)rand() | 1u,
                          seed_ctr);
            /* factory / installer binding: primary + backup gateway */
            ble_gw_t b[SLB_MAX_GW];
            uint8_t nb = 0;
            int gp = primary_of(f, r), gb = backup_of(f, r);
            lk->gw[0] = lk->gw[1] = -1;
            int gl[2] = { gp, gb };
            uint8_t roles[2] = { SLB_ROLE_PRIMARY, SLB_ROLE_BACKUP };
            int8_t rs[2] = { -62, -78 };
            for (int s = 0; s < 2; s++) {
                if (gl[s] < 0) continue;
                b[nb].eui = gws[gl[s]].eui;
                addr_of(gl[s], b[nb].addr);
                b[nb].role = roles[s];
                lk->gw[nb] = gl[s];
                lk->rssi[nb] = (int8_t)(rs[s] - rand() % 8);
                ble_node_set_group_keys(&lk->node, nb, H_GRP_LINK(gl[s]), H_GRP_APP(gl[s]));
                nb++;
            }
            ble_node_bind(&lk->node, b, nb, now_ms());
        }
    }
    ctrl_fd = udp_bind(ctrl_port);
    printf("blesim: building %d, %d floors x %d rooms = %d locks, %d BLE gateways of %d rooms (UDP %d..%d), control UDP %d\n",
           building, floors, rooms, nlocks, ngw, per_gw, base_port, base_port + ngw - 1, ctrl_port);
    fflush(stdout);

    struct pollfd pfd[MAX_GW + 1];
    static uint8_t buf[65536];
    uint32_t next_tick = now_ms();
    for (;;) {
        int timeout = (int)(next_tick - now_ms());
        if (timeout < 0) timeout = 0;
        for (int g = 0; g < ngw; g++) {
            pfd[g].fd = gws[g].fd;
            pfd[g].events = POLLIN;
        }
        pfd[ngw].fd = ctrl_fd;
        pfd[ngw].events = POLLIN;
        poll(pfd, (nfds_t)ngw + 1, timeout);
        for (int g = 0; g < ngw; g++) {
            if (!(pfd[g].revents & POLLIN)) continue;
            for (;;) {
                struct sockaddr_in from;
                socklen_t fl = sizeof(from);
                ssize_t n = recvfrom(gws[g].fd, buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
                if (n <= 0) break;
                on_gw_msg(g, buf, (size_t)n, &from);
            }
        }
        if (pfd[ngw].revents & POLLIN) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            ssize_t n = recvfrom(ctrl_fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fl);
            if (n > 0) {
                buf[n] = 0;
                on_ctrl((char *)buf, &from);
            }
        }
        if ((int32_t)(now_ms() - next_tick) >= 0) {
            tick();
            next_tick = now_ms() + 10;
        }
    }
}
