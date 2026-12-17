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
static void f_bind(void *c, const ble_gw_t *g, uint8_t n) { (void)c; memcpy(fk.bound, g, n * sizeof(*g)); fk.nbound = n; }

static const ble_node_ops_t ops = { .send = f_send, .adv = f_adv, .disconnect = f_disc,
                                    .conn_params = f_params, .persist_binding = f_bind };

/* phone side */
static uint8_t ph_rx[64];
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

int main(void)
{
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
    UNIT_DONE();
}
