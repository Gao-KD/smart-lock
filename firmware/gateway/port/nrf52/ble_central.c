/*
 * S132 central, see ble_central.h. All SoftDevice events are polled from the
 * main loop (NRF_SDH_DISPATCH_MODEL 2), so the engine runs single-threaded.
 *
 * Per lock connection:
 *   connect (30 ms interval, the lock asks for 100 ms after AUTH)
 *   -> ATT MTU exchange (131: one SLP frame of <= 127 bytes per value)
 *   -> discover SLB service, RX/TX characteristics, TX CCCD
 *      (cached per lock: a reconnect goes straight to the CCCD write)
 *   -> write CCCD = notifications on -> gw_on_connected
 * The lock sends AUTH_REQ once notifications are on (it holds it until then),
 * so the engine's AUTH timeout starts at the right moment.
 */
#include "ble_central.h"

#include <string.h>

#include "app_error.h"
#include "ble.h"
#include "ble_gap.h"
#include "ble_gattc.h"
#include "ble_gatts.h"
#include "ble_hci.h"
#include "console.h"
#include "nrf_sdh.h"
#include "nrf_sdh_ble.h"
#include "slp/ble.h"
#include "slp/frame.h"

#define CONN_TAG        1
#define OBSERVER_PRIO   3
#define ATT_MTU         131u
#define NO_IDX          0xFFu
#define PENDING_WRITES  6u  /* writes waiting for a free SoftDevice TX buffer, all links */

/* 5a1b0000-8f2c-4b6e-9d3a-6c0e5b7a1f00, little endian; bytes 12-13 = 16-bit alias. */
static const ble_uuid128_t SLB_BASE = {
    {0x00, 0x1f, 0x7a, 0x5b, 0x0e, 0x6c, 0x3a, 0x9d, 0x6e, 0x4b, 0x2c, 0x8f, 0x00, 0x00, 0x1b, 0x5a}};

typedef enum { L_FREE = 0, L_CONNECTING, L_MTU, L_SVC, L_CHARS, L_DESC, L_CCCD, L_UP } lstate_t;

typedef struct {
    uint8_t  st;
    uint16_t conn;
    uint16_t svc_end, rx, tx, cccd, next_decl;
    int8_t   rssi;
} link_t;

typedef struct {
    bool     valid;
    uint64_t eui;
    uint16_t rx, tx, cccd;
} handle_cache_t;

typedef struct {
    bool     used;
    uint16_t conn;
    uint8_t  len;
    uint8_t  d[SLP_MAX_FRAME_LEN];
} pending_t;

static gw_app_t      *app;
static link_t         links[GW_MAX_LOCKS];
static handle_cache_t cache[GW_MAX_LOCKS];
static pending_t      pend[PENDING_WRITES];
static uint8_t        uuid_type;
static uint8_t        connecting = NO_IDX;
static uint8_t        scan_buf[BLE_GAP_SCAN_BUFFER_MIN];
static ble_data_t     scan_data = {scan_buf, sizeof(scan_buf)};
static bool           scanning;

extern uint32_t gw_millis(void);

static const ble_gap_scan_params_t scan_params = {
    .active = 0,
    .interval = 160, /* 100 ms */
    .window = 80,    /* 50 ms: leaves air time for 15 links */
    .timeout = 0,
    .scan_phys = BLE_GAP_PHY_1MBPS,
    .filter_policy = BLE_GAP_SCAN_FP_ACCEPT_ALL,
};

static const ble_gap_scan_params_t connect_scan = {
    .active = 0,
    .interval = 160,
    .window = 160,
    .timeout = 300, /* 3 s, in 10 ms units: the engine's connect timeout */
    .scan_phys = BLE_GAP_PHY_1MBPS,
    .filter_policy = BLE_GAP_SCAN_FP_ACCEPT_ALL,
};

static const ble_gap_conn_params_t conn_params = {
    .min_conn_interval = 24, /* 30 ms during setup; the lock moves it to 100 ms */
    .max_conn_interval = 24,
    .slave_latency = 0,
    .conn_sup_timeout = 400, /* 4 s */
};

static uint8_t idx_of(uint16_t conn)
{
    for (uint8_t i = 0; i < GW_MAX_LOCKS; i++) {
        if (links[i].st != L_FREE && links[i].conn == conn) return i;
    }
    return NO_IDX;
}

uint8_t ble_central_links(void)
{
    uint8_t n = 0;
    for (uint8_t i = 0; i < GW_MAX_LOCKS; i++) n += links[i].st == L_UP;
    return n;
}

static void scan_start(void)
{
    if (scanning || connecting != NO_IDX) return;
    if (sd_ble_gap_scan_start(&scan_params, &scan_data) == NRF_SUCCESS) scanning = true;
}

static void scan_stop(void)
{
    if (scanning) (void)sd_ble_gap_scan_stop();
    scanning = false;
}

/* ---------- radio operations for the engine ---------- */

int ble_central_connect(void *ctx, uint8_t idx, uint64_t eui, const uint8_t addr[7])
{
    (void)ctx, (void)eui;
    if (idx >= GW_MAX_LOCKS || connecting != NO_IDX || links[idx].st != L_FREE) return -1;
    ble_gap_addr_t a;
    memset(&a, 0, sizeof(a));
    memcpy(a.addr, addr, 6);
    a.addr_type = addr[6];
    scan_stop(); /* S132: scanning and initiating are exclusive */
    uint32_t err = sd_ble_gap_connect(&a, &connect_scan, &conn_params, CONN_TAG);
    if (err != NRF_SUCCESS) {
        LOG("connect: error %lu", (unsigned long)err);
        scan_start();
        return -1;
    }
    connecting = idx;
    links[idx].st = L_CONNECTING;
    links[idx].conn = BLE_CONN_HANDLE_INVALID;
    return 0;
}

int ble_central_disconnect(void *ctx, uint8_t idx, uint64_t eui)
{
    (void)ctx, (void)eui;
    if (idx >= GW_MAX_LOCKS) return -1;
    link_t *l = &links[idx];
    if (l->st == L_CONNECTING && l->conn == BLE_CONN_HANDLE_INVALID) {
        (void)sd_ble_gap_connect_cancel();
        l->st = L_FREE;
        connecting = NO_IDX;
        scan_start();
        return 0;
    }
    if (l->st == L_FREE) return 0;
    return sd_ble_gap_disconnect(l->conn, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION) == NRF_SUCCESS ? 0 : -1;
}

static uint32_t write_cmd(uint16_t conn, uint16_t handle, const uint8_t *d, size_t n)
{
    ble_gattc_write_params_t w = {
        .write_op = BLE_GATT_OP_WRITE_CMD, .flags = 0, .handle = handle, .offset = 0, .len = (uint16_t)n,
        .p_value = d};
    return sd_ble_gattc_write(conn, &w);
}

int ble_central_write(void *ctx, uint8_t idx, uint64_t eui, const uint8_t *frame, size_t n)
{
    (void)ctx, (void)eui;
    if (idx >= GW_MAX_LOCKS || links[idx].st != L_UP || n > SLP_MAX_FRAME_LEN) return -1;
    link_t *l = &links[idx];
    /* keep the order: nothing may overtake a frame already waiting */
    bool waiting = false;
    for (unsigned i = 0; i < PENDING_WRITES; i++) waiting |= pend[i].used && pend[i].conn == l->conn;
    if (!waiting) {
        uint32_t err = write_cmd(l->conn, l->rx, frame, n);
        if (err == NRF_SUCCESS) return 0;
        if (err != NRF_ERROR_RESOURCES) return -1;
    }
    for (unsigned i = 0; i < PENDING_WRITES; i++) {
        if (!pend[i].used) {
            pend[i].used = true;
            pend[i].conn = l->conn;
            pend[i].len = (uint8_t)n;
            memcpy(pend[i].d, frame, n);
            return 0;
        }
    }
    return -1; /* the engine retries commands; a lost ACK makes the lock re-send */
}

static void flush_pending(uint16_t conn)
{
    uint8_t idx = idx_of(conn);
    for (unsigned i = 0; i < PENDING_WRITES; i++) {
        if (!pend[i].used || pend[i].conn != conn) continue;
        if (idx == NO_IDX || links[idx].st != L_UP) {
            pend[i].used = false;
            continue;
        }
        if (write_cmd(conn, links[idx].rx, pend[i].d, pend[i].len) != NRF_SUCCESS) return;
        pend[i].used = false;
    }
}

/* ---------- discovery ---------- */

static void fail_link(uint8_t idx, const char *why)
{
    LOG("lock slot %u: %s", (unsigned)idx, why);
    cache[idx].valid = false;
    (void)sd_ble_gap_disconnect(links[idx].conn, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
}

static void write_cccd(uint8_t idx)
{
    static const uint8_t on[2] = {BLE_GATT_HVX_NOTIFICATION, 0};
    link_t *l = &links[idx];
    ble_gattc_write_params_t w = {
        .write_op = BLE_GATT_OP_WRITE_REQ, .flags = 0, .handle = l->cccd, .offset = 0, .len = 2, .p_value = on};
    l->st = L_CCCD;
    if (sd_ble_gattc_write(l->conn, &w) != NRF_SUCCESS) fail_link(idx, "CCCD write refused");
}

static void discover(uint8_t idx)
{
    link_t *l = &links[idx];
    const gw_lock_t *lk = &app->gw.locks[idx];
    if (cache[idx].valid && cache[idx].eui == lk->eui) {
        l->rx = cache[idx].rx;
        l->tx = cache[idx].tx;
        l->cccd = cache[idx].cccd;
        write_cccd(idx);
        return;
    }
    ble_uuid_t svc = {.uuid = SLB_UUID_SERVICE, .type = uuid_type};
    l->st = L_SVC;
    l->rx = l->tx = l->cccd = l->next_decl = 0;
    if (sd_ble_gattc_primary_services_discover(l->conn, 1, &svc) != NRF_SUCCESS) fail_link(idx, "discovery refused");
}

static void chars_from(uint8_t idx, uint16_t start)
{
    link_t *l = &links[idx];
    ble_gattc_handle_range_t r = {.start_handle = start, .end_handle = l->svc_end};
    l->st = L_CHARS;
    if (start > l->svc_end || sd_ble_gattc_characteristics_discover(l->conn, &r) != NRF_SUCCESS) {
        fail_link(idx, "characteristic discovery refused");
    }
}

static void descs(uint8_t idx)
{
    link_t *l = &links[idx];
    ble_gattc_handle_range_t r = {.start_handle = (uint16_t)(l->tx + 1),
                                  .end_handle = l->next_decl ? (uint16_t)(l->next_decl - 1) : l->svc_end};
    l->st = L_DESC;
    if (r.start_handle > r.end_handle || sd_ble_gattc_descriptors_discover(l->conn, &r) != NRF_SUCCESS) {
        fail_link(idx, "no CCCD on TX");
    }
}

static void on_gattc(const ble_gattc_evt_t *e, uint16_t evt_id)
{
    uint8_t idx = idx_of(e->conn_handle);
    if (idx == NO_IDX) return;
    link_t *l = &links[idx];
    switch (evt_id) {
    case BLE_GATTC_EVT_EXCHANGE_MTU_RSP:
        if (l->st == L_MTU) discover(idx);
        break;
    case BLE_GATTC_EVT_PRIM_SRVC_DISC_RSP:
        if (l->st != L_SVC) break;
        if (e->gatt_status != BLE_GATT_STATUS_SUCCESS || e->params.prim_srvc_disc_rsp.count == 0) {
            fail_link(idx, "no SLB service");
            break;
        }
        l->svc_end = e->params.prim_srvc_disc_rsp.services[0].handle_range.end_handle;
        chars_from(idx, e->params.prim_srvc_disc_rsp.services[0].handle_range.start_handle);
        break;
    case BLE_GATTC_EVT_CHAR_DISC_RSP: {
        if (l->st != L_CHARS) break;
        const ble_gattc_evt_char_disc_rsp_t *r = &e->params.char_disc_rsp;
        bool done = e->gatt_status != BLE_GATT_STATUS_SUCCESS || r->count == 0;
        uint16_t last = 0;
        for (uint16_t i = 0; i < r->count; i++) {
            const ble_gattc_char_t *c = &r->chars[i];
            last = c->handle_value;
            if (l->tx && !l->next_decl && c->handle_decl > l->tx) l->next_decl = c->handle_decl;
            if (c->uuid.type != uuid_type) continue;
            if (c->uuid.uuid == SLB_UUID_RX) l->rx = c->handle_value;
            if (c->uuid.uuid == SLB_UUID_TX) l->tx = c->handle_value;
        }
        if (!done && !(l->rx && l->tx && l->next_decl) && last && last < l->svc_end) {
            chars_from(idx, (uint16_t)(last + 1));
        } else if (l->rx && l->tx) {
            descs(idx);
        } else {
            fail_link(idx, "SLB RX/TX missing");
        }
        break;
    }
    case BLE_GATTC_EVT_DESC_DISC_RSP: {
        if (l->st != L_DESC) break;
        const ble_gattc_evt_desc_disc_rsp_t *r = &e->params.desc_disc_rsp;
        for (uint16_t i = 0; e->gatt_status == BLE_GATT_STATUS_SUCCESS && i < r->count; i++) {
            if (r->descs[i].uuid.uuid == BLE_UUID_DESCRIPTOR_CLIENT_CHAR_CONFIG) {
                l->cccd = r->descs[i].handle;
                break;
            }
        }
        if (!l->cccd) {
            fail_link(idx, "no CCCD on TX");
            break;
        }
        cache[idx] = (handle_cache_t){true, app->gw.locks[idx].eui, l->rx, l->tx, l->cccd};
        write_cccd(idx);
        break;
    }
    case BLE_GATTC_EVT_WRITE_RSP:
        if (l->st != L_CCCD) break;
        if (e->gatt_status != BLE_GATT_STATUS_SUCCESS) {
            fail_link(idx, "CCCD write failed"); /* stale cache: discover again next time */
            break;
        }
        l->st = L_UP;
        if (connecting == idx) connecting = NO_IDX;
        scan_start();
        gw_app_set_now(app, gw_millis());
        gw_on_connected(&app->gw, idx, l->rssi, gw_millis());
        break;
    case BLE_GATTC_EVT_HVX:
        if (l->st == L_UP && e->params.hvx.handle == l->tx) {
            gw_app_set_now(app, gw_millis());
            gw_on_notify(&app->gw, idx, e->params.hvx.data, e->params.hvx.len, gw_millis());
        }
        break;
    case BLE_GATTC_EVT_WRITE_CMD_TX_COMPLETE:
        flush_pending(e->conn_handle);
        break;
    case BLE_GATTC_EVT_TIMEOUT:
        fail_link(idx, "GATT timeout");
        break;
    default:
        break;
    }
}

/* ---------- GAP ---------- */

static void on_connected(const ble_gap_evt_t *e)
{
    uint8_t idx = connecting;
    if (idx == NO_IDX || links[idx].st != L_CONNECTING) {
        (void)sd_ble_gap_disconnect(e->conn_handle, BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION);
        return;
    }
    link_t *l = &links[idx];
    l->conn = e->conn_handle;
    l->rssi = app->gw.locks[idx].rssi;
    l->st = L_MTU;
    /* connecting stays set until the link is up: one setup at a time */
    if (sd_ble_gattc_exchange_mtu_request(l->conn, ATT_MTU) != NRF_SUCCESS) discover(idx);
    (void)sd_ble_gap_data_length_update(l->conn, NULL, NULL);
}

static void on_disconnected(const ble_gap_evt_t *e)
{
    uint8_t idx = idx_of(e->conn_handle);
    for (unsigned i = 0; i < PENDING_WRITES; i++) {
        if (pend[i].used && pend[i].conn == e->conn_handle) pend[i].used = false;
    }
    if (idx == NO_IDX) return;
    bool was_up = links[idx].st == L_UP;
    links[idx].st = L_FREE;
    links[idx].conn = BLE_CONN_HANDLE_INVALID;
    if (connecting == idx) connecting = NO_IDX;
    scan_start();
    uint32_t now = gw_millis();
    gw_app_set_now(app, now);
    if (was_up) gw_on_disconnected(&app->gw, idx, e->params.disconnected.reason, now);
    else gw_on_connect_failed(&app->gw, idx, now);
}

static void on_adv(const ble_gap_evt_adv_report_t *r)
{
    /* SLB adverts are 25 bytes with manufacturer data; skip the rest early */
    if (r->type.connectable && r->data.len == SLB_ADV_LEN) {
        uint8_t addr[7];
        memcpy(addr, r->peer_addr.addr, 6);
        addr[6] = r->peer_addr.addr_type;
        uint32_t now = gw_millis();
        gw_app_set_now(app, now);
        gw_on_adv(&app->gw, addr, r->rssi, r->data.p_data, r->data.len, now);
    }
    if (scanning) (void)sd_ble_gap_scan_start(NULL, &scan_data); /* resume */
}

static void ble_evt(ble_evt_t const *ev, void *ctx)
{
    (void)ctx;
    const ble_gap_evt_t *g = &ev->evt.gap_evt;
    switch (ev->header.evt_id) {
    case BLE_GAP_EVT_ADV_REPORT:
        on_adv(&g->params.adv_report);
        break;
    case BLE_GAP_EVT_CONNECTED:
        scanning = false; /* the initiator used the scanner */
        on_connected(g);
        break;
    case BLE_GAP_EVT_DISCONNECTED:
        on_disconnected(g);
        break;
    case BLE_GAP_EVT_TIMEOUT:
        if (g->params.timeout.src == BLE_GAP_TIMEOUT_SRC_CONN && connecting != NO_IDX) {
            uint8_t idx = connecting;
            links[idx].st = L_FREE;
            connecting = NO_IDX;
            gw_on_connect_failed(&app->gw, idx, gw_millis());
        }
        scanning = false;
        scan_start();
        break;
    case BLE_GAP_EVT_CONN_PARAM_UPDATE_REQUEST: /* the lock asks for 100 ms / latency 9 / 6 s */
        (void)sd_ble_gap_conn_param_update(g->conn_handle, &g->params.conn_param_update_request.conn_params);
        break;
    case BLE_GAP_EVT_DATA_LENGTH_UPDATE_REQUEST:
        (void)sd_ble_gap_data_length_update(g->conn_handle, NULL, NULL);
        break;
    case BLE_GAP_EVT_PHY_UPDATE_REQUEST: {
        ble_gap_phys_t phys = {.tx_phys = BLE_GAP_PHY_AUTO, .rx_phys = BLE_GAP_PHY_AUTO};
        (void)sd_ble_gap_phy_update(g->conn_handle, &phys);
        break;
    }
    case BLE_GAP_EVT_SEC_PARAMS_REQUEST: /* no pairing: the SLB link has its own keys */
        (void)sd_ble_gap_sec_params_reply(g->conn_handle, BLE_GAP_SEC_STATUS_PAIRING_NOT_SUPP, NULL, NULL);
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
        if (ev->header.evt_id >= BLE_GATTC_EVT_BASE && ev->header.evt_id <= BLE_GATTC_EVT_LAST) {
            on_gattc(&ev->evt.gattc_evt, ev->header.evt_id);
        }
        break;
    }
}

NRF_SDH_BLE_OBSERVER(m_ble_obs, OBSERVER_PRIO, ble_evt, NULL);

void ble_central_addr(uint8_t out[6], uint8_t *type)
{
    ble_gap_addr_t a;
    memset(&a, 0, sizeof(a));
    (void)sd_ble_gap_addr_get(&a);
    memcpy(out, a.addr, 6);
    *type = a.addr_type;
}

void ble_central_init(gw_app_t *a, const uint8_t *addr)
{
    app = a;
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) links[i].conn = BLE_CONN_HANDLE_INVALID;

    if (!nrf_sdh_is_enabled()) APP_ERROR_CHECK(nrf_sdh_enable_request());
    uint32_t ram_start = 0;
    APP_ERROR_CHECK(nrf_sdh_ble_default_cfg_set(CONN_TAG, &ram_start));

    /* central only, no pairing state (saves RAM per link) */
    ble_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.gap_cfg.role_count_cfg.adv_set_count = 1;
    cfg.gap_cfg.role_count_cfg.periph_role_count = 0;
    cfg.gap_cfg.role_count_cfg.central_role_count = NRF_SDH_BLE_CENTRAL_LINK_COUNT;
    cfg.gap_cfg.role_count_cfg.central_sec_count = 0;
    APP_ERROR_CHECK(sd_ble_cfg_set(BLE_GAP_CFG_ROLE_COUNT, &cfg, ram_start));
    /* two queued Write Commands per link (AUTH_RSP/command + ACK) */
    memset(&cfg, 0, sizeof(cfg));
    cfg.conn_cfg.conn_cfg_tag = CONN_TAG;
    cfg.conn_cfg.params.gattc_conn_cfg.write_cmd_tx_queue_size = 2;
    APP_ERROR_CHECK(sd_ble_cfg_set(BLE_CONN_CFG_GATTC, &cfg, ram_start));

    uint32_t err = nrf_sdh_ble_enable(&ram_start);
    if (err == NRF_ERROR_NO_MEM) {
        /* the SoftDevice wrote the RAM start it needs: move RAM ORIGIN in
         * gw_nrf52840.ld / gw_nrf52.ld there (docs/gateway/nrf52840-dk.md, "RAM") */
        LOG("SoftDevice needs app RAM to start at 0x%08lx: edit gw_nrf52.ld", (unsigned long)ram_start);
    }
    APP_ERROR_CHECK(err);
    /* on success ram_start holds the lowest app RAM start this configuration allows */
    LOG("SoftDevice: %u central links, needs app RAM from 0x%08lx", (unsigned)NRF_SDH_BLE_CENTRAL_LINK_COUNT,
        (unsigned long)ram_start);

    APP_ERROR_CHECK(sd_ble_uuid_vs_add(&SLB_BASE, &uuid_type));
    if (addr) {
        ble_gap_addr_t ga;
        memset(&ga, 0, sizeof(ga));
        ga.addr_type = BLE_GAP_ADDR_TYPE_PUBLIC;
        memcpy(ga.addr, addr, 6);
        APP_ERROR_CHECK(sd_ble_gap_addr_set(&ga));
    }
    uint8_t me[6], type;
    ble_central_addr(me, &type);
    LOG("BLE address %02x:%02x:%02x:%02x:%02x:%02x (%s)", me[5], me[4], me[3], me[2], me[1], me[0],
        type == BLE_GAP_ADDR_TYPE_PUBLIC ? "public" : "random static");
    scan_start();
}
