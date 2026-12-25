/* Zephyr Bluetooth peripheral for the nRF54L15 lock, see ble_periph.h. */
#include "ble_periph.h"

#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/random/random.h>

#include "board.h"
#include "console.h"
#include "hal.h"
#include "slp/ble.h"

#define RX_MAX    244u /* characteristic value length, as on EFR32 (gatt_configuration.btconf) */
#define PHONE_MAX (SLP_MAX_FRAME_LEN + 1u)

/* 5a1bXXXX-8f2c-4b6e-9d3a-6c0e5b7a1f00 (SLB_UUID_BASE with the 16-bit id) */
#define SLB_UUID(id) BT_UUID_128_ENCODE(0x5a1b0000u | (id), 0x8f2c, 0x4b6e, 0x9d3a, 0x6c0e5b7a1f00ull)

static const struct bt_uuid_128 uuid_svc = BT_UUID_INIT_128(SLB_UUID(SLB_UUID_SERVICE));
static const struct bt_uuid_128 uuid_rx = BT_UUID_INIT_128(SLB_UUID(SLB_UUID_RX));
static const struct bt_uuid_128 uuid_tx = BT_UUID_INIT_128(SLB_UUID(SLB_UUID_TX));
static const struct bt_uuid_128 uuid_ph_rx = BT_UUID_INIT_128(SLB_UUID(SLB_UUID_PHONE_RX));
static const struct bt_uuid_128 uuid_ph_tx = BT_UUID_INIT_128(SLB_UUID(SLB_UUID_PHONE_TX));

static lock_main_t *lm;
static void (*wake)(void);
static struct bt_conn *gw_conn, *ph_conn, *new_conn;
static bool advertising;
static atomic_t links; /* peripheral connections open */
/* last advertising request from the node: restarted after a connection
 * (connectable advertising stops when a central connects) */
static uint16_t adv_ms;
static uint8_t adv_allow;
static uint8_t adv_buf[SLB_ADV_LEN];

/* ---------------- event queue (stack callbacks -> main loop) ---------------- */

typedef enum { Q_CONNECTED, Q_DISCONNECTED, Q_WRITE, Q_CCC, Q_RECYCLED } qtype_t;
typedef struct {
    uint8_t         type;
    uint8_t         len;
    uint8_t         reason;
    uint8_t         which; /* Q_WRITE: 0 = RX, 1 = PHONE_RX */
    struct bt_conn *conn;  /* Q_CONNECTED holds a reference until Q_DISCONNECTED */
    uint8_t         addr[6];
    uint8_t         d[PHONE_MAX];
} qevt_t;
K_MSGQ_DEFINE(evq, sizeof(qevt_t), 8, 4);
static atomic_t q_drops;

static bool q_put(const qevt_t *e)
{
    if (k_msgq_put(&evq, e, K_NO_WAIT) != 0) {
        atomic_inc(&q_drops);
        return false;
    }
    if (wake) wake();
    return true;
}

/* ---------------- GATT service ---------------- */

static ssize_t on_write(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, uint16_t len,
                        uint16_t offset, uint8_t flags)
{
    ARG_UNUSED(flags);
    if (offset || len > (attr->user_data ? PHONE_MAX : SLP_MAX_FRAME_LEN)) return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    qevt_t e = {.type = Q_WRITE, .conn = conn, .len = (uint8_t)len, .which = attr->user_data ? 1 : 0};
    memcpy(e.d, buf, len);
    (void)q_put(&e);
    return len;
}

static void on_ccc(const struct bt_gatt_attr *attr, uint16_t value)
{
    ARG_UNUSED(attr);
    ARG_UNUSED(value);
    qevt_t e = {.type = Q_CCC};
    (void)q_put(&e); /* the main loop checks each link's subscription */
}

static int phone_tag = 1; /* user_data marks the phone RX characteristic */

/* fixed order, as gatt_configuration.btconf (gateways and phones discover) */
BT_GATT_SERVICE_DEFINE(slb_svc, BT_GATT_PRIMARY_SERVICE(&uuid_svc),
                       BT_GATT_CHARACTERISTIC(&uuid_rx.uuid, BT_GATT_CHRC_WRITE_WITHOUT_RESP, BT_GATT_PERM_WRITE, NULL,
                                              on_write, NULL),
                       BT_GATT_CHARACTERISTIC(&uuid_tx.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
                       BT_GATT_CCC(on_ccc, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
                       BT_GATT_CHARACTERISTIC(&uuid_ph_rx.uuid, BT_GATT_CHRC_WRITE_WITHOUT_RESP, BT_GATT_PERM_WRITE,
                                              NULL, on_write, &phone_tag),
                       BT_GATT_CHARACTERISTIC(&uuid_ph_tx.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL,
                                              NULL),
                       BT_GATT_CCC(on_ccc, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE), );

#define ATTR_TX    (&slb_svc.attrs[4])
#define ATTR_PH_TX (&slb_svc.attrs[9])

/* ---------------- notifications held until the CCCD is written ---------------- */

#define TX_HOLD 2u
typedef struct {
    uint8_t n;
    uint8_t len[TX_HOLD];
    uint8_t d[TX_HOLD][PHONE_MAX];
} tx_hold_t;
static tx_hold_t gw_tx, ph_tx, new_tx;

static void tx_send(tx_hold_t *h, struct bt_conn *conn, const struct bt_gatt_attr *attr, const uint8_t *d, size_t n)
{
    if (conn && bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
        int err = bt_gatt_notify(conn, attr, d, (uint16_t)n);
        if (err) LOG("notify failed (%d)", err);
    } else if (h->n < TX_HOLD && n <= sizeof(h->d[0])) {
        memcpy(h->d[h->n], d, n);
        h->len[h->n++] = (uint8_t)n;
    }
}

static void tx_flush(tx_hold_t *h, struct bt_conn *conn, const struct bt_gatt_attr *attr)
{
    if (!conn || !h->n || !bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) return;
    for (uint8_t i = 0; i < h->n; i++) (void)bt_gatt_notify(conn, attr, h->d[i], h->len[i]);
    h->n = 0;
}

/* ---------------- advertising ---------------- */

static void adv_stop(void)
{
    if (advertising) (void)bt_le_adv_stop();
    advertising = false;
}

static void accept_list_set(uint8_t allow)
{
    (void)bt_le_filter_accept_list_clear();
    const ble_link_t *l = &lm->node.link;
    for (uint8_t i = 0; i < l->ngw && i < SLB_MAX_GW; i++) {
        if (!(l->gw[i].role & allow)) continue;
        bt_addr_le_t a = {.type = BT_ADDR_LE_PUBLIC}; /* gateways: `bleaddr` on the gateway console */
        memcpy(a.a.val, l->gw[i].addr, 6);
        int err = bt_le_filter_accept_list_add(&a);
        if (err) LOG("accept list: error %d", err);
    }
}

/* Raw AD structures (slb_adv_build) -> bt_data entries. */
static size_t ad_parse(const uint8_t *buf, size_t len, struct bt_data *out, size_t max)
{
    size_t n = 0;
    for (size_t i = 0; i + 1 < len && n < max;) {
        uint8_t l = buf[i];
        if (l == 0 || i + 1 + l > len) break;
        out[n].type = buf[i + 1];
        out[n].data_len = (uint8_t)(l - 1);
        out[n].data = &buf[i + 2];
        n++;
        i += 1u + l;
    }
    return n;
}

static void adv_start(void)
{
    if (!adv_ms || atomic_get(&links) >= CONFIG_BT_MAX_CONN) return;
    bool phone = (adv_allow & SLB_ALLOW_PHONE) != 0;
    /* Only gateways may connect (filter accept list) unless the phone
     * window is open; a gateway already connected leaves only the phone. */
    if (!phone && gw_conn) return;
    accept_list_set(adv_allow);

    uint32_t opt = BT_LE_ADV_OPT_CONN | (phone ? 0 : BT_LE_ADV_OPT_FILTER_CONN);
    uint32_t iv = (uint32_t)adv_ms * 8u / 5u; /* 0.625 ms units */
    struct bt_le_adv_param p = BT_LE_ADV_PARAM_INIT(opt, iv, iv, NULL);
    struct bt_data ad[6];
    size_t n = ad_parse(adv_buf, SLB_ADV_LEN, ad, ARRAY_SIZE(ad));
    int err = bt_le_adv_start(&p, ad, n, NULL, 0);
    if (err == -ENOMEM) return; /* connection object not yet recycled: Q_RECYCLED retries */
    if (err) {
        LOG("advertising: error %d", err);
        return;
    }
    advertising = true;
}

/* ---------------- ble_node_ops_t ---------------- */

static void op_send(void *ctx, const uint8_t *f, size_t n)
{
    ARG_UNUSED(ctx);
    if (gw_conn) {
        tx_send(&gw_tx, gw_conn, ATTR_TX, f, n);
    } else if (new_conn) {
        tx_send(&new_tx, new_conn, ATTR_TX, f, n);
    }
}

static void op_adv(void *ctx, uint16_t interval_ms, uint8_t allow, const uint8_t *data, size_t len)
{
    ARG_UNUSED(ctx);
    adv_stop();
    adv_ms = 0;
    if (interval_ms == 0 || !data || len != SLB_ADV_LEN) return;
    memcpy(adv_buf, data, SLB_ADV_LEN); /* safe: advertising is stopped */
    adv_ms = interval_ms;
    adv_allow = allow;
    adv_start();
}

static void op_disconnect(void *ctx)
{
    ARG_UNUSED(ctx);
    if (gw_conn) (void)bt_conn_disconnect(gw_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void op_conn_params(void *ctx, uint16_t interval_ms, uint16_t latency, uint16_t supervision_ms)
{
    ARG_UNUSED(ctx);
    if (!gw_conn) return;
    uint16_t iv = (uint16_t)(interval_ms * 4u / 5u); /* 1.25 ms */
    struct bt_le_conn_param p = BT_LE_CONN_PARAM_INIT(iv, iv, latency, supervision_ms / 10u);
    (void)bt_conn_le_param_update(gw_conn, &p);
}

static void op_persist_txctr(void *ctx, uint32_t v)
{
    ARG_UNUSED(ctx);
    (void)hal_nvm_write(NVM_TXCTR, &v, sizeof(v));
}

static int op_persist_binding(void *ctx, const ble_gw_t *gws, uint8_t n)
{
    ARG_UNUSED(ctx);
    struct {
        ble_gw_t gw[SLB_MAX_GW];
        uint8_t  n;
    } b;
    memset(&b, 0, sizeof(b));
    b.n = n > SLB_MAX_GW ? SLB_MAX_GW : n;
    if (gws && b.n) memcpy(b.gw, gws, b.n * sizeof(ble_gw_t));
    /* n = 0 (factory reset): an empty record, so the console binding in the
     * identity does not come back at the next boot either */
    return hal_nvm_write(NVM_BINDING, &b, sizeof(b));
}

static void op_log(void *ctx, const char *msg)
{
    ARG_UNUSED(ctx);
    LOG("[%u] %s", (unsigned)hal_millis(), msg);
}

static void op_phone_send(void *ctx, const uint8_t *d, size_t n)
{
    ARG_UNUSED(ctx);
    if (ph_conn) {
        tx_send(&ph_tx, ph_conn, ATTR_PH_TX, d, n);
    } else if (new_conn) {
        tx_send(&new_tx, new_conn, ATTR_PH_TX, d, n);
    }
}

static void op_phone_disconnect(void *ctx)
{
    ARG_UNUSED(ctx);
    if (ph_conn) (void)bt_conn_disconnect(ph_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

const ble_node_ops_t ble_periph_ops = {
    .send = op_send, .adv = op_adv, .disconnect = op_disconnect, .conn_params = op_conn_params,
    .persist_txctr = op_persist_txctr, .persist_binding = op_persist_binding, .log = op_log,
    .phone_send = op_phone_send, .phone_disconnect = op_phone_disconnect,
};

/* ---------------- connection callbacks (Bluetooth RX thread) ---------------- */

static void cb_connected(struct bt_conn *conn, uint8_t err)
{
    if (err) return; /* advertising timed out or the connection failed to set up */
    atomic_inc(&links);
    qevt_t e = {.type = Q_CONNECTED, .conn = bt_conn_ref(conn)};
    memcpy(e.addr, bt_conn_get_dst(conn)->a.val, 6);
    if (!q_put(&e)) {
        bt_conn_unref(conn);
        (void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
    }
}

static void cb_disconnected(struct bt_conn *conn, uint8_t reason)
{
    atomic_dec(&links);
    qevt_t e = {.type = Q_DISCONNECTED, .conn = conn, .reason = reason};
    (void)q_put(&e);
}

static void cb_recycled(void)
{
    qevt_t e = {.type = Q_RECYCLED};
    (void)q_put(&e);
}

BT_CONN_CB_DEFINE(conn_cbs) = {
    .connected = cb_connected,
    .disconnected = cb_disconnected,
    .recycled = cb_recycled,
};

/* ---------------- main loop side ---------------- */

static void on_connected(qevt_t *e, uint32_t now)
{
    /* The node answers from inside on_connect (AUTH_REQ to a gateway, the
     * challenge to a phone): hold those until we know which it is. */
    memset(&new_tx, 0, sizeof(new_tx));
    new_conn = e->conn;
    ble_conn_kind_t kind = ble_node_on_connect(&lm->node, e->addr, now);
    new_conn = NULL;
    switch (kind) {
    case BLE_CONN_GATEWAY:
        gw_conn = e->conn;
        gw_tx = new_tx;
        tx_flush(&gw_tx, gw_conn, ATTR_TX);
        LOG("gateway %02x:%02x:%02x:%02x:%02x:%02x connected", e->addr[5], e->addr[4], e->addr[3], e->addr[2],
            e->addr[1], e->addr[0]);
        break;
    case BLE_CONN_PHONE:
        ph_conn = e->conn;
        ph_tx = new_tx;
        tx_flush(&ph_tx, ph_conn, ATTR_PH_TX);
        LOG("phone connected");
        break;
    default:
        LOG("connection from %02x:%02x:%02x:%02x:%02x:%02x refused", e->addr[5], e->addr[4], e->addr[3],
            e->addr[2], e->addr[1], e->addr[0]);
        (void)bt_conn_disconnect(e->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        bt_conn_unref(e->conn); /* not tracked: nothing to release at Q_DISCONNECTED */
        break;
    }
}

static void on_write_evt(const qevt_t *e, uint32_t now)
{
    if (e->conn == gw_conn && e->which == 0) {
        ble_node_on_rx(&lm->node, e->d, e->len, now);
    } else if (e->conn == ph_conn && e->which == 1) {
        ble_node_on_phone_rx(&lm->node, e->d, e->len, now);
    }
}

/* Install mode lets any central in as a would-be gateway. One that turns on
 * PHONE_TX notifications before TX is the installer's phone (11.2): the
 * connection moves to the phone slot and gets the CHALLENGE. */
static void install_phone_check(uint32_t now)
{
    if (!gw_conn || ph_conn || !ble_node_install_pending(&lm->node)) return;
    if (!bt_gatt_is_subscribed(gw_conn, ATTR_PH_TX, BT_GATT_CCC_NOTIFY) ||
        bt_gatt_is_subscribed(gw_conn, ATTR_TX, BT_GATT_CCC_NOTIFY)) {
        return;
    }
    ph_conn = gw_conn;
    gw_conn = NULL;
    memset(&gw_tx, 0, sizeof(gw_tx)); /* the AUTH_REQ meant for a gateway */
    memset(&ph_tx, 0, sizeof(ph_tx));
    LOG("install mode: the central is a phone (PHONE_TX subscribed first)");
    ble_node_install_to_phone(&lm->node, now);
}

bool ble_periph_process(uint32_t now)
{
    bool any = false;
    qevt_t e;
    while (k_msgq_get(&evq, &e, K_NO_WAIT) == 0) {
        any = true;
        switch (e.type) {
        case Q_CONNECTED:
            advertising = false; /* connectable advertising ends with the connection */
            on_connected(&e, now);
            break;
        case Q_DISCONNECTED:
            if (e.conn == gw_conn) {
                bt_conn_unref(gw_conn);
                gw_conn = NULL;
                memset(&gw_tx, 0, sizeof(gw_tx));
                LOG("gateway link down (reason 0x%02x)", e.reason);
                ble_node_on_disconnect(&lm->node, now);
            } else if (e.conn == ph_conn) {
                bt_conn_unref(ph_conn);
                ph_conn = NULL;
                memset(&ph_tx, 0, sizeof(ph_tx));
                LOG("phone disconnected");
                ble_node_on_phone_disconnect(&lm->node, now);
            }
            break;
        case Q_WRITE:
            on_write_evt(&e, now);
            break;
        case Q_CCC:
            install_phone_check(now);
            tx_flush(&gw_tx, gw_conn, ATTR_TX);
            tx_flush(&ph_tx, ph_conn, ATTR_PH_TX);
            break;
        default: /* Q_RECYCLED */
            break;
        }
        /* The node re-sends its advertising request when it changes; after a
         * connection the stack stopped it, so start it again if wanted. */
        if (!advertising) adv_start();
    }
    atomic_val_t drops = atomic_set(&q_drops, 0);
    if (drops) LOG("BLE event queue full: %ld events dropped", (long)drops);
    return any;
}

bool ble_periph_gateway_connected(void) { return gw_conn != NULL; }
bool ble_periph_phone_connected(void) { return ph_conn != NULL; }

uint32_t ble_periph_random(void)
{
    uint32_t r = 0;
    if (sys_csrand_get(&r, sizeof(r)) != 0) r = sys_rand32_get();
    return r;
}

void ble_periph_addr(uint8_t out[6], bool *is_public)
{
    bt_addr_le_t a[CONFIG_BT_ID_MAX];
    size_t n = ARRAY_SIZE(a);
    bt_id_get(a, &n);
    memset(out, 0, 6);
    *is_public = false;
    if (n) {
        memcpy(out, a[0].a.val, 6);
        *is_public = a[0].type == BT_ADDR_LE_PUBLIC;
    }
}

int ble_periph_init(lock_main_t *m, void (*wake_fn)(void))
{
    lm = m;
    wake = wake_fn;
    int err = bt_enable(NULL);
    if (err) {
        LOG("Bluetooth init failed (%d)", err);
        return err;
    }
    uint8_t a[6];
    bool pub;
    ble_periph_addr(a, &pub);
    LOG("BLE address %02x:%02x:%02x:%02x:%02x:%02x (%s), %d peripheral links", a[5], a[4], a[3], a[2], a[1], a[0],
        pub ? "public" : "random static", CONFIG_BT_MAX_CONN);
    return 0;
}
