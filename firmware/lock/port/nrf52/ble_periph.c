/* SoftDevice peripheral for the DK lock prototype, see ble_periph.h. */
#include "ble_periph.h"

#include <stdio.h>
#include <string.h>

#include "app_error.h"
#include "ble.h"
#include "ble_gap.h"
#include "ble_gatts.h"
#include "ble_hci.h"
#include "board_dk.h"
#include "console.h"
#include "hal.h"
#include "nrf_sdh.h"
#include "nrf_sdh_ble.h"
#include "nrf_soc.h"
#include "slp/ble.h"

#define CONN_TAG      1
#define OBSERVER_PRIO 3
#define ATT_MTU       247u
#define RX_MAX        244u /* characteristic value length, as on EFR32 (gatt_configuration.btconf) */
#define PHONE_MAX     (SLP_MAX_FRAME_LEN + 1u) /* RELAY opcode plus one full frame */
#define NO_CONN       BLE_CONN_HANDLE_INVALID

/* 5a1b0000-8f2c-4b6e-9d3a-6c0e5b7a1f00, little endian (SLB_UUID_BASE) */
static const ble_uuid128_t SLB_BASE = {
    {0x00, 0x1f, 0x7a, 0x5b, 0x0e, 0x6c, 0x3a, 0x9d, 0x6e, 0x4b, 0x2c, 0x8f, 0x00, 0x00, 0x1b, 0x5a}};

static lock_main_t *lm;
static uint8_t uuid_type;
static ble_gatts_char_handles_t h_rx, h_tx, h_ph_rx, h_ph_tx;
static uint16_t gw_conn = NO_CONN, ph_conn = NO_CONN, new_conn = NO_CONN;
static uint8_t adv_handle = BLE_GAP_ADV_SET_HANDLE_NOT_SET;
static uint8_t adv_buf[SLB_ADV_LEN];
static bool advertising;
static uint8_t links; /* peripheral connections open */
/* last advertising request from the node: restarted after a connection
 * (the SoftDevice stops connectable advertising when a central connects) */
static uint16_t adv_ms;
static uint8_t adv_allow;

/* ---------------- notifications held until the CCCD is written ---------------- */

#define TX_HOLD 2u
typedef struct {
    bool    on;
    uint8_t n;
    uint8_t len[TX_HOLD];
    uint8_t d[TX_HOLD][PHONE_MAX];
} tx_hold_t;
static tx_hold_t gw_tx, ph_tx, new_tx;

static void notify(uint16_t conn, uint16_t handle, const uint8_t *d, size_t n)
{
    uint16_t len = (uint16_t)n;
    ble_gatts_hvx_params_t p;
    memset(&p, 0, sizeof(p));
    p.handle = handle;
    p.type = BLE_GATT_HVX_NOTIFICATION;
    p.p_len = &len;
    p.p_data = d;
    uint32_t err = sd_ble_gatts_hvx(conn, &p);
    if (err != NRF_SUCCESS) LOG("notify failed (0x%lx)", (unsigned long)err);
}

static void tx_send(tx_hold_t *h, uint16_t conn, uint16_t handle, const uint8_t *d, size_t n)
{
    if (h->on) {
        notify(conn, handle, d, n);
    } else if (h->n < TX_HOLD && n <= sizeof(h->d[0])) {
        memcpy(h->d[h->n], d, n);
        h->len[h->n++] = (uint8_t)n;
    }
}

static void tx_subscribed(tx_hold_t *h, uint16_t conn, uint16_t handle, bool on)
{
    h->on = on;
    if (!on) return;
    for (uint8_t i = 0; i < h->n; i++) notify(conn, handle, h->d[i], h->len[i]);
    h->n = 0;
}

/* ---------------- event queue (observer -> main loop) ---------------- */

typedef enum { Q_CONNECTED, Q_DISCONNECTED, Q_WRITE } qtype_t;
typedef struct {
    uint8_t  type;
    uint16_t conn;
    uint16_t handle;
    uint8_t  addr[6];
    uint8_t  len;
    uint8_t  reason;
    uint8_t  d[PHONE_MAX];
} qevt_t;
#define QLEN 8u
static qevt_t q[QLEN];
static volatile uint8_t q_head, q_tail;
static uint32_t q_drops;

static qevt_t *q_put(void)
{
    uint8_t next = (uint8_t)((q_head + 1u) % QLEN);
    if (next == q_tail) {
        q_drops++;
        return NULL;
    }
    qevt_t *e = &q[q_head];
    memset(e, 0, sizeof(*e) - sizeof(e->d));
    return e;
}

static void q_commit(void) { q_head = (uint8_t)((q_head + 1u) % QLEN); }

/* ---------------- advertising ---------------- */

static void adv_stop(void)
{
    if (advertising) (void)sd_ble_gap_adv_stop(adv_handle);
    advertising = false;
}

static void accept_list_set(uint8_t allow)
{
    static ble_gap_addr_t addrs[SLB_MAX_GW];
    static ble_gap_addr_t const *list[SLB_MAX_GW];
    uint8_t n = 0;
    const ble_link_t *l = &lm->node.link;
    for (uint8_t i = 0; i < l->ngw && n < SLB_MAX_GW; i++) {
        if (l->gw[i].role & allow) {
            memset(&addrs[n], 0, sizeof(addrs[n]));
            addrs[n].addr_type = BLE_GAP_ADDR_TYPE_PUBLIC; /* gateways: `bleaddr` on the gateway console */
            memcpy(addrs[n].addr, l->gw[i].addr, 6);
            list[n] = &addrs[n];
            n++;
        }
    }
    uint32_t err = sd_ble_gap_whitelist_set(n ? list : NULL, n);
    if (err != NRF_SUCCESS) LOG("accept list: error 0x%lx", (unsigned long)err);
}

static void adv_start(void)
{
    if (!adv_ms || links >= 2) return;
    bool phone = (adv_allow & SLB_ALLOW_PHONE) != 0;
    /* Only gateways may connect (filter accept list) unless the phone
     * window is open; a gateway already connected leaves only the phone. */
    if (!phone && gw_conn != NO_CONN) return;
    accept_list_set(adv_allow);

    ble_gap_adv_params_t p;
    memset(&p, 0, sizeof(p));
    p.properties.type = BLE_GAP_ADV_TYPE_CONNECTABLE_SCANNABLE_UNDIRECTED;
    p.interval = (uint32_t)adv_ms * 8u / 5u; /* 0.625 ms units */
    p.duration = 0;                           /* until stopped */
    p.filter_policy = phone ? BLE_GAP_ADV_FP_ANY : BLE_GAP_ADV_FP_FILTER_CONNREQ;
    p.primary_phy = BLE_GAP_PHY_1MBPS;
    ble_gap_adv_data_t data;
    memset(&data, 0, sizeof(data));
    data.adv_data.p_data = adv_buf;
    data.adv_data.len = SLB_ADV_LEN;
    uint32_t err = sd_ble_gap_adv_set_configure(&adv_handle, &data, &p);
    if (err == NRF_SUCCESS) err = sd_ble_gap_adv_start(adv_handle, CONN_TAG);
    if (err != NRF_SUCCESS) {
        LOG("advertising: error 0x%lx", (unsigned long)err);
        return;
    }
    advertising = true;
}

/* ---------------- ble_node_ops_t ---------------- */

static void op_send(void *ctx, const uint8_t *f, size_t n)
{
    (void)ctx;
    if (gw_conn != NO_CONN) {
        tx_send(&gw_tx, gw_conn, h_tx.value_handle, f, n);
    } else if (new_conn != NO_CONN) {
        tx_send(&new_tx, new_conn, h_tx.value_handle, f, n);
    }
}

static void op_adv(void *ctx, uint16_t interval_ms, uint8_t allow, const uint8_t *data, size_t len)
{
    (void)ctx;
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
    (void)ctx;
    if (gw_conn != NO_CONN) (void)sd_ble_gap_disconnect(gw_conn, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
}

static void op_conn_params(void *ctx, uint16_t interval_ms, uint16_t latency, uint16_t supervision_ms)
{
    (void)ctx;
    if (gw_conn == NO_CONN) return;
    ble_gap_conn_params_t p;
    p.min_conn_interval = (uint16_t)(interval_ms * 4u / 5u); /* 1.25 ms */
    p.max_conn_interval = p.min_conn_interval;
    p.slave_latency = latency;
    p.conn_sup_timeout = (uint16_t)(supervision_ms / 10u);
    (void)sd_ble_gap_conn_param_update(gw_conn, &p);
}

static void op_persist_txctr(void *ctx, uint32_t v)
{
    (void)ctx;
    (void)hal_nvm_write(NVM_TXCTR, &v, sizeof(v));
}

static int op_persist_binding(void *ctx, const ble_gw_t *gws, uint8_t n)
{
    (void)ctx;
    struct {
        ble_gw_t gw[SLB_MAX_GW];
        uint8_t  n;
    } b;
    memset(&b, 0, sizeof(b));
    b.n = n > SLB_MAX_GW ? SLB_MAX_GW : n;
    if (gws && b.n) memcpy(b.gw, gws, b.n * sizeof(ble_gw_t)); /* n = 0: factory reset */
    return hal_nvm_write(NVM_BINDING, &b, sizeof(b));
}

static void op_log(void *ctx, const char *msg)
{
    (void)ctx;
    LOG("[%lu] %s", (unsigned long)hal_millis(), msg);
}

static void op_phone_send(void *ctx, const uint8_t *d, size_t n)
{
    (void)ctx;
    if (ph_conn != NO_CONN) {
        tx_send(&ph_tx, ph_conn, h_ph_tx.value_handle, d, n);
    } else if (new_conn != NO_CONN) {
        tx_send(&new_tx, new_conn, h_ph_tx.value_handle, d, n);
    }
}

static void op_phone_disconnect(void *ctx)
{
    (void)ctx;
    if (ph_conn != NO_CONN) (void)sd_ble_gap_disconnect(ph_conn, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
}

const ble_node_ops_t ble_periph_ops = {
    .send = op_send, .adv = op_adv, .disconnect = op_disconnect, .conn_params = op_conn_params,
    .persist_txctr = op_persist_txctr, .persist_binding = op_persist_binding, .log = op_log,
    .phone_send = op_phone_send, .phone_disconnect = op_phone_disconnect,
};

/* ---------------- SoftDevice events ---------------- */

static void ble_evt(ble_evt_t const *ev, void *ctx)
{
    (void)ctx;
    const ble_gap_evt_t *g = &ev->evt.gap_evt;
    qevt_t *e;
    switch (ev->header.evt_id) {
    case BLE_GAP_EVT_CONNECTED:
        advertising = false; /* connectable advertising ends with the connection */
        links++;
        if ((e = q_put()) != NULL) {
            e->type = Q_CONNECTED;
            e->conn = g->conn_handle;
            memcpy(e->addr, g->params.connected.peer_addr.addr, 6);
            q_commit();
        } else {
            (void)sd_ble_gap_disconnect(g->conn_handle, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
        }
        break;
    case BLE_GAP_EVT_DISCONNECTED:
        if (links) links--;
        if ((e = q_put()) != NULL) {
            e->type = Q_DISCONNECTED;
            e->conn = g->conn_handle;
            e->reason = g->params.disconnected.reason;
            q_commit();
        }
        break;
    case BLE_GATTS_EVT_WRITE: {
        const ble_gatts_evt_write_t *w = &ev->evt.gatts_evt.params.write;
        if (w->len > (w->handle == h_ph_rx.value_handle ? PHONE_MAX : SLP_MAX_FRAME_LEN)) break; /* never a valid frame */
        if ((e = q_put()) != NULL) {
            e->type = Q_WRITE;
            e->conn = ev->evt.gatts_evt.conn_handle;
            e->handle = w->handle;
            e->len = (uint8_t)w->len;
            memcpy(e->d, w->data, w->len);
            q_commit();
        }
        break;
    }
    case BLE_GAP_EVT_SEC_PARAMS_REQUEST: /* no pairing: SLB has its own keys */
        (void)sd_ble_gap_sec_params_reply(g->conn_handle, BLE_GAP_SEC_STATUS_PAIRING_NOT_SUPP, NULL, NULL);
        break;
    case BLE_GAP_EVT_PHY_UPDATE_REQUEST: {
        ble_gap_phys_t phys = {.tx_phys = BLE_GAP_PHY_AUTO, .rx_phys = BLE_GAP_PHY_AUTO};
        (void)sd_ble_gap_phy_update(g->conn_handle, &phys);
        break;
    }
    case BLE_GAP_EVT_DATA_LENGTH_UPDATE_REQUEST:
        (void)sd_ble_gap_data_length_update(g->conn_handle, NULL, NULL);
        break;
    case BLE_GATTS_EVT_EXCHANGE_MTU_REQUEST:
        (void)sd_ble_gatts_exchange_mtu_reply(ev->evt.gatts_evt.conn_handle, ATT_MTU);
        break;
    case BLE_GATTS_EVT_SYS_ATTR_MISSING:
        (void)sd_ble_gatts_sys_attr_set(ev->evt.gatts_evt.conn_handle, NULL, 0, 0);
        break;
    case BLE_GATTS_EVT_TIMEOUT:
        (void)sd_ble_gap_disconnect(ev->evt.gatts_evt.conn_handle, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
        break;
    default:
        break;
    }
}

NRF_SDH_BLE_OBSERVER(m_ble_obs, OBSERVER_PRIO, ble_evt, NULL);

static void on_connected(const qevt_t *e, uint32_t now)
{
    /* The node answers from inside on_connect (AUTH_REQ to a gateway, the
     * challenge to a phone): hold those until we know which it is. */
    memset(&new_tx, 0, sizeof(new_tx));
    new_conn = e->conn;
    ble_conn_kind_t kind = ble_node_on_connect(&lm->node, e->addr, now);
    new_conn = NO_CONN;
    switch (kind) {
    case BLE_CONN_GATEWAY:
        gw_conn = e->conn;
        gw_tx = new_tx;
        LOG("gateway %02x:%02x:%02x:%02x:%02x:%02x connected", e->addr[5], e->addr[4], e->addr[3], e->addr[2],
            e->addr[1], e->addr[0]);
        break;
    case BLE_CONN_PHONE:
        ph_conn = e->conn;
        ph_tx = new_tx;
        LOG("phone connected");
        break;
    default:
        LOG("connection from %02x:%02x:%02x:%02x:%02x:%02x refused", e->addr[5], e->addr[4], e->addr[3],
            e->addr[2], e->addr[1], e->addr[0]);
        (void)sd_ble_gap_disconnect(e->conn, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
        break;
    }
}

static void on_write(const qevt_t *e, uint32_t now)
{
    /* In install mode the first subscription identifies the central.
     * Drop the held gateway AUTH_REQ and flush the phone challenge below. */
    if (e->conn == gw_conn && ph_conn == NO_CONN && !gw_tx.on &&
        e->handle == h_ph_tx.cccd_handle && e->len >= 2 && (e->d[0] & 1u) &&
        ble_node_install_pending(&lm->node)) {
        ph_conn = gw_conn;
        gw_conn = NO_CONN;
        memset(&gw_tx, 0, sizeof(gw_tx));
        memset(&ph_tx, 0, sizeof(ph_tx));
        ble_node_install_to_phone(&lm->node, now);
    }
    if (e->conn == gw_conn) {
        if (e->handle == h_rx.value_handle) {
            ble_node_on_rx(&lm->node, e->d, e->len, now);
        } else if (e->handle == h_tx.cccd_handle && e->len >= 2) {
            tx_subscribed(&gw_tx, gw_conn, h_tx.value_handle, (e->d[0] & 1u) != 0);
        }
    } else if (e->conn == ph_conn) {
        if (e->handle == h_ph_rx.value_handle) {
            ble_node_on_phone_rx(&lm->node, e->d, e->len, now);
        } else if (e->handle == h_ph_tx.cccd_handle && e->len >= 2) {
            tx_subscribed(&ph_tx, ph_conn, h_ph_tx.value_handle, (e->d[0] & 1u) != 0);
        }
    }
}

bool ble_periph_process(uint32_t now)
{
    bool any = false;
    while (q_tail != q_head) {
        qevt_t e = q[q_tail];
        q_tail = (uint8_t)((q_tail + 1u) % QLEN);
        any = true;
        switch (e.type) {
        case Q_CONNECTED:
            on_connected(&e, now);
            break;
        case Q_DISCONNECTED:
            if (e.conn == gw_conn) {
                gw_conn = NO_CONN;
                memset(&gw_tx, 0, sizeof(gw_tx));
                LOG("gateway link down (reason 0x%02x)", e.reason);
                ble_node_on_disconnect(&lm->node, now);
            } else if (e.conn == ph_conn) {
                ph_conn = NO_CONN;
                memset(&ph_tx, 0, sizeof(ph_tx));
                LOG("phone disconnected");
                ble_node_on_phone_disconnect(&lm->node, now);
            }
            break;
        case Q_WRITE:
            on_write(&e, now);
            break;
        default:
            break;
        }
        /* The node re-sends its advertising request when it changes; after a
         * connection the SoftDevice stopped it, so start it again if wanted. */
        if (!advertising) adv_start();
    }
    if (q_drops) {
        LOG("BLE event queue full: %lu events dropped", (unsigned long)q_drops);
        q_drops = 0;
    }
    return any;
}

bool ble_periph_gateway_connected(void) { return gw_conn != NO_CONN; }
bool ble_periph_phone_connected(void) { return ph_conn != NO_CONN; }

uint32_t ble_periph_random(void)
{
    uint32_t r = 0;
    for (int tries = 0; tries < 100; tries++) {
        if (sd_rand_application_vector_get((uint8_t *)&r, sizeof(r)) == NRF_SUCCESS) break;
    }
    return r;
}

void ble_periph_addr(uint8_t out[6], bool *is_public)
{
    ble_gap_addr_t a;
    memset(&a, 0, sizeof(a));
    (void)sd_ble_gap_addr_get(&a);
    memcpy(out, a.addr, 6);
    *is_public = a.addr_type == BLE_GAP_ADDR_TYPE_PUBLIC;
}

/* ---------------- init: stack, GATT table ---------------- */

static void add_char(uint16_t svc, uint16_t uuid16, bool notify_prop, uint16_t max_len, ble_gatts_char_handles_t *h)
{
    ble_gatts_attr_md_t cccd_md;
    memset(&cccd_md, 0, sizeof(cccd_md));
    BLE_GAP_CONN_SEC_MODE_SET_OPEN(&cccd_md.read_perm);
    BLE_GAP_CONN_SEC_MODE_SET_OPEN(&cccd_md.write_perm);
    cccd_md.vloc = BLE_GATTS_VLOC_STACK;

    ble_gatts_char_md_t cm;
    memset(&cm, 0, sizeof(cm));
    if (notify_prop) {
        cm.char_props.notify = 1;
        cm.p_cccd_md = &cccd_md;
    } else {
        cm.char_props.write_wo_resp = 1;
    }

    ble_gatts_attr_md_t am;
    memset(&am, 0, sizeof(am));
    BLE_GAP_CONN_SEC_MODE_SET_NO_ACCESS(&am.read_perm);
    if (notify_prop) {
        BLE_GAP_CONN_SEC_MODE_SET_NO_ACCESS(&am.write_perm);
    } else {
        BLE_GAP_CONN_SEC_MODE_SET_OPEN(&am.write_perm);
    }
    am.vloc = BLE_GATTS_VLOC_STACK;
    am.vlen = 1;

    ble_uuid_t u = {.uuid = uuid16, .type = uuid_type};
    ble_gatts_attr_t av;
    memset(&av, 0, sizeof(av));
    av.p_uuid = &u;
    av.p_attr_md = &am;
    av.init_len = 0;
    av.max_len = max_len;
    APP_ERROR_CHECK(sd_ble_gatts_characteristic_add(svc, &cm, &av, h));
}

void ble_periph_init(lock_main_t *m)
{
    lm = m;
    uint32_t ram_start = 0;
    APP_ERROR_CHECK(nrf_sdh_ble_default_cfg_set(CONN_TAG, &ram_start));

    /* peripheral only: gateway + phone */
    ble_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.gap_cfg.role_count_cfg.adv_set_count = 1;
    cfg.gap_cfg.role_count_cfg.periph_role_count = 2;
    cfg.gap_cfg.role_count_cfg.central_role_count = 0;
    cfg.gap_cfg.role_count_cfg.central_sec_count = 0;
    APP_ERROR_CHECK(sd_ble_cfg_set(BLE_GAP_CFG_ROLE_COUNT, &cfg, ram_start));
    /* a few notifications in flight per link (ACK + uplink + held frames) */
    memset(&cfg, 0, sizeof(cfg));
    cfg.conn_cfg.conn_cfg_tag = CONN_TAG;
    cfg.conn_cfg.params.gatts_conn_cfg.hvn_tx_queue_size = 4;
    APP_ERROR_CHECK(sd_ble_cfg_set(BLE_CONN_CFG_GATTS, &cfg, ram_start));

    uint32_t err = nrf_sdh_ble_enable(&ram_start);
    if (err == NRF_ERROR_NO_MEM) {
        LOG("SoftDevice needs app RAM to start at 0x%08lx: edit the linker script", (unsigned long)ram_start);
    }
    APP_ERROR_CHECK(err);
    LOG("SoftDevice: 2 peripheral links, needs app RAM from 0x%08lx", (unsigned long)ram_start);

    ble_gap_conn_sec_mode_t open;
    BLE_GAP_CONN_SEC_MODE_SET_OPEN(&open);
    APP_ERROR_CHECK(sd_ble_gap_device_name_set(&open, (const uint8_t *)"SL-LOCK", 7));

    APP_ERROR_CHECK(sd_ble_uuid_vs_add(&SLB_BASE, &uuid_type));
    ble_uuid_t su = {.uuid = SLB_UUID_SERVICE, .type = uuid_type};
    uint16_t svc;
    APP_ERROR_CHECK(sd_ble_gatts_service_add(BLE_GATTS_SRVC_TYPE_PRIMARY, &su, &svc));
    /* fixed order, as gatt_configuration.btconf: gateways cache the handles */
    add_char(svc, SLB_UUID_RX, false, RX_MAX, &h_rx);
    add_char(svc, SLB_UUID_TX, true, RX_MAX, &h_tx);
    add_char(svc, SLB_UUID_PHONE_RX, false, PHONE_MAX, &h_ph_rx);
    add_char(svc, SLB_UUID_PHONE_TX, true, PHONE_MAX, &h_ph_tx);

    uint8_t a[6];
    bool pub;
    ble_periph_addr(a, &pub);
    LOG("BLE address %02x:%02x:%02x:%02x:%02x:%02x (%s)", a[5], a[4], a[3], a[2], a[1], a[0],
        pub ? "public" : "random static");
}
