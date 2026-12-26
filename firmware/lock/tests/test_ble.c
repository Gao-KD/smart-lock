/*
 * BLE edition: link manager state machine and lock node, driven by a fake
 * BLE stack and a fake gateway built from the same protocol library.
 */
#include <stdio.h>
#include <string.h>

#include "ble_link.h"
#include "ble_node.h"
#include "hal_host.h"
#include "lock_app.h"
#include "slp/app.h"
#include "slp/ble.h"
#include "slp/crypto_host.h"
#include "slp/frame.h"
#include "slp/secure.h"
#include "slp/ops.h"
#include "slp/sha256.h"
#include "unit.h"

#define K_LINK     1u
#define K_APP      2u
#define K_GRP_LINK 3u
#define K_GRP_APP  4u
#define LOCK_EUI   0x5A00000000010101ull
#define GW1_EUI    0x6A00000000000101ull
#define GW2_EUI    0x6A00000000000102ull

static const uint8_t ADDR1[6] = { 1, 1, 1, 1, 1, 0xC1 };
static const uint8_t ADDR2[6] = { 2, 2, 2, 2, 2, 0xC2 };
static const uint8_t ADDRX[6] = { 9, 9, 9, 9, 9, 0xC9 };

/* ---------- link state machine ---------- */

static void bind2(ble_link_t *l, uint32_t now)
{
    ble_gw_t g[2] = { { GW1_EUI, { 1, 1, 1, 1, 1, 0xC1 }, SLB_ROLE_PRIMARY },
                      { GW2_EUI, { 2, 2, 2, 2, 2, 0xC2 }, SLB_ROLE_BACKUP } };
    ble_link_bind(l, g, 2, now);
}

static void test_link_adv_tiers(void)
{
    ble_link_t l;
    uint8_t ch[8] = { 0 };
    ble_link_init(&l);
    CHECK_EQ(l.state, BLE_LS_UNBOUND);
    bind2(&l, 1000);
    CHECK_EQ(l.state, BLE_LS_ADV);
    CHECK_EQ(l.adv_ms, SLB_ADV_FAST_MS);
    CHECK_EQ(l.allow, SLB_ROLE_PRIMARY); /* boot: primary head start */
    CHECK(ble_link_tick(&l, 1000 + SLB_RETURN_WINDOW_MS, true) & BLE_ACT_ADV);
    CHECK_EQ(l.allow, SLB_ROLE_PRIMARY | SLB_ROLE_BACKUP);
    CHECK(ble_link_tick(&l, 1000 + SLB_ADV_FAST_FOR_MS, true) & BLE_ACT_ADV);
    CHECK_EQ(l.adv_ms, SLB_ADV_MID_MS);
    CHECK(ble_link_tick(&l, 1000 + SLB_ADV_MID_UNTIL_MS, true) & BLE_ACT_ADV);
    CHECK_EQ(l.adv_ms, SLB_ADV_SLOW_MS);
    CHECK_EQ(ble_link_tick(&l, 1000 + SLB_ADV_MID_UNTIL_MS + 5, true), 0u);

    /* a stranger is refused, the primary is let in */
    CHECK(ble_link_on_connect(&l, ADDRX, 400000, ch) & BLE_ACT_DISCONNECT);
    CHECK_EQ(l.rejected, 1u);
    unsigned a = ble_link_on_connect(&l, ADDR1, 400000, ch);
    CHECK(a & BLE_ACT_SEND_AUTH);
    CHECK_EQ(l.state, BLE_LS_CONNECTED);
    a = ble_link_on_auth_ok(&l, 400010);
    CHECK(a & BLE_ACT_READY);
    CHECK(a & BLE_ACT_CONN_PARAMS);
    CHECK(!(a & BLE_ACT_RECONNECTED)); /* first time after boot */
    CHECK_EQ(l.conn_interval_ms, SLB_CONN_INTERVAL_MS);
    CHECK_EQ(l.conn_latency, SLB_CONN_LATENCY);
    CHECK_EQ(l.supervision_ms, SLB_SUPERVISION_MS);
}

static void test_link_primary_window_and_backup(void)
{
    ble_link_t l;
    uint8_t ch[8] = { 0 };
    ble_link_init(&l);
    bind2(&l, 0);
    ble_link_on_connect(&l, ADDR1, 10, ch);
    ble_link_on_auth_ok(&l, 20);

    /* primary drops: during the window only the primary may come back */
    CHECK(ble_link_on_disconnect(&l, 5000) & BLE_ACT_ADV);
    CHECK_EQ(l.allow, SLB_ROLE_PRIMARY);
    CHECK(!(ble_link_adv_flags(&l) & SLB_ADV_F_ANY));
    CHECK(ble_link_on_connect(&l, ADDR2, 6000, ch) & BLE_ACT_DISCONNECT);
    CHECK_EQ(l.state, BLE_LS_ADV);

    /* after the window the advertisement says "any" and the backup takes over */
    CHECK(ble_link_tick(&l, 5000 + SLB_PRIMARY_WINDOW_MS, true) & BLE_ACT_ADV);
    CHECK(ble_link_adv_flags(&l) & SLB_ADV_F_ANY);
    CHECK(ble_link_on_connect(&l, ADDR2, 70000, ch) & BLE_ACT_SEND_AUTH);
    unsigned a = ble_link_on_auth_ok(&l, 70010);
    CHECK(a & BLE_ACT_RECONNECTED);
    CHECK_EQ(l.backup_takeovers, 1u);
    CHECK_EQ(ble_link_peer(&l)->eui, GW2_EUI);

    /* busy: no return; idle after 30 min on the backup: return to primary */
    CHECK_EQ(ble_link_tick(&l, 70010 + SLB_BACKUP_RETURN_MS, false), 0u);
    CHECK(ble_link_tick(&l, 70010 + SLB_BACKUP_RETURN_MS, true) & BLE_ACT_DISCONNECT);
    ble_link_on_disconnect(&l, 70010 + SLB_BACKUP_RETURN_MS);
    CHECK(ble_link_adv_flags(&l) & SLB_ADV_F_RETURN);
    CHECK_EQ(l.allow, SLB_ROLE_PRIMARY);
    uint32_t t = 70010 + SLB_BACKUP_RETURN_MS + SLB_RETURN_WINDOW_MS;
    ble_link_tick(&l, t, true); /* primary did not come: backup allowed again quickly */
    CHECK_EQ(l.allow, SLB_ROLE_PRIMARY | SLB_ROLE_BACKUP);
}

static void test_link_auth_timeout_and_low_batt(void)
{
    ble_link_t l;
    uint8_t ch[8] = { 0 };
    ble_link_init(&l);
    bind2(&l, 0);
    ble_link_on_connect(&l, ADDR1, 100, ch);
    CHECK_EQ(ble_link_tick(&l, 100 + SLB_AUTH_TIMEOUT_MS - 1, true), 0u);
    CHECK(ble_link_tick(&l, 100 + SLB_AUTH_TIMEOUT_MS, true) & BLE_ACT_DISCONNECT);
    CHECK_EQ(l.auth_fail, 1u);
    ble_link_on_disconnect(&l, 2200);
    CHECK_EQ(l.state, BLE_LS_ADV);
    CHECK(!l.lost); /* never got ready: no RECONNECT heartbeat owed */

    ble_link_on_connect(&l, ADDR1, 3000, ch);
    ble_link_on_auth_ok(&l, 3010);
    CHECK(ble_link_set_low_battery(&l, true, 4000) & BLE_ACT_CONN_PARAMS);
    CHECK_EQ(l.conn_latency, SLB_CONN_LATENCY_LOW);
    CHECK_EQ(l.supervision_ms, SLB_SUPERVISION_LOW_MS);
    /* supervision must exceed 2 x (1 + latency) x interval */
    CHECK(l.supervision_ms > 2u * (1u + l.conn_latency) * l.conn_interval_ms);
}

/* ---------- node with a fake stack and a fake gateway ---------- */

typedef struct {
    uint8_t  frames[32][SLP_MAX_FRAME_LEN];
    size_t   lens[32];
    int      nframes;
    uint16_t adv_ms;
    uint8_t  adv_allow;
    uint8_t  adv[SLB_ADV_LEN];
    int      adv_calls;
    int      disconnects;
    uint16_t latency;
    ble_gw_t bound[2];
    uint8_t  nbound;
} fake_t;

static fake_t fk;
static ble_node_t node;
static lock_app_t app;
static uint32_t gw_fc = 100;
static uint32_t gw_seq;

static void f_send(void *c, const uint8_t *f, size_t n)
{
    (void)c;
    if (fk.nframes < 32) {
        memcpy(fk.frames[fk.nframes], f, n);
        fk.lens[fk.nframes++] = n;
    }
}
static void f_adv(void *c, uint16_t ms, uint8_t allow, const uint8_t *d, size_t n)
{
    (void)c;
    fk.adv_ms = ms;
    fk.adv_allow = allow;
    fk.adv_calls++;
    if (d && n == SLB_ADV_LEN) memcpy(fk.adv, d, n);
}
static void f_disc(void *c) { (void)c; fk.disconnects++; }
static void f_params(void *c, uint16_t i, uint16_t lat, uint16_t to) { (void)c; (void)i; (void)to; fk.latency = lat; }
static bool binding_error;
static int f_bind(void *c, const ble_gw_t *g, uint8_t n)
{
    (void)c;
    if (binding_error) return -1;
    if (n) memcpy(fk.bound, g, n * sizeof(*g));
    fk.nbound = n;
    return 0;
}

static const ble_node_ops_t ops = { .send = f_send, .adv = f_adv, .disconnect = f_disc,
                                    .conn_params = f_params, .persist_binding = f_bind };

/* phone side */
static uint8_t ph_rx[256];
static size_t ph_rx_len;
static int ph_drops;
static void f_ph_send(void *c, const uint8_t *d, size_t n) { (void)c; memcpy(ph_rx, d, n); ph_rx_len = n; }
static void f_ph_disc(void *c) { (void)c; ph_drops++; }
static const ble_node_ops_t ops_phone = { .send = f_send, .adv = f_adv, .disconnect = f_disc,
                                          .conn_params = f_params, .persist_binding = f_bind,
                                          .phone_send = f_ph_send, .phone_disconnect = f_ph_disc };
static const ble_node_ops_t *cur_ops = &ops;

/* Gateway side: decode the lock's frame number i. */
static int gw_open(int i, slp_frame_t *f, uint8_t *buf)
{
    memcpy(buf, fk.frames[i], fk.lens[i]);
    if (slp_frame_decode(buf, fk.lens[i], f) != SLP_OK) return -1;
    return slp_frame_open_secure(K_LINK, LOCK_EUI, buf, f);
}

static void gw_send(uint8_t type, bool ack, uint8_t seq, uint16_t dst_mode, uint16_t dst, slp_key_handle_t k,
                    const uint8_t *pl, size_t plen, uint32_t now)
{
    slp_frame_t f = { .type = type, .security = true, .ack_request = ack, .seq = seq, .pan_id = SLB_PAN,
                      .dst_mode = (uint8_t)dst_mode, .dst = dst, .src_mode = SLP_ADDR_NONE,
                      .frame_counter = ++gw_fc, .key_id = SLP_KEY_LINK, .payload = pl, .payload_len = plen };
    uint8_t buf[SLP_MAX_FRAME_LEN];
    size_t n;
    CHECK_EQ(slp_frame_encode_secure(k, GW1_EUI, &f, buf, sizeof(buf), &n), SLP_OK);
    ble_node_on_rx(&node, buf, n, now);
}

static void gw_ack(uint8_t seq, uint32_t now)
{
    uint8_t pl[4] = { 0x00, 0x10, 0x5E, 0x66 };
    gw_send(SLP_FT_ACK, false, seq, SLP_ADDR_NONE, 0, K_LINK, pl, 4, now);
}

/* The lock's uplink i, decrypted end to end. Returns the app cmd. */
static uint8_t uplink_cmd(int i, uint8_t *seq_out, slp_app_hdr_t *hdr, uint8_t *msg, size_t *mlen)
{
    uint8_t buf[SLP_MAX_FRAME_LEN];
    slp_frame_t f;
    if (gw_open(i, &f, buf) != SLP_OK || f.type != SLP_FT_DATA) return 0;
    if (seq_out) *seq_out = f.seq;
    uint8_t m[SLP_MAX_FRAME_LEN];
    memcpy(m, f.payload, f.payload_len);
    uint32_t upseq;
    size_t plain;
    if (slp_app_open_up(K_APP, LOCK_EUI, m, f.payload_len, &upseq, &plain) != SLP_OK) return 0;
    slp_app_reader_t r;
    slp_app_hdr_t h;
    slp_app_parse(&r, m + 4, plain, &h);
    if (hdr) *hdr = h;
    if (msg) { memcpy(msg, m + 4, plain); *mlen = plain; }
    return h.cmd;
}

static void connect_and_auth(const uint8_t addr[6], uint32_t now)
{
    fk.nframes = 0;
    ble_node_on_connect(&node, addr, now);
    CHECK_EQ(fk.nframes, 1);
    uint8_t buf[SLP_MAX_FRAME_LEN];
    slp_frame_t f;
    CHECK_EQ(gw_open(0, &f, buf), SLP_OK);
    CHECK_EQ(f.type, SLP_FT_MAC_CMD);
    CHECK_EQ(f.payload[0], SLB_MAC_AUTH_REQ);
    CHECK_EQ(f.payload_len, SLB_AUTH_REQ_LEN);
    uint8_t rsp[SLB_AUTH_RSP_LEN] = { SLB_MAC_AUTH_RSP };
    memcpy(rsp + 1, f.payload + 1, 8);
    rsp[9] = 0x00; rsp[10] = 0x10; rsp[11] = 0x5E; rsp[12] = 0x66; /* unix 0x665E1000 */
    rsp[13] = SLB_ROLE_PRIMARY;
    fk.nframes = 0;
    gw_send(SLP_FT_MAC_CMD, false, ++gw_seq, SLP_ADDR_NONE, 0, K_LINK, rsp, sizeof(rsp), now + 5);
}

static void node_setup(void)
{
    static const uint8_t kl[] = "link-key-0123456", ka[] = "app--key-0123456";
    static const uint8_t kgl[] = "grp-link-0123456", kga[] = "grp-app--0123456";
    hal_host_reset();
    slp_host_key_set(K_LINK, kl);
    slp_host_key_set(K_APP, ka);
    slp_host_key_set(K_GRP_LINK, kgl);
    slp_host_key_set(K_GRP_APP, kga);
    slp_host_key_set(HAL_HOST_APP_KEY, ka);
    memset(&fk, 0, sizeof(fk));
    lock_app_init(&app);
    ble_node_init(&node, cur_ops, NULL, LOCK_EUI, &app, K_LINK, K_APP, 42, 0);
    ble_node_set_group_keys(&node, 0, K_GRP_LINK, K_GRP_APP);
    ble_gw_t g[2] = { { GW1_EUI, { 1, 1, 1, 1, 1, 0xC1 }, SLB_ROLE_PRIMARY },
                      { GW2_EUI, { 2, 2, 2, 2, 2, 0xC2 }, SLB_ROLE_BACKUP } };
    ble_node_bind(&node, g, 2, 0);
}

static void test_node_auth_heartbeat_command(void)
{
    node_setup();
    CHECK_EQ(fk.adv_ms, SLB_ADV_FAST_MS);
    slb_adv_t a;
    CHECK_EQ(slb_adv_parse(fk.adv, SLB_ADV_LEN, &a), SLP_OK);
    CHECK_EQ(a.eui, LOCK_EUI);
    CHECK_EQ(slb_adv_verify(K_LINK, &a), SLP_OK);
    CHECK(slb_adv_verify(K_APP, &a) != SLP_OK);

    connect_and_auth(ADDR1, 1000);
    CHECK(ble_node_ready(&node));
    CHECK_EQ(fk.latency, SLB_CONN_LATENCY);
    CHECK_EQ(fk.adv_ms, 0); /* not advertising while connected */
    CHECK_EQ(hal_host.unix_time, 0x665E1000u); /* AUTH_RSP sets the clock */
    /* BOOT heartbeat goes out right away */
    CHECK_EQ(fk.nframes, 1);
    uint8_t seq;
    CHECK_EQ(uplink_cmd(0, &seq, NULL, NULL, NULL), SLP_EVT_HEARTBEAT);
    gw_ack(seq, 1100);
    CHECK_EQ(node.upq.count, 0);

    /* remote unlock: the lock ACKs the frame and reports the result */
    uint8_t m[SLP_MAX_FRAME_LEN];
    slp_app_writer_t w;
    slp_app_hdr_t h = { .cmd = SLP_CMD_UNLOCK, .msg_id = 7001, .expires_at = 0 };
    slp_app_begin(&w, m, sizeof(m), &h);
    slp_app_put_u16(&w, SLP_TLV_DURATION_S, 5);
    size_t sl;
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m, w.len, sizeof(m), &sl), SLP_OK);
    fk.nframes = 0;
    gw_send(SLP_FT_DATA, true, 0x33, SLP_ADDR_NONE, 0, K_LINK, m, sl, 1200);
    CHECK_EQ(fk.nframes, 2);
    uint8_t buf[SLP_MAX_FRAME_LEN];
    slp_frame_t f;
    CHECK_EQ(gw_open(0, &f, buf), SLP_OK);
    CHECK_EQ(f.type, SLP_FT_ACK);
    CHECK_EQ(f.seq, 0x33);
    slp_app_hdr_t rh;
    CHECK_EQ(uplink_cmd(1, &seq, &rh, NULL, NULL), SLP_RSP_RESULT);
    CHECK_EQ(rh.msg_id, 7001u);
    CHECK_EQ(app.core.state, LOCK_ST_UNLOCKED);

    /* the same frame replayed is dropped before anything happens */
    int before = fk.nframes;
    ble_node_on_rx(&node, m, 0, 1300); /* garbage length: ignored */
    slp_frame_t rf = { .type = SLP_FT_DATA, .security = true, .ack_request = true, .seq = 0x33, .pan_id = SLB_PAN,
                       .frame_counter = gw_fc, .key_id = SLP_KEY_LINK, .payload = m, .payload_len = sl };
    uint8_t rb[SLP_MAX_FRAME_LEN];
    size_t rn;
    slp_frame_encode_secure(K_LINK, GW1_EUI, &rf, rb, sizeof(rb), &rn);
    ble_node_on_rx(&node, rb, rn, 1300);
    CHECK_EQ(fk.nframes, before);
    CHECK_EQ(node.replays, 1u);

    /* a frame sealed with another gateway's EUI (nonce) does not verify */
    rf.frame_counter = ++gw_fc;
    slp_frame_encode_secure(K_LINK, GW2_EUI, &rf, rb, sizeof(rb), &rn);
    ble_node_on_rx(&node, rb, rn, 1300);
    CHECK_EQ(node.mic_fail, 1u);
}

static void test_node_offline_card_and_reconnect(void)
{
    node_setup();
    connect_and_auth(ADDR1, 1000);
    uint8_t seq;
    uplink_cmd(0, &seq, NULL, NULL, NULL);
    gw_ack(seq, 1010);

    /* link lost: opening the door still works, records wait in the lock */
    ble_node_on_disconnect(&node, 2000);
    CHECK_EQ(node.link.state, BLE_LS_ADV);
    CHECK_EQ(fk.adv_allow, SLB_ROLE_PRIMARY);
    hal_host.unix_time = 0x665E2000u;
    for (int i = 0; i < 6; i++) lock_app_keypad(&app, (const uint8_t *)"000000", 6); /* wrong codes -> alarm */
    fk.nframes = 0;
    ble_node_tick(&node, 2100);
    CHECK_EQ(fk.nframes, 0);
    CHECK(node.alarm_pending);
    slb_adv_t a;
    CHECK_EQ(slb_adv_parse(fk.adv, SLB_ADV_LEN, &a), SLP_OK);
    CHECK(a.flags & SLB_ADV_F_ALARM);
    CHECK_EQ(slb_adv_verify(K_LINK, &a), SLP_OK);

    /* back: RECONNECT heartbeat first, then the stored records one by one */
    connect_and_auth(ADDR1, 3000);
    CHECK(ble_node_ready(&node));
    CHECK(!node.alarm_pending);
    slp_app_reader_t r;
    slp_app_hdr_t h;
    uint8_t msg[SLP_MAX_FRAME_LEN];
    size_t ml;
    CHECK_EQ(uplink_cmd(0, &seq, &h, msg, &ml), SLP_EVT_HEARTBEAT);
    const uint8_t *v;
    uint8_t l;
    slp_app_parse(&r, msg, ml, &h);
    CHECK(slp_app_find(&r, SLP_TLV_HB_REASON, &v, &l) == 1 && v[0] == SLP_HB_RECONNECT);
    int got_alarm = 0, sent = 0;
    for (int round = 0; round < 20 && sent < 20; round++) {
        int i = fk.nframes - 1;
        uint8_t cmd = uplink_cmd(i, &seq, NULL, NULL, NULL);
        if (cmd == SLP_EVT_ALARM) got_alarm++;
        fk.nframes = 0;
        gw_ack(seq, 3100 + (uint32_t)round);
        sent++;
        if (fk.nframes == 0) break;
    }
    CHECK(got_alarm >= 1);
    CHECK_EQ(node.upq.count, 0);
}

static void test_node_group_and_rebind(void)
{
    node_setup();
    connect_and_auth(ADDR1, 1000);
    uint8_t seq;
    uplink_cmd(0, &seq, NULL, NULL, NULL);
    gw_ack(seq, 1010);

    /* broadcast lockdown sealed with the gateway's group keys */
    uint8_t m[SLP_MAX_FRAME_LEN];
    slp_app_writer_t w;
    slp_app_hdr_t h = { .cmd = SLP_CMD_LOCKDOWN, .msg_id = 9001 };
    slp_app_begin(&w, m, sizeof(m), &h);
    size_t sl;
    slp_app_seal_down(K_GRP_APP, GW1_EUI, m, w.len, sizeof(m), &sl);
    fk.nframes = 0;
    gw_send(SLP_FT_DATA, true, 0x44, SLP_ADDR_SHORT, SLP_SHORT_BROADCAST, K_GRP_LINK, m, sl, 1100);
    CHECK_EQ(fk.nframes, 2);
    CHECK_EQ(app.core.state, LOCK_ST_LOCKDOWN);
    uplink_cmd(1, &seq, NULL, NULL, NULL);
    gw_ack(seq, 1110);

    /* platform rebinding: new backup, primary unchanged, link kept */
    slp_app_hdr_t ch = { .cmd = SLP_CMD_CONFIG, .msg_id = 9002 };
    slp_app_begin(&w, m, sizeof(m), &ch);
    uint8_t e[15];
    for (int i = 0; i < 8; i++) e[i] = (uint8_t)(GW1_EUI >> (8 * i));
    memcpy(e + 8, ADDR1, 6);
    e[14] = SLB_ROLE_PRIMARY;
    slp_app_put(&w, SLP_TLV_CFG_BLE_GW, e, 15);
    uint64_t gw3 = 0x6A00000000000103ull;
    for (int i = 0; i < 8; i++) e[i] = (uint8_t)(gw3 >> (8 * i));
    memcpy(e + 8, ADDRX, 6);
    e[14] = SLB_ROLE_BACKUP;
    slp_app_put(&w, SLP_TLV_CFG_BLE_GW, e, 15);
    slp_app_seal_down(K_APP, LOCK_EUI, m, w.len, sizeof(m), &sl);
    gw_send(SLP_FT_DATA, true, 0x45, SLP_ADDR_NONE, 0, K_LINK, m, sl, 1200);
    CHECK_EQ(fk.nbound, 2);
    CHECK_EQ(node.link.gw[1].eui, gw3);
    CHECK(ble_node_ready(&node));
    CHECK_EQ(fk.disconnects, 0);
}

/* ---------- install mode (factory lock, docs/manufacturing.md) ---------- */

static int grp_calls;
static uint64_t grp_eui;
static int f_group_keys(void *c, uint8_t idx, uint64_t eui, const uint8_t *kl, const uint8_t *ka,
                        slp_key_handle_t *hl, slp_key_handle_t *ha)
{
    (void)c;
    if (!kl) return eui == grp_eui ? (*hl = K_GRP_LINK, *ha = K_GRP_APP, 0) : -1;
    CHECK_EQ(idx, 0);
    grp_calls++;
    grp_eui = eui;
    slp_host_key_set(K_GRP_LINK, kl);
    slp_host_key_set(K_GRP_APP, ka);
    *hl = K_GRP_LINK;
    *ha = K_GRP_APP;
    return 0;
}
static const ble_node_ops_t ops_install = { .send = f_send, .adv = f_adv, .disconnect = f_disc,
                                            .conn_params = f_params, .persist_binding = f_bind,
                                            .group_keys = f_group_keys };

static void gw_send_src(uint64_t src, uint64_t nonce_eui, slp_key_handle_t k, const uint8_t *pl, size_t plen,
                        uint32_t now)
{
    slp_frame_t f = { .type = SLP_FT_MAC_CMD, .security = true, .seq = (uint8_t)++gw_seq, .pan_id = SLB_PAN,
                      .dst_mode = SLP_ADDR_NONE, .src_mode = src ? SLP_ADDR_LONG : SLP_ADDR_NONE, .src = src,
                      .frame_counter = ++gw_fc, .key_id = SLP_KEY_LINK, .payload = pl, .payload_len = plen };
    uint8_t buf[SLP_MAX_FRAME_LEN];
    size_t n;
    CHECK_EQ(slp_frame_encode_secure(k, nonce_eui, &f, buf, sizeof(buf), &n), SLP_OK);
    ble_node_on_rx(&node, buf, n, now);
}

static void install_setup(void)
{
    static const uint8_t kl[] = "link-key-0123456", ka[] = "app--key-0123456";
    hal_host_reset();
    slp_host_key_set(K_LINK, kl);
    slp_host_key_set(K_APP, ka);
    slp_host_key_set(K_GRP_LINK, (const uint8_t *)"0000000000000000");
    slp_host_key_set(K_GRP_APP, (const uint8_t *)"0000000000000000");
    slp_host_key_set(HAL_HOST_APP_KEY, ka);
    memset(&fk, 0, sizeof(fk));
    grp_calls = 0;
    grp_eui = 0;
    lock_app_init(&app);
    ble_node_init(&node, &ops_install, NULL, LOCK_EUI, &app, K_LINK, K_APP, 42, 0);
    ble_node_bind(&node, NULL, 0, 0); /* factory: nothing bound */
}

static void test_node_install_mode(void)
{
    install_setup();
    /* unbound: advertises for anyone, flagged UNBOUND, still MAC'd with K_link */
    CHECK_EQ(node.link.state, BLE_LS_UNBOUND);
    CHECK_EQ(fk.adv_ms, SLB_ADV_INSTALL_MS);
    CHECK(fk.adv_allow & SLB_ALLOW_PHONE);
    slb_adv_t a;
    CHECK_EQ(slb_adv_parse(fk.adv, SLB_ADV_LEN, &a), SLP_OK);
    CHECK(a.flags & SLB_ADV_F_UNBOUND);
    CHECK_EQ(slb_adv_verify(K_LINK, &a), SLP_OK);
    /* after the install window: slower, a keypad touch speeds it up again */
    ble_node_tick(&node, SLB_INSTALL_WINDOW_MS + 10);
    CHECK_EQ(fk.adv_ms, SLB_ADV_INSTALL_IDLE_MS);
    ble_node_phone_wake(&node, SLB_INSTALL_WINDOW_MS + 20);
    CHECK_EQ(fk.adv_ms, SLB_ADV_INSTALL_MS);

    /* a stranger connects and never authenticates: dropped after 2 s */
    uint32_t t = SLB_INSTALL_WINDOW_MS + 100;
    fk.nframes = 0;
    CHECK_EQ(ble_node_on_connect(&node, ADDRX, t), BLE_CONN_GATEWAY);
    CHECK_EQ(fk.nframes, 1); /* AUTH_REQ */
    ble_node_tick(&node, t + SLB_AUTH_TIMEOUT_MS + 1);
    CHECK_EQ(fk.disconnects, 1);
    ble_node_on_disconnect(&node, t + SLB_AUTH_TIMEOUT_MS + 2);
    CHECK_EQ(node.link.state, BLE_LS_UNBOUND);
    CHECK(fk.adv_ms != 0);

    /* the platform's gateway: AUTH_RSP names it (SRC = LONG) */
    t += 10000;
    fk.nframes = 0;
    ble_node_on_connect(&node, ADDRX, t);
    uint8_t buf[SLP_MAX_FRAME_LEN];
    slp_frame_t f;
    CHECK_EQ(gw_open(0, &f, buf), SLP_OK);
    uint8_t rsp[SLB_AUTH_RSP_LEN] = { SLB_MAC_AUTH_RSP };
    memcpy(rsp + 1, f.payload + 1, 8);
    rsp[9] = 0x00; rsp[10] = 0x10; rsp[11] = 0x5E; rsp[12] = 0x66;
    rsp[13] = SLB_ROLE_PRIMARY;
    fk.nframes = 0;
    gw_send_src(0, GW1_EUI, K_LINK, rsp, sizeof(rsp), t + 5); /* unnamed: cannot be checked */
    CHECK(!ble_node_ready(&node));
    gw_send_src(GW1_EUI, GW1_EUI, K_APP, rsp, sizeof(rsp), t + 6); /* without K_link */
    CHECK(!ble_node_ready(&node));
    gw_send_src(GW1_EUI, GW2_EUI, K_LINK, rsp, sizeof(rsp), t + 7); /* names another gateway */
    CHECK(!ble_node_ready(&node));
    CHECK_EQ(node.mic_fail, 3u);
    gw_send_src(GW1_EUI, GW1_EUI, K_LINK, rsp, sizeof(rsp), t + 8);
    CHECK(ble_node_ready(&node));
    CHECK_EQ(node.link.gw[0].eui, GW1_EUI);
    CHECK_EQ(node.link.ngw, 0); /* still unbound until the platform's CONFIG */
    uint8_t seq;
    CHECK_EQ(uplink_cmd(0, &seq, NULL, NULL, NULL), SLP_EVT_HEARTBEAT);
    gw_ack(seq, t + 20);

    /* platform: binding (this gateway primary, another backup) + this
     * gateway's group keys in one CONFIG */
    uint8_t m[SLP_MAX_FRAME_LEN];
    slp_app_writer_t w;
    slp_app_hdr_t ch = { .cmd = SLP_CMD_CONFIG, .msg_id = 9100 };
    slp_app_begin(&w, m, sizeof(m), &ch);
    uint8_t e[40];
    for (int i = 0; i < 8; i++) e[i] = (uint8_t)(GW1_EUI >> (8 * i));
    memcpy(e + 8, ADDRX, 6);
    e[14] = SLB_ROLE_PRIMARY;
    slp_app_put(&w, SLP_TLV_CFG_BLE_GW, e, 15);
    for (int i = 0; i < 8; i++) e[i] = (uint8_t)(GW2_EUI >> (8 * i));
    memcpy(e + 8, ADDR2, 6);
    e[14] = SLB_ROLE_BACKUP;
    slp_app_put(&w, SLP_TLV_CFG_BLE_GW, e, 15);
    static const uint8_t kgl[] = "grp-link-0123456", kga[] = "grp-app--0123456";
    for (int i = 0; i < 8; i++) e[i] = (uint8_t)(GW1_EUI >> (8 * i));
    memcpy(e + 8, kgl, 16);
    memcpy(e + 24, kga, 16);
    slp_app_put(&w, SLP_TLV_CFG_BLE_GRP, e, 40);
    size_t sl;
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m, w.len, sizeof(m), &sl), SLP_OK);
    CHECK(sl + 11 + SLP_LINK_MIC_LEN <= SLP_MAX_FRAME_LEN); /* fits one frame */
    fk.nframes = 0;
    gw_send(SLP_FT_DATA, true, 0x50, SLP_ADDR_NONE, 0, K_LINK, m, sl, t + 100);
    CHECK_EQ(fk.nbound, 2);
    CHECK_EQ(node.link.ngw, 2);
    CHECK(ble_node_ready(&node)); /* this gateway stays: it is in the binding */
    CHECK_EQ(fk.disconnects, 1);
    CHECK_EQ(grp_calls, 1);

    /* group keys work: broadcast lockdown */
    slp_app_hdr_t h = { .cmd = SLP_CMD_LOCKDOWN, .msg_id = 9101 };
    slp_app_begin(&w, m, sizeof(m), &h);
    slp_app_seal_down(K_GRP_APP, GW1_EUI, m, w.len, sizeof(m), &sl);
    gw_send(SLP_FT_DATA, true, 0x51, SLP_ADDR_SHORT, SLP_SHORT_BROADCAST, K_GRP_LINK, m, sl, t + 200);
    CHECK_EQ(app.core.state, LOCK_ST_LOCKDOWN);

    /* bound now: after a disconnect only the whitelisted gateways */
    ble_node_on_disconnect(&node, t + 300);
    CHECK_EQ(node.link.state, BLE_LS_ADV);
    CHECK(!(fk.adv_allow & SLB_ALLOW_PHONE));
    CHECK_EQ(ble_node_on_connect(&node, ADDR1, t + 310), BLE_CONN_REJECT);
}

static void test_node_auth_failures(void)
{
    node_setup();
    fk.nframes = 0;
    ble_node_on_connect(&node, ADDR1, 1000);
    /* AUTH_RSP with a wrong challenge: stays unauthenticated, then times out */
    uint8_t rsp[SLB_AUTH_RSP_LEN] = { SLB_MAC_AUTH_RSP, 1, 2, 3, 4, 5, 6, 7, 8 };
    gw_send(SLP_FT_MAC_CMD, false, 1, SLP_ADDR_NONE, 0, K_LINK, rsp, sizeof(rsp), 1010);
    CHECK_EQ(node.link.state, BLE_LS_CONNECTED);
    /* commands before authentication are ignored */
    uint8_t m[32] = { 0 };
    gw_send(SLP_FT_DATA, true, 2, SLP_ADDR_NONE, 0, K_LINK, m, 20, 1020);
    CHECK_EQ(node.cmds, 0u);
    ble_node_tick(&node, 1000 + SLB_AUTH_TIMEOUT_MS);
    CHECK_EQ(fk.disconnects, 1);
    ble_node_on_disconnect(&node, 1000 + SLB_AUTH_TIMEOUT_MS + 5);
    CHECK_EQ(node.link.state, BLE_LS_ADV);
}

/* Cross-language vector: common/slpgo/ble must build the same bytes. */
/* The phone: holds pub + K_ph from the platform (here derived with K_APP,
 * as the platform does), answers the lock's CHALLENGE. */
static size_t phone_open(const uint8_t pub[9], const uint8_t *challenge, bool wrong, uint8_t out[SLB_PH_OPEN_LEN],
                         uint8_t nonce_p[8])
{
    uint8_t raw[16], proof[8];
    slp_key_handle_t kh;
    CHECK_EQ(slb_phone_key(K_APP, LOCK_EUI, pub, raw), SLP_OK);
    CHECK_EQ(slp_key_session_import(raw, &kh), SLP_OK);
    for (int i = 0; i < 8; i++) nonce_p[i] = (uint8_t)(0xA0 + i);
    CHECK_EQ(slb_phone_proof(kh, LOCK_EUI, pub, challenge + 10, nonce_p, proof), SLP_OK);
    slp_key_session_destroy(kh);
    if (wrong) proof[0] ^= 1;
    out[0] = SLB_PH_OPEN;
    memcpy(out + 1, pub, 9);
    memcpy(out + 10, nonce_p, 8);
    memcpy(out + 18, proof, 8);
    return SLB_PH_OPEN_LEN;
}

static void make_pub(uint8_t pub[9], uint32_t user, uint32_t valid_to, uint8_t flags)
{
    for (int i = 0; i < 4; i++) {
        pub[i] = (uint8_t)(user >> (8 * i));
        pub[4 + i] = (uint8_t)(valid_to >> (8 * i));
    }
    pub[8] = flags;
}

static const uint8_t PHONE_ADDR[6] = { 9, 8, 7, 6, 5, 0x44 };

static void test_node_phone_key(void)
{
    cur_ops = &ops_phone;
    node_setup();
    ph_drops = 0;
    connect_and_auth((const uint8_t[6]){ 1, 1, 1, 1, 1, 0xC1 }, 10);
    CHECK(ble_node_ready(&node));
    CHECK_EQ(fk.adv_ms, 0); /* connected, nobody touched the keypad: silent */

    /* a phone without a keypad touch is refused (and the gateway link stays) */
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 100), BLE_CONN_REJECT);
    CHECK_EQ(fk.disconnects, 0);

    /* keypad touch: phone-connectable advertisement next to the gateway link */
    ble_node_phone_wake(&node, 1000);
    CHECK_EQ(fk.adv_ms, SLB_PHONE_ADV_MS);
    CHECK(fk.adv_allow & SLB_ALLOW_PHONE);
    slb_adv_t a;
    CHECK_EQ(slb_adv_parse(fk.adv, SLB_ADV_LEN, &a), SLP_OK);
    CHECK(a.flags & SLB_ADV_F_PHONE);
    CHECK(!(a.flags & SLB_ADV_F_ANY));

    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 1100), BLE_CONN_PHONE);
    CHECK_EQ(fk.adv_ms, 0); /* one phone at a time */
    CHECK_EQ(ph_rx_len, SLB_PH_CHALLENGE_LEN);
    CHECK_EQ(ph_rx[0], SLB_PH_CHALLENGE);
    CHECK_EQ(ph_rx[9], 0x5A); /* eui, LE */
    uint8_t ch[SLB_PH_CHALLENGE_LEN];
    memcpy(ch, ph_rx, sizeof(ch));

    uint8_t pub[9], open[SLB_PH_OPEN_LEN], np[8];
    make_pub(pub, 9001, 0x665E1000u + 3600, 0);
    phone_open(pub, ch, false, open, np);
    fk.nframes = 0;
    ble_node_on_phone_rx(&node, open, sizeof(open), 1200);
    CHECK_EQ(ph_rx_len, SLB_PH_RESULT_LEN);
    CHECK_EQ(ph_rx[0], SLB_PH_RESULT);
    CHECK_EQ(ph_rx[1], SLP_RESULT_OK);
    CHECK_EQ(app.core.state, LOCK_ST_UNLOCKED);
    CHECK_EQ(node.phone_opens, 1u);
    CHECK(ble_node_ready(&node)); /* the gateway link never noticed */
    CHECK(fk.nframes >= 1);       /* access record already on its way up */
    /* the phone can trust the RESULT */
    {
        uint8_t raw[16], mac[8];
        slp_key_handle_t kh;
        slb_phone_key(K_APP, LOCK_EUI, pub, raw);
        slp_key_session_import(raw, &kh);
        slb_phone_result_mac(kh, LOCK_EUI, SLP_RESULT_OK, ch + 10, np, mac);
        slp_key_session_destroy(kh);
        CHECK(memcmp(mac, ph_rx + 2, 4) == 0);
    }
    /* a second OPEN on the same connection is ignored; the lock drops the phone */
    ph_rx_len = 0;
    ble_node_on_phone_rx(&node, open, sizeof(open), 1300);
    CHECK_EQ(ph_rx_len, 0u);
    ble_node_tick(&node, 1200 + SLB_PHONE_LINGER_MS);
    CHECK_EQ(ph_drops, 1);
    ble_node_on_phone_disconnect(&node, 2300);
    CHECK_EQ(fk.adv_ms, SLB_PHONE_ADV_MS); /* window still open */

    /* replay of the sniffed OPEN on a new connection: new nonce, refused */
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 3000), BLE_CONN_PHONE);
    ble_node_on_phone_rx(&node, open, sizeof(open), 3100);
    CHECK_EQ(ph_rx[1], SLP_RESULT_DENIED);
    CHECK_EQ(node.phone_denied, 1u);
    ble_node_on_phone_disconnect(&node, 3200);

    /* wrong key */
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 4000), BLE_CONN_PHONE);
    memcpy(ch, ph_rx, sizeof(ch));
    phone_open(pub, ch, true, open, np);
    ble_node_on_phone_rx(&node, open, sizeof(open), 4100);
    CHECK_EQ(ph_rx[1], SLP_RESULT_DENIED);
    ble_node_on_phone_disconnect(&node, 4200);

    /* expired token, right key */
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 5000), BLE_CONN_PHONE);
    memcpy(ch, ph_rx, sizeof(ch));
    make_pub(pub, 9001, 0x665E1000u - 1, 0);
    phone_open(pub, ch, false, open, np);
    ble_node_on_phone_rx(&node, open, sizeof(open), 5100);
    CHECK_EQ(ph_rx[1], SLP_RESULT_EXPIRED);
    ble_node_on_phone_disconnect(&node, 5200);

    /* a phone that connects and says nothing is dropped after the timeout */
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 6000), BLE_CONN_PHONE);
    ph_drops = 0;
    ble_node_tick(&node, 6000 + SLB_PHONE_TIMEOUT_MS);
    CHECK_EQ(ph_drops, 1);
    CHECK_EQ(node.phone_timeouts, 1u);
    ble_node_on_phone_disconnect(&node, 6000 + SLB_PHONE_TIMEOUT_MS);

    /* the window closes 30 s after the touch */
    ble_node_tick(&node, 1000 + SLB_PHONE_WINDOW_MS);
    CHECK_EQ(fk.adv_ms, 0);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 1000 + SLB_PHONE_WINDOW_MS + 1), BLE_CONN_REJECT);
    CHECK(ble_node_ready(&node));
    cur_ops = &ops;
}

/* Without a gateway (link down) the phone still opens, and both share one
 * advertisement. */
static void test_node_phone_offline(void)
{
    cur_ops = &ops_phone;
    node_setup();
    hal_host.unix_time = 0x665E1000u;
    CHECK_EQ(node.link.state, BLE_LS_ADV);
    ble_node_phone_wake(&node, 100);
    CHECK_EQ(fk.adv_ms, SLB_ADV_FAST_MS); /* gateway tier is faster: kept */
    CHECK_EQ(fk.adv_allow, SLB_ROLE_PRIMARY | SLB_ALLOW_PHONE);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 200), BLE_CONN_PHONE);
    CHECK_EQ(fk.adv_allow, SLB_ROLE_PRIMARY); /* gateways still welcome */
    uint8_t ch[SLB_PH_CHALLENGE_LEN], pub[9], open[SLB_PH_OPEN_LEN], np[8];
    memcpy(ch, ph_rx, sizeof(ch));
    make_pub(pub, 77, 0x665E1000u + 60, SLP_CRED_F_ADMIN);
    phone_open(pub, ch, false, open, np);
    ble_node_on_phone_rx(&node, open, sizeof(open), 300);
    CHECK_EQ(ph_rx[1], SLP_RESULT_OK);
    CHECK_EQ(app.core.state, LOCK_ST_UNLOCKED);
    CHECK(app.evq_count > 0); /* the record waits for the gateway */
    cur_ops = &ops;
}

/* Shared with common/slpgo/ble/phone_test.go. */
static void test_phone_vector(void)
{
    static const uint8_t k[] = "0123456789abcdef";
    slp_host_key_set(K_LINK, k);
    uint8_t pub[9], raw[16], proof[8];
    make_pub(pub, 9001, 1800003600u, 0x01);
    const uint8_t nl[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    const uint8_t np[8] = { 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7 };
    static const uint8_t want_k[16] = { 0x6a, 0xfb, 0xac, 0x04, 0xa9, 0x7c, 0x2b, 0xa1,
                                        0x1f, 0xe5, 0x8f, 0x66, 0xb6, 0xfc, 0x8f, 0x32 };
    static const uint8_t want_p[8] = { 0x2a, 0xf5, 0xe2, 0xe0, 0x19, 0x51, 0x60, 0x4e };
    CHECK_EQ(slb_phone_key(K_LINK, 0x5A00000000010203ull, pub, raw), SLP_OK);
    CHECK(memcmp(raw, want_k, 16) == 0);
    slp_key_handle_t kh;
    CHECK_EQ(slp_key_session_import(raw, &kh), SLP_OK);
    CHECK_EQ(slb_phone_proof(kh, 0x5A00000000010203ull, pub, nl, np, proof), SLP_OK);
    slp_key_session_destroy(kh);
    CHECK(memcmp(proof, want_p, 8) == 0);
}

static void test_adv_vector(void)
{
    static const uint8_t key[] = "0123456789abcdef";
    slp_host_key_set(50, key);
    uint8_t adv[SLB_ADV_LEN];
    CHECK_EQ(slb_adv_build(50, 0x5A00000000010203ull, SLB_ADV_F_ANY | SLB_ADV_F_ALARM, 0x01020304u, adv), SLP_OK);
    char hex[2 * SLB_ADV_LEN + 1];
    for (unsigned i = 0; i < SLB_ADV_LEN; i++) sprintf(hex + 2 * i, "%02x", adv[i]);
    printf("    adv vector %s\n", hex);
    CHECK(strcmp(hex, "02010615ffffff0103030201000000005a04030201c20496d2") == 0);
    slb_adv_t a;
    CHECK_EQ(slb_adv_parse(adv, sizeof(adv), &a), SLP_OK);
    CHECK_EQ(a.ctr, 0x01020304u);
    CHECK_EQ(slb_adv_verify(50, &a), SLP_OK);
    adv[9]++; /* tamper with the EUI */
    CHECK_EQ(slb_adv_parse(adv, sizeof(adv), &a), SLP_OK);
    CHECK(slb_adv_verify(50, &a) != SLP_OK);
}

/* ================= protocol v1.1 ================= */

static void unhex(const char *h, uint8_t *out, size_t *n)
{
    size_t k = 0;
    while (h[0] && h[1]) {
        if (h[0] == ' ') { h++; continue; }
        unsigned v;
        sscanf(h, "%2x", &v);
        out[k++] = (uint8_t)v;
        h += 2;
    }
    *n = k;
}

/* docs/ble/lock-protocol.md 22.2: N4, N5, N7 (hash) */
static void test_v11_vectors(void)
{
    static const uint8_t ka[] = "fedcba9876543210";
    const uint64_t eui = 0x5A00000000010203ull;
    slp_host_key_set(60, ka);
    uint8_t pub[9], raw[16], mac[8], b[256];
    size_t n;
    make_pub(pub, 90001, 1764662400u, SLB_TOKEN_F_MAINT);
    unhex("915f0100809c2e6910", b, &n);
    CHECK(memcmp(pub, b, 9) == 0);
    CHECK_EQ(slb_phone_key(60, eui, pub, raw), SLP_OK);
    unhex("a09f7bb22ab6e919c1971995b70b33b3", b, &n);
    CHECK(memcmp(raw, b, 16) == 0);
    slp_key_handle_t kh;
    CHECK_EQ(slp_key_session_import(raw, &kh), SLP_OK);
    uint8_t nl[8], np[8];
    for (int i = 0; i < 8; i++) { nl[i] = (uint8_t)(0xA0 + i); np[i] = (uint8_t)(0xB0 + i); }
    CHECK_EQ(slb_phone_maint_proof(kh, eui, pub, nl, np, mac), SLP_OK);
    unhex("aa95b3847d592dc6", b, &n);
    CHECK(memcmp(mac, b, 8) == 0);
    CHECK_EQ(slb_phone_result_mac(kh, eui, 0, nl, np, mac), SLP_OK);
    unhex("1256abe9", b, &n);
    CHECK(memcmp(mac, b, 4) == 0);
    slp_key_session_destroy(kh);

    /* N5: RELAY_DOWN carries the ordinary downlink ciphertext */
    unhex("0550b90b00003c4b2d691c3c5fb42e2b6321", b, &n);
    size_t plain;
    CHECK_EQ(b[0], SLB_PH_RELAY_DOWN);
    CHECK_EQ(slp_app_open_down(60, eui, b + 1, n - 1, &plain), SLP_OK);
    CHECK_EQ(b[1], SLP_CMD_STATUS);
    CHECK_EQ(slp_le32(b + 2), 3001u);

    /* 19.3 KCV, as the factory console prints it */
    {
        static const uint8_t zero[16];
        uint8_t c[16];
        slp_aes128_encrypt((const uint8_t *)"0123456789abcdef", zero, c);
        CHECK(c[0] == 0x0b && c[1] == 0x9b && c[2] == 0x15);
        slp_aes128_encrypt(ka, zero, c);
        CHECK(c[0] == 0xb6 && c[1] == 0x2c && c[2] == 0x2f);
    }

    /* N7 OTA_HASH = SHA-256("smart-lock demo image"); also FIPS "abc" */
    uint8_t h[SLP_SHA256_LEN];
    slp_sha256_t sh;
    slp_sha256_init(&sh);
    slp_sha256_update(&sh, "smart-lock demo image", 21);
    slp_sha256_final(&sh, h);
    unhex("0827a8ed8803a20713b2d4e8f97ab3d7519a232afc25adb919efde22b98eab6b", b, &n);
    CHECK(memcmp(h, b, 32) == 0);
    slp_sha256_init(&sh);
    slp_sha256_update(&sh, "abc", 3);
    slp_sha256_final(&sh, h);
    unhex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", b, &n);
    CHECK(memcmp(h, b, 32) == 0);
}

/* ---- device side of v1.1: RAM update slot, reboot counters ---- */

static uint8_t slot[8192];
static uint32_t slot_pos;
static int ota_applied, ota_confirmed, ota_reboots, sys_reboots, erased, selftest_rc;
static uint8_t erased_scope;

static uint32_t o_size(void *c) { (void)c; return sizeof(slot); }
static int o_open(void *c, uint32_t off) { (void)c; slot_pos = off; return 0; }
static int o_write(void *c, const uint8_t *d, size_t n)
{
    (void)c;
    if (slot_pos + n > sizeof(slot)) return -1;
    memcpy(slot + slot_pos, d, n);
    slot_pos += (uint32_t)n;
    return 0;
}
static int o_flush(void *c) { (void)c; return 0; }
static int o_read(void *c, uint32_t off, uint8_t *b, size_t n) { (void)c; memcpy(b, slot + off, n); return 0; }
static void o_apply(void *c) { (void)c; ota_applied++; }
static void o_confirm(void *c) { (void)c; ota_confirmed++; }
static int o_selftest(void *c) { (void)c; return selftest_rc; }
static void o_reboot(void *c) { (void)c; ota_reboots++; }
static const lock_ota_ops_t ram_ota = { .slot_size = o_size, .open = o_open, .write = o_write, .flush = o_flush,
                                        .read = o_read, .apply = o_apply, .confirm = o_confirm,
                                        .selftest = o_selftest, .reboot = o_reboot };
static void s_reboot(void *c) { (void)c; sys_reboots++; }
static void s_erase(void *c, uint8_t scope) { (void)c; erased++; erased_scope = scope; }

static ble_node_sys_t sysd = { .fw_ver = { 1, 2, 0, 7 }, .hw_ver = 3, .model = "SL-DK54",
                               .reset_cause = 1, .reboot = s_reboot, .factory_erase = s_erase, .ota = &ram_ota };

/* A (re)boot: NVM kept unless fresh. */
static void v11_boot(bool fresh, const uint8_t ver[4], bool bound)
{
    static const uint8_t kl[] = "link-key-0123456", ka[] = "app--key-0123456";
    if (fresh) {
        hal_host_reset();
        ota_applied = ota_confirmed = ota_reboots = sys_reboots = erased = selftest_rc = 0;
    }
    slp_host_key_set(K_LINK, kl);
    slp_host_key_set(K_APP, ka);
    slp_host_key_set(HAL_HOST_APP_KEY, ka);
    memset(&fk, 0, sizeof(fk));
    memcpy(sysd.fw_ver, ver, 4);
    lock_app_init(&app);
    ble_node_init(&node, cur_ops, NULL, LOCK_EUI, &app, K_LINK, K_APP, 42, 0x2000);
    ble_node_set_sys(&node, &sysd, NULL, 0);
    if (bound) {
        ble_gw_t g[2] = { { GW1_EUI, { 1, 1, 1, 1, 1, 0xC1 }, SLB_ROLE_PRIMARY },
                          { GW2_EUI, { 2, 2, 2, 2, 2, 0xC2 }, SLB_ROLE_BACKUP } };
        ble_node_bind(&node, g, 2, 0);
    } else {
        ble_node_bind(&node, NULL, 0, 0);
    }
}

/* Acknowledges every uplink until the lock has nothing left to send. */
static void v11_ack_all(uint32_t now)
{
    for (int k = 0; k < 40 && (node.upq.count || node.app->evq_count || node.upq.inflight); k++) {
        if (node.upq.inflight) {
            gw_ack(node.upq.seq, now);
        } else {
            ble_node_tick(&node, now);
        }
    }
}

static uint32_t v11_msgid = 9000;

/* Sends one platform command through the gateway; returns its RSP_RESULT
 * plaintext in rsp (length), and the uplink SEQ to ACK. */
static size_t v11_cmd(slp_app_writer_t *w, uint8_t *m, uint8_t *rsp, uint8_t *seq_out, uint32_t now)
{
    size_t sl;
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m, w->len, SLP_MAX_FRAME_LEN, &sl), SLP_OK);
    v11_ack_all(now);
    fk.nframes = 0;
    gw_send(SLP_FT_DATA, true, ++gw_seq, SLP_ADDR_NONE, 0, K_LINK, m, sl, now);
    for (int i = 0; i < fk.nframes; i++) {
        slp_app_hdr_t h;
        size_t ml;
        uint8_t seq;
        if (uplink_cmd(i, &seq, &h, rsp, &ml) == SLP_RSP_RESULT) {
            if (seq_out) *seq_out = seq;
            return ml;
        }
    }
    return 0;
}

static void v11_begin(slp_app_writer_t *w, uint8_t *m, uint8_t cmd, uint32_t expires)
{
    slp_app_hdr_t h = { .cmd = cmd, .msg_id = ++v11_msgid, .expires_at = expires };
    slp_app_begin(w, m, SLP_MAX_FRAME_LEN, &h);
}

static int v11_tlv(const uint8_t *rsp, size_t len, uint8_t type, const uint8_t **v)
{
    slp_app_reader_t r;
    slp_app_hdr_t h;
    uint8_t l;
    if (slp_app_parse(&r, rsp, len, &h) != SLP_OK || slp_app_find(&r, type, v, &l) != 1) return -1;
    return l;
}

static uint8_t v11_result(const uint8_t *rsp, size_t len)
{
    const uint8_t *v;
    return v11_tlv(rsp, len, SLP_TLV_RESULT, &v) == 1 ? v[0] : 0xFF;
}

static void test_v11_queries(void)
{
    static const uint8_t v[4] = { 1, 2, 0, 7 };
    v11_boot(true, v, true);
    connect_and_auth(ADDR1, 100);
    CHECK(ble_node_ready(&node));
    uint8_t m[SLP_MAX_FRAME_LEN], rsp[SLP_MAX_FRAME_LEN];
    slp_app_writer_t w;
    const uint8_t *tv;

    v11_begin(&w, m, SLP_CMD_DEV_INFO, 0);
    size_t n = v11_cmd(&w, m, rsp, NULL, 200);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_FW_VER, &tv), 4);
    CHECK(memcmp(tv, v, 4) == 0);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_MODEL, &tv), 7);
    CHECK(memcmp(tv, "SL-DK54", 7) == 0);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_BIND_STATE, &tv), 1);
    CHECK_EQ(tv[0], 1);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_OTA_SIZE, &tv), 4);
    CHECK_EQ(slp_le32(tv), sizeof(slot));
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_CFG_BLE_GW, &tv), 15);

    v11_begin(&w, m, SLP_CMD_CONFIG_GET, 0);
    n = v11_cmd(&w, m, rsp, NULL, 300);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_CFG_AUTOLOCK_S, &tv), 2);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_CFG_HEARTBEAT_S, &tv), 2);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_CFG_TZ_OFFSET, &tv), 2);

    /* a card added, then asked for */
    const uint8_t uid[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    v11_begin(&w, m, SLP_CMD_CRED_ADD, 0);
    slp_app_put_u8(&w, SLP_TLV_CRED_TYPE, SLP_CRED_CARD_UID);
    slp_app_put(&w, SLP_TLV_CRED_ID, uid, 4);
    slp_app_put_u32(&w, SLP_TLV_USER_ID, 4242);
    n = v11_cmd(&w, m, rsp, NULL, 400);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    v11_begin(&w, m, SLP_CMD_CRED_QUERY, 0);
    slp_app_put_u8(&w, SLP_TLV_CRED_TYPE, SLP_CRED_CARD_UID);
    slp_app_put(&w, SLP_TLV_CRED_ID, uid, 4);
    n = v11_cmd(&w, m, rsp, NULL, 500);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    const uint8_t other[4] = { 1, 2, 3, 4 };
    v11_begin(&w, m, SLP_CMD_CRED_QUERY, 0);
    slp_app_put_u8(&w, SLP_TLV_CRED_TYPE, SLP_CRED_CARD_UID);
    slp_app_put(&w, SLP_TLV_CRED_ID, other, 4);
    n = v11_cmd(&w, m, rsp, NULL, 600);
    CHECK(v11_result(rsp, n) != SLP_RESULT_OK);
    v11_begin(&w, m, SLP_CMD_CRED_QUERY, 0);
    slp_app_put_u32(&w, SLP_TLV_USER_ID, 4242);
    n = v11_cmd(&w, m, rsp, NULL, 700);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_COUNT, &tv), 2);
    CHECK_EQ(tv[0], 1);
}

static void test_v11_experience_mode(void)
{
    static const uint8_t v[4] = { 1, 2, 0, 7 };
    v11_boot(true, v, false);
    CHECK(app.install_mode);
    const uint8_t uid[4] = { 9, 9, 9, 9 };
    CHECK_EQ(lock_app_access(&app, SLP_CRED_CARD_UID, uid, 4), SLP_RESULT_OK);
    lock_core_relock_now(&app.core);
    const uint8_t *pin = (const uint8_t *)"123456";
    CHECK_EQ(lock_app_keypad(&app, pin, 6), SLP_RESULT_OK);
    lock_core_relock_now(&app.core);
    /* bound: experience mode is over */
    ble_gw_t g[1] = { { GW1_EUI, { 1, 1, 1, 1, 1, 0xC1 }, SLB_ROLE_PRIMARY } };
    ble_node_bind(&node, g, 1, 10);
    CHECK(!app.install_mode);
    CHECK(lock_app_access(&app, SLP_CRED_CARD_UID, uid, 4) != SLP_RESULT_OK);
    CHECK(lock_app_keypad(&app, pin, 6) != SLP_RESULT_OK);
}

static void test_v11_factory_reset(void)
{
    static const uint8_t v[4] = { 1, 2, 0, 7 };
    v11_boot(true, v, true);
    connect_and_auth(ADDR1, 100);
    uint8_t m[SLP_MAX_FRAME_LEN], rsp[SLP_MAX_FRAME_LEN], seq;
    slp_app_writer_t w;

    /* without EXPIRES_AT: refused */
    v11_begin(&w, m, SLP_CMD_FACTORY_RESET, 0);
    slp_app_put_u32(&w, SLP_TLV_AUTH_NO, 5);
    slp_app_put_u8(&w, SLP_TLV_RESET_SCOPE, SLP_RESET_ALL);
    size_t n = v11_cmd(&w, m, rsp, NULL, 200);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_BAD_PARAM);

    v11_begin(&w, m, SLP_CMD_FACTORY_RESET, 0x665E1000u + 300);
    slp_app_put_u32(&w, SLP_TLV_AUTH_NO, 5);
    slp_app_put_u8(&w, SLP_TLV_RESET_SCOPE, SLP_RESET_ALL);
    n = v11_cmd(&w, m, rsp, &seq, 300);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    CHECK_EQ(app.sys.auth_no, 5u);
    CHECK_EQ(app.sys.reset_pending, SLP_RESET_ALL);
    ble_node_tick(&node, 400);
    CHECK_EQ(sys_reboots, 0); /* result not acknowledged yet */
    gw_ack(seq, 500);
    ble_node_tick(&node, 500);
    CHECK_EQ(sys_reboots, 1);
    CHECK_EQ(erased, 1);
    CHECK_EQ(erased_scope, SLP_RESET_ALL);
    CHECK_EQ(app.sys.reset_pending, 0);
    CHECK(app.install_mode);
    CHECK_EQ(node.link.ngw, 0);
    CHECK_EQ(fk.nbound, 0);

    /* after the restart AUTH_NO is remembered: a replay is refused */
    v11_boot(false, v, true);
    CHECK_EQ(app.sys.auth_no, 5u);
    connect_and_auth(ADDR1, 100);
    v11_begin(&w, m, SLP_CMD_FACTORY_RESET, 0x665E1000u + 300);
    slp_app_put_u32(&w, SLP_TLV_AUTH_NO, 5);
    slp_app_put_u8(&w, SLP_TLV_RESET_SCOPE, SLP_RESET_ALL);
    n = v11_cmd(&w, m, rsp, NULL, 200);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_DENIED);

    /* power cut between the result and the reset: finished at boot */
    v11_begin(&w, m, SLP_CMD_FACTORY_RESET, 0x665E1000u + 300);
    slp_app_put_u32(&w, SLP_TLV_AUTH_NO, 6);
    slp_app_put_u8(&w, SLP_TLV_RESET_SCOPE, SLP_RESET_CREDS);
    n = v11_cmd(&w, m, rsp, NULL, 300);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    erased = 0;
    v11_boot(false, v, true); /* no tick: the "power cut" */
    CHECK_EQ(erased, 1);
    CHECK_EQ(erased_scope, SLP_RESET_CREDS);
    CHECK_EQ(app.sys.reset_pending, 0);
    CHECK_EQ(app.sys.auth_no, 6u);
}

static void v11_ota_chunk(uint32_t id, uint32_t off, const uint8_t *d, size_t len, uint32_t now)
{
    uint8_t pl[1 + 6 + 104];
    pl[0] = SLB_MAC_OTA_DATA;
    pl[1] = (uint8_t)id;
    pl[2] = (uint8_t)(id >> 8);
    for (int i = 0; i < 4; i++) pl[3 + i] = (uint8_t)(off >> (8 * i));
    memcpy(pl + 7, d, len);
    gw_send(SLP_FT_MAC_CMD, false, ++gw_seq, SLP_ADDR_NONE, 0, K_LINK, pl, 7 + len, now);
}

/* Last OTA_ACK the lock sent: status, next_offset. */
static int v11_last_ack(uint32_t *next)
{
    for (int i = fk.nframes - 1; i >= 0; i--) {
        uint8_t buf[SLP_MAX_FRAME_LEN];
        slp_frame_t f;
        if (gw_open(i, &f, buf) == SLP_OK && f.type == SLP_FT_MAC_CMD && f.payload[0] == SLB_MAC_OTA_ACK) {
            *next = slp_le32(f.payload + 3);
            return f.payload[7];
        }
    }
    return -1;
}

/* Count of EVT_OTA uplinks with this state among the frames. */
static int v11_ota_events(uint8_t state)
{
    int c = 0;
    for (int i = 0; i < fk.nframes; i++) {
        uint8_t msg[SLP_MAX_FRAME_LEN];
        size_t ml;
        slp_app_hdr_t h;
        const uint8_t *tv;
        if (uplink_cmd(i, NULL, &h, msg, &ml) == SLP_EVT_OTA && v11_tlv(msg, ml, SLP_TLV_OTA_STATE, &tv) == 1 &&
            tv[0] == state) {
            c++;
        }
    }
    return c;
}

static size_t v11_ota_begin(uint32_t id, const uint8_t ver[4], uint32_t size, const uint8_t *hash, uint8_t *rsp,
                            uint32_t now)
{
    uint8_t m[SLP_MAX_FRAME_LEN];
    slp_app_writer_t w;
    v11_begin(&w, m, SLP_CMD_OTA_BEGIN, 0);
    slp_app_put_u32(&w, SLP_TLV_OTA_ID, id);
    slp_app_put(&w, SLP_TLV_FW_VER, ver, 4);
    slp_app_put_u32(&w, SLP_TLV_OTA_SIZE, size);
    slp_app_put(&w, SLP_TLV_OTA_HASH, hash, 32);
    return v11_cmd(&w, m, rsp, NULL, now);
}

static void test_v11_ota(void)
{
    static const uint8_t v_old[4] = { 1, 2, 0, 7 }, v_new[4] = { 1, 3, 0, 0 };
    static uint8_t img[5000];
    for (size_t i = 0; i < sizeof(img); i++) img[i] = (uint8_t)(i * 7 + 3);
    uint8_t hash[32];
    slp_sha256_t sh;
    slp_sha256_init(&sh);
    slp_sha256_update(&sh, img, sizeof(img));
    slp_sha256_final(&sh, hash);

    v11_boot(true, v_old, true);
    connect_and_auth(ADDR1, 100);
    v11_ack_all(150);
    uint8_t rsp[SLP_MAX_FRAME_LEN], m[SLP_MAX_FRAME_LEN];
    const uint8_t *tv;
    uint32_t next;

    /* too big for the slot */
    size_t n = v11_ota_begin(7, v_new, sizeof(slot) + 1, hash, rsp, 200);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_BAD_PARAM);
    n = v11_ota_begin(7, v_new, sizeof(img), hash, rsp, 210);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_OTA_OFFSET, &tv), 4);
    CHECK_EQ(slp_le32(tv), 0u);
    v11_ack_all(220);

    /* 4200 bytes, then the power goes */
    uint32_t t = 300;
    for (uint32_t off = 0; off < 4200; off += 100) {
        fk.nframes = 0;
        v11_ota_chunk(7, off, img + off, 100, t++);
    }
    CHECK_EQ(fk.latency, 0); /* fast while the image flows */
    v11_boot(false, v_old, true);
    connect_and_auth(ADDR1, 100);
    v11_ack_all(150);
    n = v11_ota_begin(7, v_new, sizeof(img), hash, rsp, 200);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_OTA_OFFSET, &tv), 4);
    CHECK_EQ(slp_le32(tv), 4096u); /* resumes at the persisted 4 KB boundary */
    v11_ack_all(210);

    /* a chunk out of order: GAP with the expected offset */
    fk.nframes = 0;
    v11_ota_chunk(7, 4196, img + 4196, 100, 300);
    CHECK_EQ(v11_last_ack(&next), SLB_OTA_ACK_GAP);
    CHECK_EQ(next, 4096u);
    /* wrong session id: STALE */
    fk.nframes = 0;
    v11_ota_chunk(8, 4096, img + 4096, 100, 301);
    CHECK_EQ(v11_last_ack(&next), SLB_OTA_ACK_STALE);
    for (uint32_t off = 4096; off < sizeof(img); off += 104) {
        uint32_t len = sizeof(img) - off < 104 ? (uint32_t)(sizeof(img) - off) : 104u;
        fk.nframes = 0;
        v11_ota_chunk(7, off, img + off, len, t++);
    }
    CHECK_EQ(v11_last_ack(&next), SLB_OTA_ACK_DONE);
    CHECK_EQ(next, sizeof(img));
    fk.nframes = 0;
    ble_node_tick(&node, t);
    CHECK_EQ(v11_ota_events(SLP_OTA_RECEIVED), 1);
    v11_ack_all(t);

    /* apply: hash checked, then the restart waits for a quiet door */
    slp_app_writer_t w;
    lock_app_door(&app, true);
    v11_begin(&w, m, SLP_CMD_OTA_APPLY, 0);
    slp_app_put_u32(&w, SLP_TLV_OTA_ID, 7);
    n = v11_cmd(&w, m, rsp, NULL, t);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    CHECK_EQ(node.ota.nv.state, SLP_OTA_VERIFIED);
    v11_ack_all(t + 10);
    ble_node_tick(&node, t + 1000);
    CHECK_EQ(node.ota.nv.state, SLP_OTA_VERIFIED); /* door open: wait */
    lock_app_door(&app, false);
    fk.nframes = 0;
    ble_node_tick(&node, t + 2000);
    CHECK_EQ(node.ota.nv.state, SLP_OTA_APPLYING);
    CHECK_EQ(ota_applied, 0); /* waits for the gateway's ACK */
    v11_ack_all(t + 2100);
    CHECK_EQ(v11_ota_events(SLP_OTA_APPLYING), 1);
    ble_node_tick(&node, t + 2200);
    CHECK_EQ(ota_applied, 1);

    /* the bootloader started the new image: confirmed once the gateway is back */
    v11_boot(false, v_new, true);
    CHECK(node.ota.confirm_pending);
    ble_node_tick(&node, 50);
    CHECK_EQ(ota_confirmed, 0);
    connect_and_auth(ADDR1, 100);
    fk.nframes = 0;
    ble_node_tick(&node, 200);
    CHECK_EQ(ota_confirmed, 1);
    CHECK_EQ(node.ota.nv.state, SLP_OTA_CONFIRMED);
    v11_ack_all(300);
    CHECK_EQ(v11_ota_events(SLP_OTA_CONFIRMED), 1);
    /* the same OTA_BEGIN again: already running it */
    n = v11_ota_begin(7, v_new, sizeof(img), hash, rsp, 400);
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_OTA_OFFSET, &tv), 4);
    CHECK_EQ(slp_le32(tv), sizeof(img));
}

static void test_v11_ota_rollback_and_bad_hash(void)
{
    static const uint8_t v_old[4] = { 1, 2, 0, 7 }, v_new[4] = { 1, 3, 0, 0 };
    static uint8_t img[1000];
    memset(img, 0x5A, sizeof(img));
    uint8_t hash[32], rsp[SLP_MAX_FRAME_LEN], m[SLP_MAX_FRAME_LEN];
    slp_sha256_t sh;
    slp_sha256_init(&sh);
    slp_sha256_update(&sh, img, sizeof(img));
    slp_sha256_final(&sh, hash);
    uint32_t next;
    slp_app_writer_t w;

    v11_boot(true, v_old, true);
    connect_and_auth(ADDR1, 100);
    v11_ack_all(150);
    size_t n = v11_ota_begin(9, v_new, sizeof(img), hash, rsp, 200);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    v11_ack_all(210);
    for (uint32_t off = 0; off < sizeof(img); off += 100) {
        fk.nframes = 0;
        v11_ota_chunk(9, off, img + off, 100, 300 + off);
    }
    CHECK_EQ(v11_last_ack(&next), SLB_OTA_ACK_DONE);
    v11_ack_all(1400);
    slot[10] ^= 1; /* flash corrupted */
    v11_begin(&w, m, SLP_CMD_OTA_APPLY, 0);
    slp_app_put_u32(&w, SLP_TLV_OTA_ID, 9);
    n = v11_cmd(&w, m, rsp, NULL, 1500);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_VERIFY_FAIL);
    CHECK_EQ(node.ota.nv.state, SLP_OTA_FAILED);
    v11_ack_all(1600);
    /* the same OTA_BEGIN downloads again from 0 */
    n = v11_ota_begin(9, v_new, sizeof(img), hash, rsp, 1700);
    const uint8_t *tv;
    CHECK_EQ(v11_tlv(rsp, n, SLP_TLV_OTA_OFFSET, &tv), 4);
    CHECK_EQ(slp_le32(tv), 0u);
    v11_ack_all(1710);
    for (uint32_t off = 0; off < sizeof(img); off += 100) {
        fk.nframes = 0;
        v11_ota_chunk(9, off, img + off, 100, 1800 + off);
    }
    v11_ack_all(2900);
    v11_begin(&w, m, SLP_CMD_OTA_APPLY, 0);
    slp_app_put_u32(&w, SLP_TLV_OTA_ID, 9);
    n = v11_cmd(&w, m, rsp, NULL, 3000);
    CHECK_EQ(v11_result(rsp, n), SLP_RESULT_OK);
    v11_ack_all(3010);
    ble_node_tick(&node, 3100);
    ble_node_tick(&node, 7000);
    CHECK_EQ(ota_applied, 1);

    /* new image fails its self-test: restarted unconfirmed, old image reports */
    v11_boot(false, v_new, true);
    selftest_rc = -1;
    ble_node_tick(&node, LOCK_OTA_CONFIRM_MS); /* no gateway for 10 min */
    CHECK_EQ(ota_confirmed, 0);
    CHECK_EQ(ota_reboots, 1);
    selftest_rc = 0;
    v11_boot(false, v_old, true);
    CHECK_EQ(node.ota.nv.state, SLP_OTA_ROLLED_BACK);
    CHECK_EQ(node.ota.nv.reason, LOCK_OTA_R_SELFTEST);
    connect_and_auth(ADDR1, 100);
    fk.nframes = 0;
    ble_node_tick(&node, 200);
    v11_ack_all(200);
    CHECK(node.ota.nv.state == SLP_OTA_ROLLED_BACK);
}

/* Maintenance token login, relayed commands, phone OTA data (11.5). */
static size_t maint_auth(const uint8_t pub[9], bool wrong, uint8_t out[SLB_PH_OPEN_LEN])
{
    uint8_t raw[16], proof[8], np[8];
    slp_key_handle_t kh;
    CHECK_EQ(slb_phone_key(K_APP, LOCK_EUI, pub, raw), SLP_OK);
    CHECK_EQ(slp_key_session_import(raw, &kh), SLP_OK);
    for (int i = 0; i < 8; i++) np[i] = (uint8_t)(0xB0 + i);
    CHECK_EQ(slb_phone_maint_proof(kh, LOCK_EUI, pub, ph_rx + 10, np, proof), SLP_OK);
    slp_key_session_destroy(kh);
    if (wrong) proof[0] ^= 1;
    out[0] = SLB_PH_MAINT_AUTH;
    memcpy(out + 1, pub, 9);
    memcpy(out + 10, np, 8);
    memcpy(out + 18, proof, 8);
    return SLB_PH_OPEN_LEN;
}

/* MTU 23 in both directions. A silent rejection must not reuse the last
 * notification from the mock peripheral. */
static size_t small_write(const uint8_t *data, size_t len, uint32_t now)
{
    ph_rx_len = 0;
    ble_node_on_phone_rx(&node, data, len, now);
    CHECK(ph_rx_len <= 20);
    return ph_rx_len;
}

static void test_phone_parts(void)
{
    static const uint8_t v[4] = { 1, 3, 0, 0 };
    cur_ops = &ops_phone;
    v11_boot(true, v, true);
    hal_host.unix_time = 100;
    ble_node_phone_wake(&node, 10);
    CHECK(node.adv_flags & SLB_ADV_F_SMALL);
    CHECK(!(node.adv_flags & SLB_ADV_F_SETUP));
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 20), BLE_CONN_PHONE);

    uint8_t pub[9], np[8], msg[SLB_PH_OPEN_LEN];
    make_pub(pub, 42, 300, 0);
    phone_open(pub, ph_rx, false, msg, np);
    uint8_t first[21] = {SLB_PH_PART, 7, 0, sizeof(msg)};
    uint8_t last[14] = {SLB_PH_PART, 7, 16, sizeof(msg)};
    memcpy(first + 4, msg, 16);
    memcpy(last + 4, msg + 16, 10);
    CHECK_EQ(small_write(last, sizeof(last), 21), 0u); /* no first part */
    CHECK_EQ(small_write(first, 4, 22), 0u);
    CHECK_EQ(small_write(first, 19, 23), 0u); /* short non-final */
    CHECK_EQ(small_write(first, 21, 24), 0u); /* too long */
    first[1] = 0;
    CHECK_EQ(small_write(first, 20, 25), 0u);
    first[1] = 7;
    first[3] = 129;
    CHECK_EQ(small_write(first, 20, 26), 0u);
    first[3] = sizeof(msg);
    CHECK_EQ(small_write(first, 20, 100), 3u);
    CHECK_EQ(ph_rx[0], SLB_PH_NEXT);
    CHECK_EQ(ph_rx[1], 7);
    CHECK_EQ(ph_rx[2], 16);
    CHECK_EQ(small_write(first, 20, 101), 0u); /* duplicate */
    CHECK_EQ(small_write(msg, sizeof(msg), 102), 0u); /* no mixing */
    last[1] = 8;
    CHECK_EQ(small_write(last, sizeof(last), 103), 0u);
    last[1] = 7;
    last[2] = 15;
    last[3] = 25;
    CHECK_EQ(small_write(last, sizeof(last), 104), 0u);
    last[2] = 16;
    last[3] = sizeof(msg);
    CHECK_EQ(small_write(last, sizeof(last), 3100), 0u); /* 3 s, bad parts did not refresh */
    CHECK_EQ(small_write(first, 20, 3101), 3u);
    ble_node_on_phone_disconnect(&node, 3102);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 3103), BLE_CONN_PHONE);
    phone_open(pub, ph_rx, false, msg, np);
    memcpy(first + 4, msg, 16);
    memcpy(last + 4, msg + 16, 10);
    CHECK_EQ(small_write(last, sizeof(last), 3104), 0u);
    CHECK_EQ(node.phone_denied + node.phone_opens, 0u);
    CHECK_EQ(app.core.state, LOCK_ST_LOCKED);
    CHECK_EQ(small_write(first, 20, 3105), 3u);
    CHECK_EQ(small_write(last, sizeof(last), 6104), SLB_PH_RESULT_LEN);
    CHECK_EQ(ph_rx[0], SLB_PH_RESULT);
    CHECK_EQ(ph_rx[1], SLP_RESULT_OK);
    CHECK_EQ(small_write(last, sizeof(last), 6105), 0u);
    CHECK_EQ(node.phone_opens, 1u);
    cur_ops = &ops;
}

static void start_small_maintenance(void)
{
    static const uint8_t v[4] = { 1, 3, 0, 0 };
    cur_ops = &ops_phone;
    v11_boot(true, v, true);
    hal_host.unix_time = 100;
    ble_node_maint_window(&node, 10);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 20), BLE_CONN_PHONE);
    uint8_t pub[9], login[SLB_PH_OPEN_LEN];
    make_pub(pub, 13, 300, SLB_TOKEN_F_MAINT);
    maint_auth(pub, false, login);
    uint8_t part[20] = {SLB_PH_PART, 1, 0, sizeof(login)};
    memcpy(part + 4, login, 16);
    CHECK_EQ(small_write(part, 20, 21), 3u);
    part[2] = 16;
    memcpy(part + 4, login + 16, 10);
    CHECK_EQ(small_write(part, 14, 22), SLB_PH_RESULT_LEN);
    CHECK_EQ(node.phone, BLE_PH_MAINT);
}

static void test_phone_relay_parts(void)
{
    start_small_maintenance();
    uint8_t part[20] = {SLB_PH_PART};
    /* STATUS fits in one write but the response does not. The segmented
     * request selects a segmented response, with the same transfer ID. */
    uint32_t now = 30;
    for (uint8_t id = 2; id <= 4; id++) {
        uint8_t msg[18] = {SLB_PH_RELAY_DOWN};
        slp_app_hdr_t h = { .cmd = SLP_CMD_STATUS, .msg_id = 100u + id, .expires_at = 300 };
        slp_app_writer_t w;
        size_t len;
        slp_app_begin(&w, msg + 1, sizeof(msg) - 1, &h);
        CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, msg + 1, w.len, sizeof(msg) - 1, &len), SLP_OK);
        CHECK_EQ(len + 1, sizeof(msg));
        part[1] = id;
        part[2] = 0;
        part[3] = sizeof(msg);
        memcpy(part + 4, msg, 16);
        CHECK_EQ(small_write(part, 20, ++now), 3u);
        part[2] = 16;
        memcpy(part + 4, msg + 16, 2);
        CHECK_EQ(small_write(part, 6, ++now), 20u);
        CHECK_EQ(ph_rx[0], SLB_PH_PART);
        CHECK_EQ(ph_rx[1], id);
        CHECK_EQ(ph_rx[2], 0);
        CHECK_EQ(ph_rx[4], SLB_PH_RELAY_UP);
        uint8_t up[128], next[] = {SLB_PH_NEXT, id, 16};
        size_t total = ph_rx[3];
        CHECK(total > 20 && total <= sizeof(up));
        if (total <= 20 || total > sizeof(up)) break;
        memcpy(up, ph_rx + 4, 16);
        if (id == 2) {
            now += 3000;
            CHECK_EQ(small_write(next, sizeof(next), now), 0u); /* stale pull */
            continue;
        }
        if (id == 4) {
            ble_node_on_phone_disconnect(&node, ++now);
            CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, ++now), BLE_CONN_PHONE);
            CHECK_EQ(small_write(next, sizeof(next), ++now), 0u);
            break;
        }
        next[1]++;
        CHECK_EQ(small_write(next, sizeof(next), ++now), 0u);
        next[1]--;
        next[2] = 15;
        CHECK_EQ(small_write(next, sizeof(next), ++now), 0u);
        for (size_t pos = 16; pos < total; pos += 16) {
            size_t n = total - pos < 16 ? total - pos : 16;
            next[2] = (uint8_t)pos;
            CHECK_EQ(small_write(next, sizeof(next), ++now), n + 4);
            CHECK_EQ(ph_rx[0], SLB_PH_PART);
            CHECK_EQ(ph_rx[1], id);
            CHECK_EQ(ph_rx[2], pos);
            CHECK_EQ(ph_rx[3], total);
            memcpy(up + pos, ph_rx + 4, n);
        }
        CHECK_EQ(small_write(next, sizeof(next), ++now), 0u);
        uint32_t seq;
        CHECK_EQ(slp_app_open_up(K_APP, LOCK_EUI, up + 1, total - 1, &seq, &len), SLP_OK);
        CHECK_EQ(slp_le32(up + 1 + SLP_UPSEQ_LEN + 1), h.msg_id);
        CHECK_EQ(v11_result(up + 1 + SLP_UPSEQ_LEN, len), SLP_RESULT_OK);
    }
    CHECK_EQ(node.relays, 3u); /* no duplicate execution on pull */
    cur_ops = &ops;
}

static void test_phone_reset_parts(void)
{
    for (int pull = 0; pull < 2; pull++) {
        start_small_maintenance();
        uint8_t msg[27] = {SLB_PH_RELAY_DOWN};
        slp_app_hdr_t h = { .cmd = SLP_CMD_FACTORY_RESET, .msg_id = 75, .expires_at = 300 };
        slp_app_writer_t w;
        size_t len;
        slp_app_begin(&w, msg + 1, sizeof(msg) - 1, &h);
        slp_app_put_u32(&w, SLP_TLV_AUTH_NO, 75);
        slp_app_put_u8(&w, SLP_TLV_RESET_SCOPE, SLP_RESET_ALL);
        CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, msg + 1, w.len, sizeof(msg) - 1, &len), SLP_OK);
        CHECK_EQ(len + 1, sizeof(msg));
        uint8_t part[20] = {SLB_PH_PART, 2, 0, sizeof(msg)};
        memcpy(part + 4, msg, 16);
        CHECK_EQ(small_write(part, 20, 99), 3u);
        part[2] = 16;
        memcpy(part + 4, msg + 16, 11);
        hal_host.millis = 100;
        CHECK_EQ(small_write(part, 15, 100), 20u);
        CHECK_EQ(ph_rx[0], SLB_PH_PART);
        CHECK_EQ(ph_rx[3], 25);
        CHECK_EQ(app.sys.reset_pending, SLP_RESET_ALL);
        ble_node_tick(&node, 1100);
        CHECK_EQ(sys_reboots, 0);
        const uint8_t next[] = {SLB_PH_NEXT, 2, 16};
        if (pull) {
            CHECK_EQ(small_write(next, sizeof(next), 3099), 13u); /* slow phone */
            CHECK_EQ(ph_rx[2], 16);
        } else {
            CHECK_EQ(small_write(next, sizeof(next), 3100), 0u); /* already expired */
        }
        ble_node_tick(&node, 4099);
        CHECK_EQ(sys_reboots, 0);
        ble_node_tick(&node, 4100);
        CHECK_EQ(sys_reboots, 1);
        CHECK_EQ(erased, 1);
        CHECK(app.install_mode);
    }
    cur_ops = &ops;
}

static void test_phone_field_proof(void)
{
    static const uint8_t v[4] = { 1, 3, 0, 0 };
    const ble_gw_t marker = {0};
    cur_ops = &ops_phone;
    for (uint8_t mode = 0; mode <= SLP_BIND_PHONE_ONLY; mode++) {
        v11_boot(true, v, mode == 1);
        if (mode == SLP_BIND_PHONE_ONLY) ble_node_bind(&node, &marker, 1, 5);
        uint8_t probe[17] = {SLB_PH_FIELD};
        for (size_t i = 1; i < sizeof(probe); i++) probe[i] = (uint8_t)i;
        ble_node_phone_wake(&node, 10);
        CHECK(!(node.adv_flags & SLB_ADV_F_SETUP));
        if (ble_node_on_connect(&node, PHONE_ADDR, 11) == BLE_CONN_GATEWAY)
            ble_node_install_to_phone(&node, 12);
        CHECK_EQ(node.phone, BLE_PH_CHALLENGED);
        CHECK_EQ(small_write(probe, sizeof(probe), 13), 0u); /* keypad alone */
        ble_node_on_phone_disconnect(&node, 14);
        ble_node_maint_window(&node, 20);
        CHECK(node.adv_flags & SLB_ADV_F_SETUP);
        if (ble_node_on_connect(&node, PHONE_ADDR, 21) == BLE_CONN_GATEWAY)
            ble_node_install_to_phone(&node, 22);
        CHECK_EQ(small_write(probe, 16, 23), 0u);
        CHECK_EQ(small_write(probe, sizeof(probe), 24), 10u);
        uint8_t input[20] = {'B', 'F', 'P', mode}, mac[8];
        memcpy(input + 4, probe + 1, 16);
        CHECK_EQ(slp_app_mac(K_APP, LOCK_EUI, input, sizeof(input), mac), SLP_OK);
        CHECK_EQ(ph_rx[0], SLB_PH_FIELD_RSP);
        CHECK_EQ(ph_rx[1], mode);
        CHECK_EQ(memcmp(ph_rx + 2, mac, sizeof(mac)), 0);
        CHECK_EQ(node.phone, BLE_PH_CHALLENGED); /* proof grants no session */
        probe[1]++;
        CHECK_EQ(small_write(probe, sizeof(probe), 25), 0u);
        ble_node_on_phone_disconnect(&node, 26);
        CHECK(!(node.adv_flags & SLB_ADV_F_SETUP));
        if (ble_node_on_connect(&node, PHONE_ADDR, 27) == BLE_CONN_GATEWAY)
            ble_node_install_to_phone(&node, 28);
        CHECK_EQ(small_write(probe, sizeof(probe), 29), 0u); /* reconnect does not rearm */
        ble_node_on_phone_disconnect(&node, 30);
    }
    /* Still in the 3 min service window, but the button press has expired. */
    ble_node_maint_window(&node, 100);
    uint32_t t = 100 + SLB_FIELD_MS;
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, t - 1), BLE_CONN_PHONE);
    const uint8_t probe[17] = {SLB_PH_FIELD};
    CHECK_EQ(small_write(probe, sizeof(probe), t), 0u);
    ble_node_on_phone_disconnect(&node, t + 1);
    CHECK(!(node.adv_flags & SLB_ADV_F_SETUP));
    CHECK(node.adv_flags & SLB_ADV_F_PHONE);
    ble_node_maint_window(&node, t + 2);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, t + 3), BLE_CONN_PHONE);
    CHECK_EQ(small_write(probe, sizeof(probe), t + 3 + SLB_PHONE_TIMEOUT_MS), 0u);
    CHECK_EQ(app.core.state, LOCK_ST_LOCKED);
    cur_ops = &ops;
}

static void test_phone_only(void)
{
    static const uint8_t v[4] = { 1, 3, 0, 0 };
    cur_ops = &ops_phone;
    v11_boot(true, v, false);
    hal_host.unix_time = 100;
    uint8_t pub[9], a[SLB_PH_OPEN_LEN], m[1 + SLP_MAX_FRAME_LEN], np[8];
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 10), BLE_CONN_GATEWAY);
    ble_node_install_to_phone(&node, 11);
    make_pub(pub, 55, 300, SLB_TOKEN_F_MAINT);
    maint_auth(pub, false, a);
    ble_node_on_phone_rx(&node, a, sizeof(a), 12);
    CHECK_EQ(node.phone, BLE_PH_MAINT);
    slp_app_writer_t w;
    slp_app_hdr_t h = { .cmd = SLP_CMD_PHONE_ONLY, .msg_id = 3021, .expires_at = 200 };
    size_t sl;
    binding_error = true;
    slp_app_begin(&w, m + 1, SLP_MAX_FRAME_LEN, &h);
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m + 1, w.len, SLP_MAX_FRAME_LEN, &sl), SLP_OK);
    m[0] = SLB_PH_RELAY_DOWN;
    ble_node_on_phone_rx(&node, m, sl + 1, 13);
    CHECK(app.install_mode && !node.link.phone_only && !fk.nbound);
    binding_error = false;
    h.msg_id++;
    slp_app_begin(&w, m + 1, SLP_MAX_FRAME_LEN, &h);
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m + 1, w.len, SLP_MAX_FRAME_LEN, &sl), SLP_OK);
    m[0] = SLB_PH_RELAY_DOWN;
    ble_node_on_phone_rx(&node, m, sl + 1, 13);
    CHECK_EQ(ph_rx[0], SLB_PH_RELAY_UP);
    CHECK_EQ(fk.nbound, 1);
    CHECK(!app.install_mode && node.link.phone_only && !node.link.ngw);
    ble_gw_t stored = fk.bound[0];
    v11_boot(false, v, false);
    ble_node_bind(&node, &stored, 1, 20);
    CHECK(!app.install_mode && !fk.adv_ms);
    CHECK_EQ(ble_node_on_connect(&node, ADDR1, 22), BLE_CONN_REJECT);
    CHECK(lock_app_access(&app, SLP_CRED_CARD_UID, v, 4) != SLP_RESULT_OK);
    make_pub(pub, 42, 300, 0);
    for (unsigned i = 0; i < 2; i++) {
        hal_host.unix_time = i ? 150 : 0;
        ble_node_phone_wake(&node, 30);
        CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 31), BLE_CONN_PHONE);
        phone_open(pub, ph_rx, false, a, np);
        ble_node_on_phone_rx(&node, a, sizeof(a), 32);
        CHECK_EQ(ph_rx[1], i ? SLP_RESULT_OK : SLP_RESULT_EXPIRED);
        ble_node_on_phone_disconnect(&node, 33);
    }
    ble_node_bind(&node, NULL, 0, 40);
    CHECK(app.install_mode && !node.link.phone_only && fk.adv_ms);
}

/* TIME as the platform signs it for the nonce of the last CHALLENGE. */
static void time_msg(uint64_t eui, uint32_t unix_s, const uint8_t nonce[8], uint8_t out[SLB_PH_TIME_LEN])
{
    uint8_t in[15] = { 'B', 'T', 'M' };
    out[0] = SLB_PH_TIME;
    for (int i = 0; i < 4; i++) out[1 + i] = in[3 + i] = (uint8_t)(unix_s >> (8 * i));
    memcpy(in + 7, nonce, 8);
    CHECK_EQ(slp_app_mac(K_APP, eui, in, sizeof(in), out + 5), SLP_OK);
}

/* A phone-only lock whose clock is lost or runs fast: the resident's own
 * phone brings the time, and a recorded one is worthless. */
static void test_phone_time(void)
{
    static const uint8_t v[4] = { 1, 3, 0, 0 };
    const uint32_t t0 = 1764576000u;
    const ble_gw_t marker = { 0 };
    uint8_t pub[9], a[SLB_PH_OPEN_LEN], np[8], t[SLB_PH_TIME_LEN], old[SLB_PH_TIME_LEN], nonce[8];
    cur_ops = &ops_phone;
    v11_boot(true, v, false);
    ble_node_bind(&node, &marker, 1, 5);
    make_pub(pub, 42, t0 + 900, 0);
    for (unsigned i = 0; i < 2; i++) {
        hal_host.unix_time = i ? t0 + 90000 : 0; /* battery changed / a day fast */
        app.tm.floor = i ? t0 + 90000 : t0 - 3600;
        app.tm.last_sync = i ? t0 + 80000 : t0 - 7200;
        ble_node_phone_wake(&node, 30);
        CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 31), BLE_CONN_PHONE);
        memcpy(nonce, ph_rx + 10, 8);
        time_msg(LOCK_EUI, t0, nonce, t);
        phone_open(pub, ph_rx, false, a, np);
        ble_node_on_phone_rx(&node, t, sizeof(t), 9000);
        CHECK_EQ(ph_rx[0], SLB_PH_TIME_RSP);
        CHECK_EQ(ph_rx[1], SLP_RESULT_OK);
        CHECK_EQ(hal_host.unix_time, t0);
        CHECK_EQ(app.tm.floor, t0);
        CHECK(app.tm.last_sync <= t0);
        /* one per connection, and the login still has its full time */
        hal_host.unix_time = t0 + 5;
        ble_node_on_phone_rx(&node, t, sizeof(t), 9001);
        CHECK_EQ(hal_host.unix_time, t0 + 5);
        ble_node_on_phone_rx(&node, a, sizeof(a), 15000);
        CHECK_EQ(ph_rx[0], SLB_PH_RESULT);
        CHECK_EQ(ph_rx[1], SLP_RESULT_OK);
        ble_node_on_phone_disconnect(&node, 15001);
        memcpy(old, t, sizeof(t));
    }
    /* Recorded, altered, or too late: the clock does not move. */
    for (unsigned i = 0; i < 3; i++) {
        hal_host.unix_time = 0;
        ble_node_phone_wake(&node, 20000);
        CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 20001), BLE_CONN_PHONE);
        time_msg(LOCK_EUI, t0, ph_rx + 10, t);
        if (i == 1) t[1] ^= 1;
        ble_node_on_phone_rx(&node, i ? t : old, sizeof(t), i == 2 ? 20001 + SLB_PHONE_TIMEOUT_MS : 20002);
        if (i < 2) CHECK_EQ(ph_rx[1], SLP_RESULT_DENIED);
        CHECK_EQ(hal_host.unix_time, 0);
        ble_node_on_phone_disconnect(&node, 20003);
    }
    /* docs/ble/lock-protocol.md 11.8, also in common/slpgo/ble */
    static const uint8_t vn[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
    slp_host_key_set(K_APP, (const uint8_t *)"fedcba9876543210");
    time_msg(0x5A00000000010203ull, t0, vn, t);
    static const uint8_t want[SLB_PH_TIME_LEN] = { 0x0d, 0x00, 0x4b, 0x2d, 0x69, 0x33, 0x9f, 0xdd, 0xbf, 0x2f, 0x5f, 0xb3, 0x5d };
    CHECK(memcmp(t, want, sizeof(t)) == 0);
    cur_ops = &ops;
}

/* Sends one command through a fresh maintenance session, returns its RESULT. */
static uint8_t relay_cmd(uint8_t cmd, uint32_t msg_id, uint32_t expires, uint8_t tlv, uint32_t val)
{
    uint8_t pub[9], a[SLB_PH_OPEN_LEN], m[1 + SLP_MAX_FRAME_LEN], up[256];
    slp_app_hdr_t h = { .cmd = cmd, .msg_id = msg_id, .expires_at = expires };
    slp_app_writer_t w;
    slp_app_reader_t r;
    size_t sl;
    uint32_t seq;
    const uint8_t *v;
    uint8_t l;
    ble_node_maint_window(&node, 10);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 11), BLE_CONN_PHONE);
    make_pub(pub, 9001, expires, SLB_TOKEN_F_MAINT);
    maint_auth(pub, false, a);
    ble_node_on_phone_rx(&node, a, sizeof(a), 12);
    CHECK_EQ(node.phone, BLE_PH_MAINT);
    slp_app_begin(&w, m + 1, SLP_MAX_FRAME_LEN, &h);
    if (tlv) slp_app_put_u32(&w, tlv, val);
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m + 1, w.len, SLP_MAX_FRAME_LEN, &sl), SLP_OK);
    m[0] = SLB_PH_RELAY_DOWN;
    ble_node_on_phone_rx(&node, m, sl + 1, 13);
    CHECK_EQ(ph_rx[0], SLB_PH_RELAY_UP);
    size_t n = ph_rx_len - 1;
    memcpy(up, ph_rx + 1, n);
    CHECK_EQ(slp_app_open_up(K_APP, LOCK_EUI, up, n, &seq, &n), SLP_OK);
    CHECK_EQ(slp_app_parse(&r, up + SLP_UPSEQ_LEN, n, &h), SLP_OK);
    CHECK_EQ(slp_app_find(&r, SLP_TLV_RESULT, &v, &l), 1);
    ble_node_on_phone_disconnect(&node, 14);
    return v[0];
}

/* Old maintenance messages played back after the battery was out. */
static void test_replay_after_power_loss(void)
{
    static const uint8_t v[4] = { 1, 3, 0, 0 };
    const uint32_t t0 = 1764576000u;
    const ble_gw_t marker = { 0 };
    uint8_t pub[9], a[SLB_PH_OPEN_LEN], np[8];
    cur_ops = &ops_phone;
    v11_boot(true, v, false);
    ble_node_bind(&node, &marker, 1, 5);
    hal_host.unix_time = 0;
    CHECK_EQ(relay_cmd(SLP_CMD_TIME_SYNC, 1, t0 + 120, SLP_TLV_UNIX_TIME, t0), SLP_RESULT_OK);
    CHECK_EQ(hal_host.unix_time, t0);
    hal_host.unix_time = t0 + 7200; /* the hourly bound is stored */
    lock_app_tick(&app);

    v11_boot(false, v, false); /* battery out: clock and MSG_ID cache are gone */
    ble_node_bind(&node, &marker, 1, 5);
    hal_host.unix_time = 0;
    CHECK_EQ(relay_cmd(SLP_CMD_TIME_SYNC, 1, t0 + 120, SLP_TLV_UNIX_TIME, t0), SLP_RESULT_EXPIRED);
    /* never executed, but issued long before the power loss */
    CHECK_EQ(relay_cmd(SLP_CMD_TIME_SYNC, 2, 0, SLP_TLV_UNIX_TIME, t0 + 60), SLP_RESULT_EXPIRED);
    CHECK_EQ(relay_cmd(SLP_CMD_STATUS, 3, t0 + 120, 0, 0), SLP_RESULT_EXPIRED);
    CHECK_EQ(hal_host.unix_time, 0);
    for (int gw = 0; gw < 2; gw++) { /* an expired resident key, both modes */
        if (gw) {
            v11_boot(false, v, true);
        }
        make_pub(pub, 45, t0 + 60, 0);
        ble_node_phone_wake(&node, 20);
        CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 21), BLE_CONN_PHONE);
        phone_open(pub, ph_rx, false, a, np);
        ble_node_on_phone_rx(&node, a, sizeof(a), 22);
        CHECK_EQ(ph_rx[1], SLP_RESULT_EXPIRED);
        ble_node_on_phone_disconnect(&node, 23);
    }
    v11_boot(false, v, false);
    ble_node_bind(&node, &marker, 1, 5);
    CHECK_EQ(relay_cmd(SLP_CMD_TIME_SYNC, 4, t0 + 9120, SLP_TLV_UNIX_TIME, t0 + 9000), SLP_RESULT_OK);
    CHECK_EQ(hal_host.unix_time, t0 + 9000);

    /* The gateway's time is fresh: it also repairs bounds set too far ahead. */
    app.tm.floor = app.tm.last_sync = t0 + 900000;
    CHECK(lock_app_time_sync(&app, t0 + 9100) != 0);
    CHECK_EQ(app.tm.floor, t0 + 9100);
    /* So does an authorised factory reset on a lock without a gateway. */
    app.tm.floor = t0 + 900000;
    lock_app_time_on_reset(&app, t0 + 9300);
    CHECK_EQ(app.tm.floor, 0);
    cur_ops = &ops;
}

static void test_v11_maint_relay(void)
{
    static const uint8_t v[4] = { 1, 2, 0, 7 };
    cur_ops = &ops_phone;
    v11_boot(true, v, false); /* install mode: clock not set, any central */
    hal_host.unix_time = 0;
    ph_drops = 0;
    uint8_t pub[9], a[SLB_PH_OPEN_LEN];

    /* install mode: a phone that subscribed PHONE_TX first is moved over */
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 100), BLE_CONN_GATEWAY);
    CHECK(ble_node_install_pending(&node));
    ble_node_install_to_phone(&node, 110);
    CHECK_EQ(node.phone, BLE_PH_CHALLENGED);
    CHECK_EQ(node.link.state, BLE_LS_UNBOUND);
    CHECK_EQ(ph_rx[0], SLB_PH_CHALLENGE);

    /* an ordinary token cannot log in */
    make_pub(pub, 90001, 1000, 0);
    maint_auth(pub, false, a);
    ble_node_on_phone_rx(&node, a, sizeof(a), 200);
    CHECK_EQ(ph_rx[1], SLP_RESULT_DENIED);
    ble_node_on_phone_disconnect(&node, 300);

    /* maintenance token (VALID_TO not checked: the clock is not set yet) */
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, 400), BLE_CONN_GATEWAY);
    ble_node_install_to_phone(&node, 410);
    make_pub(pub, 90001, 1000, SLB_TOKEN_F_MAINT);
    maint_auth(pub, false, a);
    ble_node_on_phone_rx(&node, a, sizeof(a), 500);
    CHECK_EQ(ph_rx[0], SLB_PH_RESULT);
    CHECK_EQ(ph_rx[1], SLP_RESULT_OK);
    CHECK_EQ(node.phone, BLE_PH_MAINT);
    CHECK_EQ(node.maint_logins, 1u);

    /* relay: TIME_SYNC, then STATUS answered with RELAY_UP */
    uint8_t m[1 + SLP_MAX_FRAME_LEN];
    slp_app_writer_t w;
    slp_app_hdr_t h = { .cmd = SLP_CMD_TIME_SYNC, .msg_id = 3000, .expires_at = 0 };
    slp_app_begin(&w, m + 1, SLP_MAX_FRAME_LEN, &h);
    slp_app_put_u32(&w, SLP_TLV_UNIX_TIME, 1764576000u);
    size_t sl;
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m + 1, w.len, SLP_MAX_FRAME_LEN, &sl), SLP_OK);
    m[0] = SLB_PH_RELAY_DOWN;
    ble_node_on_phone_rx(&node, m, sl + 1, 600);
    CHECK_EQ(ph_rx[0], SLB_PH_RELAY_UP);
    CHECK_EQ(hal_host.unix_time, 1764576000u);

    h = (slp_app_hdr_t){ .cmd = SLP_CMD_STATUS, .msg_id = 3001, .expires_at = 1764576060u };
    slp_app_begin(&w, m + 1, SLP_MAX_FRAME_LEN, &h);
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m + 1, w.len, SLP_MAX_FRAME_LEN, &sl), SLP_OK);
    ble_node_on_phone_rx(&node, m, sl + 1, 700);
    CHECK_EQ(ph_rx[0], SLB_PH_RELAY_UP);
    uint8_t up[256];
    memcpy(up, ph_rx + 1, ph_rx_len - 1);
    uint32_t upseq;
    size_t plain;
    CHECK_EQ(slp_app_open_up(K_APP, LOCK_EUI, up, ph_rx_len - 1, &upseq, &plain), SLP_OK);
    CHECK(upseq > 0x2000u); /* above the persisted counter bound */
    CHECK_EQ(up[4], SLP_RSP_RESULT);
    CHECK_EQ(slp_le32(up + 5), 3001u);
    CHECK_EQ(v11_result(up + 4, plain), SLP_RESULT_OK);
    const uint8_t *tv;
    CHECK_EQ(v11_tlv(up + 4, plain, SLP_TLV_FW_VER, &tv), 4);
    /* tampered relay: refused, nothing sent back */
    ph_rx_len = 0;
    m[5] ^= 1;
    ble_node_on_phone_rx(&node, m, sl + 1, 800);
    CHECK_EQ(ph_rx_len, 0u);

    /* binding through the phone ends install mode */
    h = (slp_app_hdr_t){ .cmd = SLP_CMD_CONFIG, .msg_id = 3002, .expires_at = 0 };
    slp_app_begin(&w, m + 1, SLP_MAX_FRAME_LEN, &h);
    uint8_t gw[15] = { 0 };
    for (int i = 0; i < 8; i++) gw[i] = (uint8_t)(GW1_EUI >> (8 * i));
    memcpy(gw + 8, ADDR1, 6);
    gw[14] = SLB_ROLE_PRIMARY;
    slp_app_put(&w, SLP_TLV_CFG_BLE_GW, gw, 15);
    CHECK_EQ(slp_app_seal_down(K_APP, LOCK_EUI, m + 1, w.len, SLP_MAX_FRAME_LEN, &sl), SLP_OK);
    ble_node_on_phone_rx(&node, m, sl + 1, 900);
    CHECK_EQ(ph_rx[0], SLB_PH_RELAY_UP);
    CHECK_EQ(fk.nbound, 1);
    CHECK(!app.install_mode);
    CHECK_EQ(node.phone, BLE_PH_MAINT); /* session goes on */

    /* 60 s without a message: dropped */
    ph_drops = 0;
    ble_node_tick(&node, 900 + SLB_MAINT_IDLE_MS - 1);
    CHECK_EQ(ph_drops, 0);
    ble_node_tick(&node, 900 + SLB_MAINT_IDLE_MS);
    CHECK_EQ(ph_drops, 1);
    ble_node_on_phone_disconnect(&node, 900 + SLB_MAINT_IDLE_MS);

    /* bound now: the setup key opens the window; a maintenance token does not unlock */
    uint32_t t = 100000;
    ble_node_maint_window(&node, t);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, t + 10), BLE_CONN_PHONE);
    uint8_t open[SLB_PH_OPEN_LEN], np[8];
    make_pub(pub, 90001, 1764576000u + 3600, SLB_TOKEN_F_MAINT);
    phone_open(pub, ph_rx, false, open, np);
    ble_node_on_phone_rx(&node, open, sizeof(open), t + 20);
    CHECK(ph_rx[1] != SLP_RESULT_OK);
    CHECK_EQ(app.core.state, LOCK_ST_LOCKED);
    ble_node_on_phone_disconnect(&node, t + 30);

    /* five wrong logins: maintenance refused for 3 min, even with the right proof */
    for (int i = 0; i < (int)SLB_MAINT_FAIL_LIMIT; i++) {
        CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, t + 100 + i), BLE_CONN_PHONE);
        maint_auth(pub, true, a);
        ble_node_on_phone_rx(&node, a, sizeof(a), t + 100 + i);
        CHECK_EQ(ph_rx[1], SLP_RESULT_DENIED);
        ble_node_on_phone_disconnect(&node, t + 100 + i);
    }
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, t + 200), BLE_CONN_PHONE);
    maint_auth(pub, false, a);
    ble_node_on_phone_rx(&node, a, sizeof(a), t + 200);
    CHECK_EQ(ph_rx[1], SLP_RESULT_DENIED);
    ble_node_on_phone_disconnect(&node, t + 210);
    t += 200 + SLB_MAINT_BLOCK_MS;
    ble_node_maint_window(&node, t);
    CHECK_EQ(ble_node_on_connect(&node, PHONE_ADDR, t), BLE_CONN_PHONE);
    maint_auth(pub, false, a);
    ble_node_on_phone_rx(&node, a, sizeof(a), t);
    CHECK_EQ(ph_rx[1], SLP_RESULT_OK);

    /* phone OTA data in the session: STALE without an OTA_BEGIN */
    uint8_t d[8] = { SLB_PH_OTA_DATA, 7, 0, 0, 0, 0, 0, 0xAA };
    ble_node_on_phone_rx(&node, d, sizeof(d), t + 10);
    CHECK_EQ(ph_rx[0], SLB_PH_OTA_ACK);
    CHECK_EQ(ph_rx[7], SLB_OTA_ACK_STALE);
    cur_ops = &ops;
}

/* Integration test only. The JS mock supplies complete PHONE_RX writes.
 * Emit one PHONE_TX notification per line, using the test keys above. */
static int phone_pipe(void)
{
    static const uint8_t version[4] = {1, 3, 0, 0};
    cur_ops = &ops_phone;
    v11_boot(true, version, false);
    hal_host.unix_time = 0;
    char line[514];
    uint32_t now = 1;
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\r\n")] = 0;
        ph_rx_len = 0;
        if (!strcmp(line, "setup")) {
            ble_node_maint_window(&node, now);
        } else if (!strncmp(line, "clock ", 6)) {
            hal_host.unix_time = (uint32_t)strtoul(line + 6, NULL, 10);
        } else if (!strcmp(line, "connect")) {
            ble_node_phone_wake(&node, now);
            if (ble_node_on_connect(&node, PHONE_ADDR, now) == BLE_CONN_GATEWAY)
                ble_node_install_to_phone(&node, now);
        } else if (!strcmp(line, "disconnect")) {
            ble_node_on_phone_disconnect(&node, now);
        } else {
            uint8_t in[256];
            size_t n;
            if (strlen(line) > 512 || strlen(line) % 2 || strspn(line, "0123456789abcdef") != strlen(line)) return 2;
            unhex(line, in, &n);
            ble_node_on_phone_rx(&node, in, n, now);
        }
        for (size_t i = 0; i < ph_rx_len; i++) printf("%02x", ph_rx[i]);
        putchar('\n');
        fflush(stdout);
        now += 10;
    }
    return unit_failures != 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--phone-pipe")) return phone_pipe();
    printf("ble tests\n");
    RUN(test_link_adv_tiers);
    RUN(test_link_primary_window_and_backup);
    RUN(test_link_auth_timeout_and_low_batt);
    RUN(test_node_auth_heartbeat_command);
    RUN(test_node_offline_card_and_reconnect);
    RUN(test_node_group_and_rebind);
    RUN(test_node_auth_failures);
    RUN(test_node_install_mode);
    RUN(test_node_phone_key);
    RUN(test_node_phone_offline);
    RUN(test_phone_vector);
    RUN(test_adv_vector);
    RUN(test_v11_vectors);
    RUN(test_v11_queries);
    RUN(test_v11_experience_mode);
    RUN(test_v11_factory_reset);
    RUN(test_v11_ota);
    RUN(test_v11_ota_rollback_and_bad_hash);
    RUN(test_phone_parts);
    RUN(test_phone_relay_parts);
    RUN(test_phone_reset_parts);
    RUN(test_phone_field_proof);
    RUN(test_phone_only);
    RUN(test_phone_time);
    RUN(test_replay_after_power_loss);
    RUN(test_v11_maint_relay);
    UNIT_DONE();
}
