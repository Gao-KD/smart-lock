/*
 * BLE lock main loop logic (app/lock_main_ble.c) with simulated hardware
 * and a fake gateway: card, keypad, bell, door inputs and the wake-up
 * schedule the EFR32 port sleeps on.
 */
#include <string.h>

#include "hal_host.h"
#include "lock_main_ble.h"
#include "slp/app.h"
#include "slp/ble.h"
#include "slp/crypto_host.h"
#include "slp/frame.h"
#include "slp/secure.h"
#include "unit.h"

#define K_LINK   1u
#define K_APP    2u
#define LOCK_EUI 0x5A00000000010101ull
#define GW_EUI   0x6A00000000000101ull

static const uint8_t GW_ADDR[6] = { 1, 1, 1, 1, 1, 0xC1 };
static const char MAP[KP_CHANNELS] = { '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '#', 'B', 0, 0, 0 };

static struct {
    uint8_t  frames[16][SLP_MAX_FRAME_LEN];
    size_t   lens[16];
    int      n;
    uint16_t adv_ms;
    uint8_t  adv_allow;
    unsigned feedback;
    int      feedback_calls;
} fk;

static void f_send(void *c, const uint8_t *f, size_t n)
{
    (void)c;
    if (fk.n < 16) {
        memcpy(fk.frames[fk.n], f, n);
        fk.lens[fk.n++] = n;
    }
}
static void f_adv(void *c, uint16_t ms, uint8_t allow, const uint8_t *d, size_t n)
{
    (void)c; (void)d; (void)n;
    fk.adv_ms = ms;
    fk.adv_allow = allow;
}
static void f_disc(void *c) { (void)c; }
static void f_params(void *c, uint16_t i, uint16_t l, uint16_t t) { (void)c; (void)i; (void)l; (void)t; }
static void f_ph_send(void *c, const uint8_t *d, size_t n) { (void)c; (void)d; (void)n; }
static void f_ph_disc(void *c) { (void)c; }
static void f_feedback(void *c, unsigned a)
{
    (void)c;
    fk.feedback |= a;
    fk.feedback_calls++;
}

static const ble_node_ops_t ops = { .send = f_send, .adv = f_adv, .disconnect = f_disc, .conn_params = f_params,
                                    .phone_send = f_ph_send, .phone_disconnect = f_ph_disc };
static const lock_main_hooks_t hooks = { .keypad_feedback = f_feedback };
static lock_main_t m;
static uint32_t gw_fc = 100;

static void gw_send(uint8_t type, uint8_t seq, const uint8_t *pl, size_t plen, uint32_t now)
{
    slp_frame_t f = { .type = type, .security = true, .seq = seq, .pan_id = SLB_PAN, .dst_mode = SLP_ADDR_NONE,
                      .src_mode = SLP_ADDR_NONE, .frame_counter = ++gw_fc, .key_id = SLP_KEY_LINK,
                      .payload = pl, .payload_len = plen };
    uint8_t buf[SLP_MAX_FRAME_LEN];
    size_t n;
    CHECK_EQ(slp_frame_encode_secure(K_LINK, GW_EUI, &f, buf, sizeof(buf), &n), SLP_OK);
    ble_node_on_rx(&m.node, buf, n, now);
}

/* Decrypts the lock's uplink i; returns its app command (0 if not DATA). */
static uint8_t uplink(int i, uint8_t *seq)
{
    uint8_t buf[SLP_MAX_FRAME_LEN], msg[SLP_MAX_FRAME_LEN];
    slp_frame_t f;
    memcpy(buf, fk.frames[i], fk.lens[i]);
    if (slp_frame_decode(buf, fk.lens[i], &f) != SLP_OK || slp_frame_open_secure(K_LINK, LOCK_EUI, buf, &f) != SLP_OK
        || f.type != SLP_FT_DATA) {
        return 0;
    }
    *seq = f.seq;
    memcpy(msg, f.payload, f.payload_len);
    uint32_t upseq;
    size_t plain;
    if (slp_app_open_up(K_APP, LOCK_EUI, msg, f.payload_len, &upseq, &plain) != SLP_OK) return 0;
    slp_app_reader_t r;
    slp_app_hdr_t h;
    slp_app_parse(&r, msg + 4, plain, &h);
    return h.cmd;
}

static void setup(void)
{
    static const uint8_t kl[] = "link-key-0123456", ka[] = "app--key-0123456";
    hal_host_reset();
    hal_host.battery_mv = 5800;
    slp_host_key_set(K_LINK, kl);
    slp_host_key_set(K_APP, ka);
    slp_host_key_set(HAL_HOST_APP_KEY, ka);
    memset(&fk, 0, sizeof(fk));
    lock_main_init(&m, &ops, NULL, &hooks, NULL, LOCK_EUI, K_LINK, K_APP, 7, 0, MAP, 0);
    ble_gw_t g = { GW_EUI, { 1, 1, 1, 1, 1, 0xC1 }, SLB_ROLE_PRIMARY };
    ble_node_bind(&m.node, &g, 1, 0);
}

/* Gateway connects and answers AUTH_REQ; then ACKs whatever the lock sends. */
static void connect_gateway(uint32_t now)
{
    fk.n = 0;
    CHECK_EQ(ble_node_on_connect(&m.node, GW_ADDR, now), BLE_CONN_GATEWAY);
    uint8_t buf[SLP_MAX_FRAME_LEN];
    slp_frame_t f;
    memcpy(buf, fk.frames[0], fk.lens[0]);
    CHECK_EQ(slp_frame_decode(buf, fk.lens[0], &f), SLP_OK);
    CHECK_EQ(slp_frame_open_secure(K_LINK, LOCK_EUI, buf, &f), SLP_OK);
    uint8_t rsp[SLB_AUTH_RSP_LEN] = { SLB_MAC_AUTH_RSP };
    memcpy(rsp + 1, f.payload + 1, 8);
    rsp[9] = 0x00; rsp[10] = 0x10; rsp[11] = 0x5E; rsp[12] = 0x66;
    rsp[13] = SLB_ROLE_PRIMARY;
    gw_send(SLP_FT_MAC_CMD, 1, rsp, sizeof(rsp), now + 5);
    CHECK(ble_node_ready(&m.node));
}

static void ack_all(uint32_t now)
{
    for (int i = 0; i < fk.n; i++) {
        uint8_t seq;
        if (uplink(i, &seq)) {
            uint8_t pl[4] = { 0x00, 0x10, 0x5E, 0x66 };
            gw_send(SLP_FT_ACK, seq, pl, 4, now);
        }
    }
    fk.n = 0;
}

static void test_boot_advertises_for_primary(void)
{
    setup();
    uint32_t next = lock_main_tick(&m, 10);
    CHECK(fk.adv_ms > 0);
    CHECK(fk.adv_allow & SLB_ROLE_PRIMARY);
    CHECK(next > 10 && next <= 10 + LOCK_MAIN_BATT_PERIOD_MS);
    CHECK_EQ(m.app.batt_level, SLP_BATT_OK);
}

static void test_card_goes_up(void)
{
    setup();
    lock_main_tick(&m, 10);
    connect_gateway(100);
    lock_main_tick(&m, 200);
    ack_all(210); /* BOOT heartbeat */
    lock_main_card(&m, (const uint8_t *)"\xDE\xAD\xBE\xEF", 4, 1000);
    CHECK_EQ(m.cards, 1u);
    CHECK_EQ(hal_host.last_ind, HAL_IND_DENIED); /* unknown card */
    int found = 0;
    for (int i = 0; i < fk.n; i++) {
        uint8_t seq;
        if (uplink(i, &seq) == SLP_EVT_ACCESS) found++;
    }
    CHECK_EQ(found, 1);
}

static void test_keypad_and_bell(void)
{
    setup();
    lock_main_tick(&m, 10);
    uint32_t t = 1000;
    /* first touch opens the phone window and lights the backlight */
    lock_main_keys(&m, 1u << 1, t);
    lock_main_keys(&m, 0, t + 50);
    CHECK(fk.feedback & KP_WAKE);
    CHECK((int32_t)(m.node.phone_until - t) > 0);
    CHECK(fk.adv_allow & SLB_ALLOW_PHONE);
    const unsigned keys[] = { 2, 3, 4, 5, 6, 11 };
    for (unsigned i = 0; i < 6; i++) {
        t += 200;
        lock_main_keys(&m, (uint16_t)(1u << keys[i]), t);
        lock_main_keys(&m, 0, t + 50);
    }
    CHECK_EQ(m.keypad_entries, 1u);
    CHECK_EQ(hal_host.key_beeps, 7); /* every digit and the '#' */
    CHECK(m.app.evq_count >= 1); /* denied attempt recorded, waiting for the link */
    uint8_t before = m.app.evq_count;
    lock_main_keys(&m, 1u << 12, t + 500);
    CHECK_EQ(m.bells, 1u);
    CHECK_EQ(hal_host.key_beeps, 7); /* the bell has its own sound */
    CHECK_EQ(m.app.evq_count, before + 1);
    /* wake-up schedule covers the keypad idle timeout */
    uint32_t next = lock_main_tick(&m, t + 600);
    CHECK((int32_t)(next - (t + 600)) <= (int32_t)KP_IDLE_MS);
}

static void test_inputs(void)
{
    setup();
    lock_main_input(&m, LOCK_IN_DOOR, true, 100);
    CHECK(m.app.door_open);
    lock_main_input(&m, LOCK_IN_DOOR, false, 5000);
    CHECK(!m.app.door_open);
    lock_main_input(&m, LOCK_IN_DOUBLE_LOCK, true, 6000);
    CHECK(m.app.core.double_locked);
    uint8_t before = m.app.evq_count;
    lock_main_input(&m, LOCK_IN_TAMPER, true, 7000);
    CHECK(m.app.evq_count > before);
    /* short press: 3 min maintenance window, no alarm */
    before = m.app.evq_count;
    lock_main_input(&m, LOCK_IN_SETUP_KEY, true, 8000);
    lock_main_input(&m, LOCK_IN_SETUP_KEY, false, 8300);
    CHECK((int32_t)(m.node.phone_until - (8300 + SLB_MAINT_WINDOW_MS - 1)) >= 0);
    CHECK_EQ(m.app.evq_count, before);
}

/* 17.4: held 10 s. Bound: alarm 8, no reset. Install mode: trial data cleared. */
static void test_setup_key_long_press(void)
{
    setup();
    CHECK(!m.app.install_mode);
    uint8_t before = m.app.evq_count;
    lock_main_input(&m, LOCK_IN_SETUP_KEY, true, 1000);
    uint32_t next = lock_main_tick(&m, 1000);
    CHECK((int32_t)(next - (1000 + LOCK_MAIN_SETUP_LONG_MS)) <= 0);
    lock_main_tick(&m, 1000 + LOCK_MAIN_SETUP_LONG_MS);
    CHECK(m.app.evq_count > before);
    CHECK_EQ(m.app.evq[(m.app.evq_head + m.app.evq_count - 1) % LOCK_EVT_QUEUE].type, SLP_EVT_ALARM);
    CHECK((int32_t)(m.node.phone_until - (1000 + LOCK_MAIN_SETUP_LONG_MS)) > 0);
    uint8_t after = m.app.evq_count;
    lock_main_input(&m, LOCK_IN_SETUP_KEY, false, 12000); /* release: not a second action */
    lock_main_tick(&m, 12000);
    CHECK_EQ(m.app.evq_count, after);

    /* install mode: records and settings go */
    ble_node_bind(&m.node, NULL, 0, 13000);
    CHECK(m.app.install_mode);
    m.app.cfg.volume = 0;
    lock_main_input(&m, LOCK_IN_SETUP_KEY, true, 14000);
    lock_main_tick(&m, 14000 + LOCK_MAIN_SETUP_LONG_MS);
    CHECK_EQ(m.app.evq_count, 0);
    CHECK(m.app.cfg.volume != 0);
}

static void test_low_battery_checked_periodically(void)
{
    setup();
    lock_main_tick(&m, 10);
    CHECK_EQ(m.app.batt_level, SLP_BATT_OK);
    hal_host.battery_mv = 3900;
    lock_main_tick(&m, 1000); /* not due yet */
    CHECK_EQ(m.app.batt_level, SLP_BATT_OK);
    lock_main_tick(&m, 10 + LOCK_MAIN_BATT_PERIOD_MS);
    CHECK_EQ(m.app.batt_level, SLP_BATT_CRITICAL);
}

int main(void)
{
    printf("lock main (BLE) tests\n");
    RUN(test_boot_advertises_for_primary);
    RUN(test_card_goes_up);
    RUN(test_keypad_and_bell);
    RUN(test_inputs);
    RUN(test_setup_key_long_press);
    RUN(test_low_battery_checked_periodically);
    UNIT_DONE();
}
