/*
 * Lock firmware, BLE edition, on the EFR32FG28 mainboard
 * (docs/hardware/ble/lock-board.md). Glue only: Bluetooth stack events and
 * board interrupts go into the portable main loop logic
 * (app/lock_main_ble.c), which is the same code the host tests run; the
 * BLE node's operations (ble_node_ops_t) are carried out on the Silicon Labs
 * Bluetooth stack here.
 *
 *   - one advertising set; connectable ADV_IND with the SLB payload; the
 *     Filter Accept List holds the bound gateways the link manager allows
 *     right now (primary only, or primary + backup), or is off while the
 *     phone-key window is open;
 *   - two peripheral connections: the gateway (SLB RX/TX) and at most one
 *     phone (PHONE_RX/TX);
 *   - frame counter bound and gateway binding in NVM3;
 *   - between events the chip sleeps in EM2 (power_manager); a sleeptimer
 *     wakes it when lock_main_tick says.
 *
 * Simplicity Studio: "Bluetooth - SoC Empty" for EFR32FG28B322F1024IM68,
 * replace its app.c with this file; components and files: README.md.
 */
#include <stdio.h>
#include <string.h>

#include "board.h"
#include "fm17550.h"
#include "gatt_db.h"
#include "hal.h"
#include "hal_efr32.h"
#include "lock_main_ble.h"
#include "periph_efr32.h"
#include "sl_bt_api.h"
#include "sl_sleeptimer.h"
#include "slp/ble.h"

void crypto_psa_set_active_slot(uint8_t slot);

#define NO_CONN 0xFFu
#define NFC_POLL_MS 500u /* bench only: used while the board has no LPCD table */

/* LPCD register writes for this board's coil and panel, from bring-up
 * (FM17550 datasheet, LPCD chapter). Empty: poll mode (bench only, ~0.4 mA). */
static const fm_reg_write_t lpcd_writes[] = { { 0, 0 } };
static const fm_lpcd_cfg_t lpcd = { lpcd_writes, 0 };

static lock_main_t lm;
static fm17550_t nfc;
static bool nfc_ok;
static uint8_t adv_set = 0xFF;
static uint8_t gw_conn = NO_CONN, ph_conn = NO_CONN;

/* Notifications sent before the peer has subscribed (CCCD) would be lost:
 * the AUTH_REQ goes out right at connection, while the gateway is still
 * discovering the service. Hold up to TX_HOLD values per connection and send
 * them when the peer enables notifications (docs/ble/lock-protocol.md). */
#define TX_HOLD 2u
typedef struct {
    bool    on;
    uint8_t n;
    uint8_t len[TX_HOLD];
    uint8_t d[TX_HOLD][SLP_MAX_FRAME_LEN + 1u];
} tx_hold_t;
static tx_hold_t gw_tx, ph_tx, new_tx;
static uint8_t new_conn = NO_CONN; /* connection being opened */

static void tx_send(tx_hold_t *h, uint8_t conn, uint16_t attr, const uint8_t *d, size_t n)
{
    if (h->on) {
        (void)sl_bt_gatt_server_send_notification(conn, attr, n, d);
    } else if (h->n < TX_HOLD && n <= sizeof(h->d[0])) {
        memcpy(h->d[h->n], d, n);
        h->len[h->n++] = (uint8_t)n;
    }
}

static void tx_subscribed(tx_hold_t *h, uint8_t conn, uint16_t attr, bool on)
{
    h->on = on;
    if (!on) return;
    for (uint8_t i = 0; i < h->n; i++) {
        (void)sl_bt_gatt_server_send_notification(conn, attr, h->len[i], h->d[i]);
    }
    h->n = 0;
}
static volatile uint32_t pending_inputs;
static volatile bool timer_fired;
static sl_sleeptimer_timer_handle_t wake_timer;
static bd_addr accept[SLB_MAX_GW];
static uint8_t n_accept;
static uint32_t nfc_poll_at;
static bool started;

typedef struct {
    ble_gw_t gw[SLB_MAX_GW];
    uint8_t  n;
} binding_nvm_t;

/* ---------------- ble_node_ops_t on the Silicon Labs stack ---------------- */

static void op_send(void *ctx, const uint8_t *f, size_t n)
{
    (void)ctx;
    if (gw_conn != NO_CONN) {
        tx_send(&gw_tx, gw_conn, gattdb_slb_tx, f, n);
    } else if (new_conn != NO_CONN) {
        tx_send(&new_tx, new_conn, gattdb_slb_tx, f, n);
    }
}

static void accept_list_set(uint8_t allow)
{
    for (uint8_t i = 0; i < n_accept; i++) {
        (void)sl_bt_accept_list_remove_device_by_address(accept[i], sl_bt_gap_public_address);
    }
    n_accept = 0;
    const ble_link_t *l = &lm.node.link;
    for (uint8_t i = 0; i < l->ngw && n_accept < SLB_MAX_GW; i++) {
        if (l->gw[i].role & allow) {
            memcpy(accept[n_accept].addr, l->gw[i].addr, 6);
            (void)sl_bt_accept_list_add_device_by_address(accept[n_accept], sl_bt_gap_public_address);
            n_accept++;
        }
    }
}

static void op_adv(void *ctx, uint16_t interval_ms, uint8_t allow, const uint8_t *data, size_t len)
{
    (void)ctx;
    (void)sl_bt_advertiser_stop(adv_set);
    if (interval_ms == 0 || !data) {
        return;
    }
    bool phone = (allow & SLB_ALLOW_PHONE) != 0;
    accept_list_set(allow);
    (void)sl_bt_advertiser_configure(adv_set, phone ? 0 : SL_BT_ADVERTISER_USE_FILTER_FOR_CONNECTION_REQUESTS);
    uint32_t units = (uint32_t)interval_ms * 8u / 5u; /* 0.625 ms */
    (void)sl_bt_advertiser_set_timing(adv_set, units, units + units / 8u, 0, 0);
    (void)sl_bt_legacy_advertiser_set_data(adv_set, sl_bt_advertiser_advertising_data_packet, len, data);
    (void)sl_bt_legacy_advertiser_start(adv_set, sl_bt_legacy_advertiser_connectable);
}

static void op_disconnect(void *ctx)
{
    (void)ctx;
    if (gw_conn != NO_CONN) (void)sl_bt_connection_close(gw_conn);
}

static void op_conn_params(void *ctx, uint16_t interval_ms, uint16_t latency, uint16_t supervision_ms)
{
    (void)ctx;
    if (gw_conn == NO_CONN) return;
    uint16_t iv = (uint16_t)(interval_ms * 4u / 5u); /* 1.25 ms */
    (void)sl_bt_connection_set_parameters(gw_conn, iv, iv, latency, (uint16_t)(supervision_ms / 10u), 0, 0xFFFF);
}

static void op_persist_txctr(void *ctx, uint32_t v)
{
    (void)ctx;
    (void)hal_nvm_write(BOARD_NVM_TXCTR, &v, sizeof(v));
}

static int op_persist_binding(void *ctx, const ble_gw_t *gws, uint8_t n)
{
    (void)ctx;
    binding_nvm_t b;
    memset(&b, 0, sizeof(b));
    b.n = n > SLB_MAX_GW ? SLB_MAX_GW : n;
    if (gws && b.n) memcpy(b.gw, gws, b.n * sizeof(ble_gw_t));
    return hal_nvm_write(BOARD_NVM_BLE_BINDING, &b, sizeof(b));
}

static void op_log(void *ctx, const char *msg)
{
    (void)ctx;
    printf("[%lu] %s\n", (unsigned long)hal_millis(), msg);
}

static void op_phone_send(void *ctx, const uint8_t *d, size_t n)
{
    (void)ctx;
    if (ph_conn != NO_CONN) {
        tx_send(&ph_tx, ph_conn, gattdb_slb_phone_tx, d, n);
    } else if (new_conn != NO_CONN) {
        tx_send(&new_tx, new_conn, gattdb_slb_phone_tx, d, n);
    }
}

static void op_phone_disconnect(void *ctx)
{
    (void)ctx;
    if (ph_conn != NO_CONN) (void)sl_bt_connection_close(ph_conn);
}

static const ble_node_ops_t ops = {
    .send = op_send, .adv = op_adv, .disconnect = op_disconnect, .conn_params = op_conn_params,
    .persist_txctr = op_persist_txctr, .persist_binding = op_persist_binding, .log = op_log,
    .phone_send = op_phone_send, .phone_disconnect = op_phone_disconnect,
};

/* ---------------- board hooks ---------------- */

static void keypad_feedback(void *ctx, unsigned a)
{
    (void)ctx;
    if (a & KP_WAKE) hal_efr32_power(HAL_RAIL_BACKLIGHT, true);
    if (a & KP_TIMEOUT) hal_efr32_power(HAL_RAIL_BACKLIGHT, false);
}

static const lock_main_hooks_t hooks = { .keypad_feedback = keypad_feedback, .log = op_log };

static void on_input(hal_efr32_input_t in) { pending_inputs |= 1u << in; } /* ISR */

static void on_timer(sl_sleeptimer_timer_handle_t *h, void *data)
{
    (void)h;
    (void)data;
    timer_fired = true;
}

static void nfc_arm(void)
{
    if (nfc_ok && fm17550_lpcd_arm(&nfc, &lpcd) != FM_OK) {
        nfc_poll_at = hal_millis() + NFC_POLL_MS; /* no LPCD table yet: poll */
    }
}

static void nfc_read(uint32_t now)
{
    if (!nfc_ok) return;
    uint8_t uid[FM_UID_MAX], len = 0, sak = 0;
    fm17550_field(&nfc, true);
    fm_status_t st = fm17550_read_uid(&nfc, uid, &len, &sak);
    fm17550_field(&nfc, false);
    if (st == FM_OK) {
        lock_main_card(&lm, uid, len, now);
    } else if (st == FM_ERR_COLL) {
        hal_indicate(HAL_IND_DENIED); /* two cards: present one */
    }
    nfc_arm();
}

static void handle_inputs(uint32_t now)
{
    uint32_t in = pending_inputs;
    pending_inputs = 0;
    if (in & (1u << HAL_IN_KEYPAD)) {
        uint16_t bitmap;
        if (periph_keypad_read(&bitmap) == 0) lock_main_keys(&lm, bitmap, now);
    }
    if (in & (1u << HAL_IN_NFC)) nfc_read(now);
    if (in & (1u << HAL_IN_DOOR)) lock_main_input(&lm, LOCK_IN_DOOR, hal_efr32_input_active(HAL_IN_DOOR), now);
    if (in & (1u << HAL_IN_DOUBLE_LOCK)) {
        lock_main_input(&lm, LOCK_IN_DOUBLE_LOCK, hal_efr32_input_active(HAL_IN_DOUBLE_LOCK), now);
    }
    if (in & (1u << HAL_IN_TAMPER)) lock_main_input(&lm, LOCK_IN_TAMPER, hal_efr32_input_active(HAL_IN_TAMPER), now);
    if (in & (1u << HAL_IN_MECH_KEY)) {
        lock_main_input(&lm, LOCK_IN_MECH_KEY, hal_efr32_input_active(HAL_IN_MECH_KEY), now);
    }
    if (in & (1u << HAL_IN_SETUP_KEY)) {
        lock_main_input(&lm, LOCK_IN_SETUP_KEY, hal_efr32_input_active(HAL_IN_SETUP_KEY), now);
    }
    /* HAL_IN_FINGER / HAL_IN_PRESENCE: module drivers follow the module choice */
}

static void run(void)
{
    if (!started) return;
    uint32_t now = hal_millis();
    handle_inputs(now);
    if (nfc_poll_at && (int32_t)(now - nfc_poll_at) >= 0) {
        nfc_poll_at = 0;
        nfc_read(now);
    }
    uint32_t next = lock_main_tick(&lm, now);
    if (nfc_poll_at && (int32_t)(nfc_poll_at - next) < 0) next = nfc_poll_at;
    uint32_t delay = (int32_t)(next - now) > 0 ? next - now : 1u;
    (void)sl_sleeptimer_restart_timer_ms(&wake_timer, delay, on_timer, NULL, 0, 0);
}

static void start(void)
{
    uint8_t slot = 0;
    uint32_t txctr = 0;
    binding_nvm_t b;
    (void)hal_nvm_read(BOARD_NVM_KEY_SLOT, &slot, sizeof(slot));
    (void)hal_nvm_read(BOARD_NVM_TXCTR, &txctr, sizeof(txctr));
    crypto_psa_set_active_slot(slot);

    uint32_t seed = 0;
    size_t got = 0;
    (void)sl_bt_system_get_random_data(sizeof(seed), sizeof(seed), &got, (uint8_t *)&seed);

    static const char keymap[KP_CHANNELS] = BOARD_KEYMAP;
    uint32_t now = hal_millis();
    lock_main_init(&lm, &ops, NULL, &hooks, NULL, hal_efr32_eui(), BOARD_KEY_ID_LINK(slot), BOARD_KEY_ID_APP(slot),
                   seed | 1u, txctr, keymap, now);
    if (hal_nvm_read(BOARD_NVM_BLE_BINDING, &b, sizeof(b)) == 0 && b.n > 0 && b.n <= SLB_MAX_GW) {
        for (uint8_t i = 0; i < b.n; i++) {
            ble_node_set_group_keys(&lm.node, i, BOARD_KEY_ID_BLE_GRP_LINK(i), BOARD_KEY_ID_BLE_GRP_APP(i));
        }
        ble_node_bind(&lm.node, b.gw, b.n, now);
    }
    hal_efr32_led_unbound(b.n == 0);
    started = true;
    run();
}

/* ---------------- Silicon Labs application hooks ---------------- */

void app_init(void)
{
    hal_efr32_init(on_input);
    periph_keypad_init();
    hal_efr32_power(HAL_RAIL_NFC, true); /* the reader lives in LPCD, ~10 uA */
    nfc_ok = fm17550_init(&nfc, periph_nfc_bus()) == FM_OK;
    if (!nfc_ok) printf("FM17550 not found\n");
    nfc_arm();
}

void app_process_action(void)
{
    if (pending_inputs || timer_fired) {
        timer_fired = false;
        run();
    }
}

void sl_bt_on_event(sl_bt_msg_t *evt)
{
    uint32_t now = hal_millis();
    switch (SL_BT_MSG_ID(evt->header)) {
    case sl_bt_evt_system_boot_id: {
        uint16_t mtu;
        int16_t pmin, pmax;
        (void)sl_bt_gatt_server_set_max_mtu(247, &mtu);
        (void)sl_bt_system_set_tx_power(-100, 60, &pmin, &pmax); /* <= +6 dBm, set per antenna report */
        (void)sl_bt_advertiser_create_set(&adv_set);
        start();
        return;
    }
    case sl_bt_evt_connection_opened_id: {
        const sl_bt_evt_connection_opened_t *e = &evt->data.evt_connection_opened;
        /* The node answers from inside on_connect (AUTH_REQ to a gateway, the
         * challenge to a phone): hold those until we know which it is. */
        memset(&new_tx, 0, sizeof(new_tx));
        new_conn = e->connection;
        ble_conn_kind_t kind = ble_node_on_connect(&lm.node, e->address.addr, now);
        new_conn = NO_CONN;
        switch (kind) {
        case BLE_CONN_GATEWAY:
            gw_conn = e->connection;
            gw_tx = new_tx;
            break;
        case BLE_CONN_PHONE:
            ph_conn = e->connection;
            ph_tx = new_tx;
            break;
        default:               (void)sl_bt_connection_close(e->connection); break;
        }
        break;
    }
    case sl_bt_evt_connection_closed_id: {
        uint8_t h = evt->data.evt_connection_closed.connection;
        if (h == gw_conn) {
            gw_conn = NO_CONN;
            ble_node_on_disconnect(&lm.node, now);
        } else if (h == ph_conn) {
            ph_conn = NO_CONN;
            ble_node_on_phone_disconnect(&lm.node, now);
        }
        break;
    }
    case sl_bt_evt_gatt_server_characteristic_status_id: {
        const sl_bt_evt_gatt_server_characteristic_status_t *e = &evt->data.evt_gatt_server_characteristic_status;
        if (e->status_flags != sl_bt_gatt_server_client_config) break;
        bool on = (e->client_config_flags & sl_bt_gatt_notification) != 0;
        if (on && e->connection == gw_conn && ph_conn == NO_CONN && !gw_tx.on &&
            e->characteristic == gattdb_slb_phone_tx && ble_node_install_pending(&lm.node)) {
            ph_conn = gw_conn;
            gw_conn = NO_CONN;
            memset(&gw_tx, 0, sizeof(gw_tx));
            memset(&ph_tx, 0, sizeof(ph_tx));
            ble_node_install_to_phone(&lm.node, now);
        }
        if (e->characteristic == gattdb_slb_tx && e->connection == gw_conn) {
            tx_subscribed(&gw_tx, gw_conn, gattdb_slb_tx, on);
        } else if (e->characteristic == gattdb_slb_phone_tx && e->connection == ph_conn) {
            tx_subscribed(&ph_tx, ph_conn, gattdb_slb_phone_tx, on);
        }
        break;
    }
    case sl_bt_evt_gatt_server_attribute_value_id: {
        const sl_bt_evt_gatt_server_attribute_value_t *e = &evt->data.evt_gatt_server_attribute_value;
        if (e->attribute == gattdb_slb_rx && e->connection == gw_conn) {
            ble_node_on_rx(&lm.node, e->value.data, e->value.len, now);
        } else if (e->attribute == gattdb_slb_phone_rx && e->connection == ph_conn) {
            ble_node_on_phone_rx(&lm.node, e->value.data, e->value.len, now);
        }
        break;
    }
    default:
        return;
    }
    run();
}
