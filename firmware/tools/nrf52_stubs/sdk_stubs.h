/*
 * Compile-check stubs: the subset of nRF5 SDK 17.1 / S132 v7 / WIZnet
 * ioLibrary declarations the gateway port uses, with the same names and
 * types. Only for firmware/tools/nrf52_check.sh when the real SDK is not
 * installed; the real build (port/nrf52/Makefile) never sees this file.
 */
#ifndef SDK_STUBS_H
#define SDK_STUBS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t ret_code_t;
#define NRF_SUCCESS 0
#define NRF_ERROR_NO_MEM 4
#define NRF_ERROR_RESOURCES 19
#define APP_ERROR_CHECK(e) do { if ((e) != NRF_SUCCESS) for (;;) {} } while (0)
#define APP_IRQ_PRIORITY_LOWEST 7
#define NRF_FAULT_ID_SDK_ERROR 0x4001
typedef struct { uint32_t line_num; uint8_t const *p_file_name; uint32_t err_code; } error_info_t;

/* nrf.h */
typedef struct { volatile uint32_t DEVICEID[2]; volatile uint32_t DEVICEADDR[2]; } NRF_FICR_Type;
typedef struct { volatile uint32_t PRESCALER, TASKS_START, COUNTER; } NRF_RTC_Type;
extern NRF_FICR_Type *NRF_FICR;
extern NRF_RTC_Type *NRF_RTC2;
typedef struct { volatile uint32_t CONFIG, CRV, RREN, TASKS_START, RR[8]; } NRF_WDT_Type;
extern NRF_WDT_Type *NRF_WDT;
typedef struct { volatile uint32_t TXD, RXD, RTS, CTS; } NRF_UARTE_PSEL_Type;
typedef struct { volatile uint32_t TASKS_STARTTX, TASKS_STOPTX, EVENTS_ENDTX, EVENTS_TXSTOPPED, INTENCLR, ENABLE, BAUDRATE, CONFIG; NRF_UARTE_PSEL_Type PSEL; struct { volatile uint32_t PTR, MAXCNT; } TXD; } NRF_UARTE_Type;
extern NRF_UARTE_Type *NRF_UARTE0;
extern NRF_UARTE_Type *NRF_UARTE1;
typedef struct { volatile uint32_t RESETREAS; } NRF_POWER_Type;
extern NRF_POWER_Type *NRF_POWER;
typedef struct { volatile uint32_t CFSR, HFSR, BFAR, MMFAR; } SCB_Type;
extern SCB_Type *SCB;
void NVIC_SystemReset(void);
#define SD_EVT_IRQHandler SWI2_EGU2_IRQHandler /* nrf_sdm.h */

/* nrf_gpio.h / nrf_delay.h */
void nrf_gpio_cfg_output(uint32_t pin);
void nrf_gpio_pin_set(uint32_t pin);
void nrf_gpio_pin_clear(uint32_t pin);
void nrf_gpio_pin_write(uint32_t pin, uint32_t value);
typedef enum { NRF_GPIO_PIN_NOPULL = 0, NRF_GPIO_PIN_PULLDOWN = 1, NRF_GPIO_PIN_PULLUP = 3 } nrf_gpio_pin_pull_t;
void nrf_gpio_cfg_input(uint32_t pin, nrf_gpio_pin_pull_t pull);
uint32_t nrf_gpio_pin_read(uint32_t pin);
void nrf_delay_ms(uint32_t ms);
void nrf_delay_us(uint32_t us);

/* nrf_drv_spi.h */
typedef struct { uint8_t inst; } nrf_drv_spi_t;
#define NRF_DRV_SPI_INSTANCE(id) { id }
#define NRF_DRV_SPI_PIN_NOT_USED 0xFF
typedef enum { NRF_DRV_SPI_FREQ_1M = 0x10000000, NRF_DRV_SPI_FREQ_4M = 0x40000000, NRF_DRV_SPI_FREQ_8M = 0x80000000 } nrf_drv_spi_frequency_t;
typedef enum { NRF_DRV_SPI_MODE_0 = 0 } nrf_drv_spi_mode_t;
typedef enum { NRF_DRV_SPI_BIT_ORDER_MSB_FIRST = 0 } nrf_drv_spi_bit_order_t;
typedef struct {
    uint8_t sck_pin, mosi_pin, miso_pin, ss_pin, irq_priority, orc;
    nrf_drv_spi_frequency_t frequency;
    nrf_drv_spi_mode_t mode;
    nrf_drv_spi_bit_order_t bit_order;
} nrf_drv_spi_config_t;
#define NRF_DRV_SPI_DEFAULT_CONFIG { 0xFF, 0xFF, 0xFF, 0xFF, 6, 0xFF, NRF_DRV_SPI_FREQ_8M, NRF_DRV_SPI_MODE_0, NRF_DRV_SPI_BIT_ORDER_MSB_FIRST }
typedef void (*nrf_drv_spi_evt_handler_t)(void *evt, void *ctx);
ret_code_t nrf_drv_spi_init(nrf_drv_spi_t const *spi, nrf_drv_spi_config_t const *cfg, nrf_drv_spi_evt_handler_t h, void *ctx);
void nrf_drv_spi_uninit(nrf_drv_spi_t const *spi);
ret_code_t nrf_drv_spi_transfer(nrf_drv_spi_t const *spi, uint8_t const *tx, uint8_t txn, uint8_t *rx, uint8_t rxn);

/* app_uart.h / nrf_uart.h */
#define UART_PIN_DISCONNECTED 0xFFFFFFFF
typedef enum { APP_UART_FLOW_CONTROL_DISABLED } app_uart_flow_control_t;
typedef enum { NRF_UART_BAUDRATE_115200 = 0x01D7E000 } nrf_uart_baudrate_t;
typedef struct {
    uint32_t rx_pin_no, tx_pin_no, rts_pin_no, cts_pin_no;
    app_uart_flow_control_t flow_control;
    bool use_parity;
    uint32_t baud_rate;
} app_uart_comm_params_t;
typedef struct { int evt_type; } app_uart_evt_t;
typedef void (*app_uart_event_handler_t)(app_uart_evt_t *e);
uint32_t app_uart_init(const app_uart_comm_params_t *p, void *buffers, app_uart_event_handler_t h, int prio);
#define APP_UART_FIFO_INIT(P, RX, TX, H, PRIO, ERR) do { (void)(RX); (void)(TX); ERR = app_uart_init(P, NULL, H, PRIO); } while (0)
uint32_t app_uart_put(uint8_t c);
uint32_t app_uart_get(uint8_t *c);

/* fds.h */
#define FDS_ERR_NO_SPACE_IN_FLASH 0x860A
typedef enum { FDS_EVT_INIT, FDS_EVT_WRITE, FDS_EVT_UPDATE, FDS_EVT_DEL_RECORD, FDS_EVT_DEL_FILE, FDS_EVT_GC } fds_evt_id_t;
typedef struct { fds_evt_id_t id; ret_code_t result; } fds_evt_t;
typedef void (*fds_cb_t)(fds_evt_t const *e);
typedef struct { uint32_t record_id; uint32_t const *p_record; uint16_t gc_run_count; bool record_is_open; } fds_record_desc_t;
typedef struct { uint32_t const *p_addr; uint16_t page; } fds_find_token_t;
typedef struct { uint16_t record_key; uint16_t length_words; uint16_t file_id; uint16_t crc16; uint32_t record_id; } fds_header_t;
typedef struct { fds_header_t const *p_header; void const *p_data; } fds_flash_record_t;
typedef struct { uint16_t file_id; uint16_t key; struct { void const *p_data; uint32_t length_words; } data; } fds_record_t;
typedef struct { uint16_t pages_available, open_records, valid_records, dirty_records, words_reserved, words_used, largest_contig, freeable_words; bool corruption; } fds_stat_t;
ret_code_t fds_register(fds_cb_t cb);
ret_code_t fds_init(void);
ret_code_t fds_record_find(uint16_t file, uint16_t key, fds_record_desc_t *d, fds_find_token_t *t);
ret_code_t fds_record_open(fds_record_desc_t *d, fds_flash_record_t *r);
ret_code_t fds_record_close(fds_record_desc_t *d);
ret_code_t fds_record_write(fds_record_desc_t *d, fds_record_t const *r);
ret_code_t fds_record_update(fds_record_desc_t *d, fds_record_t const *r);
ret_code_t fds_record_delete(fds_record_desc_t *d);
ret_code_t fds_gc(void);
ret_code_t fds_stat(fds_stat_t *s);
ret_code_t fds_file_delete(uint16_t file);

/* nrf_sdh.h / nrf_sdh_ble.h */
#define NRF_SDH_BLE_CENTRAL_LINK_COUNT 15
ret_code_t nrf_sdh_enable_request(void);
bool nrf_sdh_is_enabled(void);
void nrf_sdh_evts_poll(void);
ret_code_t nrf_sdh_ble_default_cfg_set(uint8_t tag, uint32_t *ram_start);
ret_code_t nrf_sdh_ble_enable(uint32_t *ram_start);

/* ble.h, ble_gap.h, ble_gattc.h, ble_gatts.h, ble_hci.h (S132 v7) */
#define BLE_CONN_HANDLE_INVALID 0xFFFF
#define BLE_HCI_REMOTE_USER_TERMINATED_CONNECTION 0x13
#define BLE_GAP_SCAN_BUFFER_MIN 31
#define BLE_GAP_PHY_AUTO 0
#define BLE_GAP_PHY_1MBPS 1
#define BLE_GAP_SCAN_FP_ACCEPT_ALL 0
#define BLE_GAP_TIMEOUT_SRC_CONN 2
#define BLE_GAP_SEC_STATUS_PAIRING_NOT_SUPP 0x85
#define BLE_GATT_OP_WRITE_REQ 1
#define BLE_GATT_OP_WRITE_CMD 2
#define BLE_GATT_HVX_NOTIFICATION 1
#define BLE_GATT_STATUS_SUCCESS 0
#define BLE_UUID_DESCRIPTOR_CLIENT_CHAR_CONFIG 0x2902
enum {
    BLE_GAP_EVT_CONNECTED = 0x10, BLE_GAP_EVT_DISCONNECTED, BLE_GAP_EVT_CONN_PARAM_UPDATE, BLE_GAP_EVT_SEC_PARAMS_REQUEST,
    BLE_GAP_EVT_TIMEOUT = 0x1B, BLE_GAP_EVT_ADV_REPORT = 0x1D, BLE_GAP_EVT_CONN_PARAM_UPDATE_REQUEST = 0x1F,
    BLE_GAP_EVT_PHY_UPDATE_REQUEST = 0x21, BLE_GAP_EVT_DATA_LENGTH_UPDATE_REQUEST = 0x23,
    BLE_GATTC_EVT_BASE = 0x30, BLE_GATTC_EVT_PRIM_SRVC_DISC_RSP = 0x30, BLE_GATTC_EVT_REL_DISC_RSP,
    BLE_GATTC_EVT_CHAR_DISC_RSP, BLE_GATTC_EVT_DESC_DISC_RSP, BLE_GATTC_EVT_ATTR_INFO_DISC_RSP,
    BLE_GATTC_EVT_CHAR_VAL_BY_UUID_READ_RSP, BLE_GATTC_EVT_READ_RSP, BLE_GATTC_EVT_CHAR_VALS_READ_RSP,
    BLE_GATTC_EVT_WRITE_RSP, BLE_GATTC_EVT_HVX, BLE_GATTC_EVT_EXCHANGE_MTU_RSP, BLE_GATTC_EVT_TIMEOUT,
    BLE_GATTC_EVT_WRITE_CMD_TX_COMPLETE, BLE_GATTC_EVT_LAST = 0x4F,
    BLE_GATTS_EVT_SYS_ATTR_MISSING = 0x52, BLE_GATTS_EVT_EXCHANGE_MTU_REQUEST = 0x55, BLE_GATTS_EVT_TIMEOUT = 0x56,
};
typedef struct { uint8_t uuid128[16]; } ble_uuid128_t;
typedef struct { uint16_t uuid; uint8_t type; } ble_uuid_t;
typedef struct { uint8_t addr_id_peer : 1; uint8_t addr_type : 7; uint8_t addr[6]; } ble_gap_addr_t;
typedef struct { uint8_t *p_data; uint16_t len; } ble_data_t;
typedef struct {
    uint8_t extended : 1, report_incomplete_evts : 1, active : 1, filter_policy : 2;
    uint8_t scan_phys;
    uint16_t interval, window, timeout;
    uint8_t channel_mask[5];
} ble_gap_scan_params_t;
typedef struct { uint16_t min_conn_interval, max_conn_interval, slave_latency, conn_sup_timeout; } ble_gap_conn_params_t;
typedef struct { uint8_t tx_phys, rx_phys; } ble_gap_phys_t;
typedef struct { uint16_t connectable : 1, scannable : 1, directed : 1, scan_response : 1, extended_pdu : 1, status : 2, reserved : 9; } ble_gap_adv_report_type_t;
typedef struct { ble_gap_adv_report_type_t type; ble_gap_addr_t peer_addr; ble_gap_addr_t direct_addr; uint8_t primary_phy, secondary_phy; int8_t tx_power; int8_t rssi; uint8_t ch_index, set_id; uint16_t data_id; ble_data_t data; } ble_gap_evt_adv_report_t;
typedef struct {
    uint16_t conn_handle;
    union {
        struct { ble_gap_addr_t peer_addr; uint8_t role; ble_gap_conn_params_t conn_params; } connected;
        struct { uint8_t reason; } disconnected;
        struct { uint8_t src; } timeout;
        ble_gap_evt_adv_report_t adv_report;
        struct { ble_gap_conn_params_t conn_params; } conn_param_update_request;
    } params;
} ble_gap_evt_t;
typedef struct { uint16_t start_handle, end_handle; } ble_gattc_handle_range_t;
typedef struct { ble_uuid_t uuid; ble_gattc_handle_range_t handle_range; } ble_gattc_service_t;
typedef struct { ble_uuid_t uuid; uint8_t char_props; uint8_t char_ext_props : 1; uint16_t handle_decl, handle_value; } ble_gattc_char_t;
typedef struct { uint16_t handle; ble_uuid_t uuid; } ble_gattc_desc_t;
typedef struct { uint16_t count; ble_gattc_service_t services[1]; } ble_gattc_evt_prim_srvc_disc_rsp_t;
typedef struct { uint16_t count; ble_gattc_char_t chars[1]; } ble_gattc_evt_char_disc_rsp_t;
typedef struct { uint16_t count; ble_gattc_desc_t descs[1]; } ble_gattc_evt_desc_disc_rsp_t;
typedef struct { uint16_t handle; uint8_t type; uint16_t len; uint8_t data[1]; } ble_gattc_evt_hvx_t;
typedef struct {
    uint16_t conn_handle, gatt_status, error_handle;
    union {
        ble_gattc_evt_prim_srvc_disc_rsp_t prim_srvc_disc_rsp;
        ble_gattc_evt_char_disc_rsp_t char_disc_rsp;
        ble_gattc_evt_desc_disc_rsp_t desc_disc_rsp;
        ble_gattc_evt_hvx_t hvx;
        struct { uint16_t server_rx_mtu; } exchange_mtu_rsp;
        struct { uint8_t count; } write_cmd_tx_complete;
    } params;
} ble_gattc_evt_t;
typedef struct { uint16_t handle; ble_uuid_t uuid; uint8_t op, auth_required; uint16_t offset, len; uint8_t data[1]; } ble_gatts_evt_write_t;
typedef struct { uint16_t conn_handle; union { struct { uint16_t client_rx_mtu; } exchange_mtu_request; ble_gatts_evt_write_t write; } params; } ble_gatts_evt_t;
typedef struct { uint16_t evt_id, evt_len; } ble_evt_hdr_t;
typedef struct { ble_evt_hdr_t header; union { ble_gap_evt_t gap_evt; ble_gattc_evt_t gattc_evt; ble_gatts_evt_t gatts_evt; } evt; } ble_evt_t;
typedef struct { uint8_t write_op, flags; uint16_t handle, offset, len; uint8_t const *p_value; } ble_gattc_write_params_t;
typedef struct { uint8_t adv_set_count, periph_role_count, central_role_count, central_sec_count; uint8_t qos_channel_survey_role_available : 1; } ble_gap_cfg_role_count_t;
typedef struct { uint8_t write_cmd_tx_queue_size; } ble_gattc_conn_cfg_t;
typedef struct { uint8_t hvn_tx_queue_size; } ble_gatts_conn_cfg_t;
typedef union {
    struct { uint8_t conn_cfg_tag; union { ble_gattc_conn_cfg_t gattc_conn_cfg; ble_gatts_conn_cfg_t gatts_conn_cfg; } params; } conn_cfg;
    union { ble_gap_cfg_role_count_t role_count_cfg; } gap_cfg;
} ble_cfg_t;
#define BLE_GAP_CFG_ROLE_COUNT 0x40
#define BLE_CONN_CFG_GATTC 0x22
#define BLE_CONN_CFG_GATTS 0x23
/* peripheral side (lock prototype, firmware/lock/port/nrf52) */
#define BLE_GATTS_EVT_WRITE 0x50
#define BLE_GAP_ADV_SET_HANDLE_NOT_SET 0xFF
#define BLE_GAP_ADV_TYPE_CONNECTABLE_SCANNABLE_UNDIRECTED 0x01
#define BLE_GAP_ADV_FP_ANY 0x00
#define BLE_GAP_ADV_FP_FILTER_CONNREQ 0x02
#define BLE_GATTS_SRVC_TYPE_PRIMARY 0x01
#define BLE_GATTS_VLOC_STACK 0x01
typedef struct { uint8_t sm : 4; uint8_t lv : 4; } ble_gap_conn_sec_mode_t;
#define BLE_GAP_CONN_SEC_MODE_SET_OPEN(p) do { (p)->sm = 1; (p)->lv = 1; } while (0)
#define BLE_GAP_CONN_SEC_MODE_SET_NO_ACCESS(p) do { (p)->sm = 0; (p)->lv = 0; } while (0)
typedef struct { uint8_t type; uint8_t anonymous : 1; uint8_t include_tx_power : 1; } ble_gap_adv_properties_t;
typedef struct {
    ble_gap_adv_properties_t properties;
    ble_gap_addr_t const *p_peer_addr;
    uint32_t interval;
    uint16_t duration;
    uint8_t max_adv_evts;
    uint8_t channel_mask[5];
    uint8_t filter_policy, primary_phy, secondary_phy;
    uint8_t set_id : 4, scan_req_notification : 1;
} ble_gap_adv_params_t;
typedef struct { ble_data_t adv_data, scan_rsp_data; } ble_gap_adv_data_t;
typedef struct {
    uint8_t broadcast : 1, read : 1, write_wo_resp : 1, write : 1, notify : 1, indicate : 1, auth_signed_wr : 1;
} ble_gatt_char_props_t;
typedef struct { uint8_t reliable_wr : 1, wr_aux : 1; } ble_gatt_char_ext_props_t;
typedef struct {
    ble_gap_conn_sec_mode_t read_perm, write_perm;
    uint8_t vlen : 1, vloc : 2, rd_auth : 1, wr_auth : 1;
} ble_gatts_attr_md_t;
typedef struct {
    ble_gatt_char_props_t char_props;
    ble_gatt_char_ext_props_t char_ext_props;
    uint8_t const *p_char_user_desc;
    uint16_t char_user_desc_max_size, char_user_desc_size;
    void const *p_char_pf;
    ble_gatts_attr_md_t const *p_user_desc_md, *p_cccd_md, *p_sccd_md;
} ble_gatts_char_md_t;
typedef struct {
    ble_uuid_t const *p_uuid;
    ble_gatts_attr_md_t const *p_attr_md;
    uint16_t init_len, init_offs, max_len;
    uint8_t *p_value;
} ble_gatts_attr_t;
typedef struct { uint16_t value_handle, user_desc_handle, cccd_handle, sccd_handle; } ble_gatts_char_handles_t;
typedef struct { uint16_t handle; uint8_t type; uint16_t offset; uint16_t *p_len; uint8_t const *p_data; } ble_gatts_hvx_params_t;
uint32_t sd_ble_gap_adv_set_configure(uint8_t *h, ble_gap_adv_data_t const *d, ble_gap_adv_params_t const *p);
uint32_t sd_ble_gap_adv_start(uint8_t h, uint8_t tag);
uint32_t sd_ble_gap_adv_stop(uint8_t h);
uint32_t sd_ble_gap_whitelist_set(ble_gap_addr_t const *const *addrs, uint8_t len);
uint32_t sd_ble_gap_device_name_set(ble_gap_conn_sec_mode_t const *m, uint8_t const *name, uint16_t len);
uint32_t sd_ble_gatts_service_add(uint8_t type, ble_uuid_t const *u, uint16_t *handle);
uint32_t sd_ble_gatts_characteristic_add(uint16_t svc, ble_gatts_char_md_t const *md, ble_gatts_attr_t const *v,
                                         ble_gatts_char_handles_t *h);
uint32_t sd_ble_gatts_hvx(uint16_t conn, ble_gatts_hvx_params_t const *p);
uint32_t sd_rand_application_vector_get(uint8_t *p, uint8_t len);
#define BLE_GAP_ADDR_TYPE_PUBLIC 0
uint32_t sd_ble_gap_addr_set(ble_gap_addr_t const *a);
uint32_t sd_ble_gap_addr_get(ble_gap_addr_t *a);
uint32_t sd_ble_cfg_set(uint32_t id, ble_cfg_t const *cfg, uint32_t ram_base);
uint32_t sd_ble_uuid_vs_add(ble_uuid128_t const *base, uint8_t *type);
uint32_t sd_ble_gap_scan_start(ble_gap_scan_params_t const *p, ble_data_t const *buf);
uint32_t sd_ble_gap_scan_stop(void);
uint32_t sd_ble_gap_connect(ble_gap_addr_t const *a, ble_gap_scan_params_t const *s, ble_gap_conn_params_t const *c, uint8_t tag);
uint32_t sd_ble_gap_connect_cancel(void);
uint32_t sd_ble_gap_disconnect(uint16_t conn, uint8_t reason);
uint32_t sd_ble_gap_conn_param_update(uint16_t conn, ble_gap_conn_params_t const *p);
uint32_t sd_ble_gap_data_length_update(uint16_t conn, void const *p, void *limit);
uint32_t sd_ble_gap_phy_update(uint16_t conn, ble_gap_phys_t const *p);
uint32_t sd_ble_gap_sec_params_reply(uint16_t conn, uint8_t status, void const *p, void const *k);
uint32_t sd_ble_gattc_primary_services_discover(uint16_t conn, uint16_t start, ble_uuid_t const *u);
uint32_t sd_ble_gattc_characteristics_discover(uint16_t conn, ble_gattc_handle_range_t const *r);
uint32_t sd_ble_gattc_descriptors_discover(uint16_t conn, ble_gattc_handle_range_t const *r);
uint32_t sd_ble_gattc_write(uint16_t conn, ble_gattc_write_params_t const *w);
uint32_t sd_ble_gattc_exchange_mtu_request(uint16_t conn, uint16_t mtu);
uint32_t sd_ble_gatts_exchange_mtu_reply(uint16_t conn, uint16_t mtu);
uint32_t sd_ble_gatts_sys_attr_set(uint16_t conn, uint8_t const *d, uint16_t len, uint32_t flags);
typedef void (*nrf_sdh_ble_evt_handler_t)(ble_evt_t const *e, void *ctx);
#define NRF_SDH_BLE_OBSERVER(name, prio, handler, ctx) \
    const struct { nrf_sdh_ble_evt_handler_t h; void *c; } name = { handler, ctx }

/* WIZnet ioLibrary (socket.h, wizchip_conf.h, w5500.h, dhcp.h) */
#define SOCK_OK 1
#define SOCK_BUSY 0
#define SF_IO_NONBLOCK 0x01
#define Sn_MR_TCP 0x01
#define Sn_MR_UDP 0x02
#define SOCK_CLOSED 0x00
#define SOCK_ESTABLISHED 0x17
#define PHY_LINK_ON 1
typedef enum { NETINFO_STATIC = 1, NETINFO_DHCP } dhcp_mode;
typedef struct { uint8_t mac[6], ip[4], sn[4], gw[4], dns[4]; dhcp_mode dhcp; } wiz_NetInfo;
enum { DHCP_FAILED = 0, DHCP_RUNNING, DHCP_IP_ASSIGN, DHCP_IP_CHANGED, DHCP_IP_LEASED, DHCP_STOPPED };
int8_t socket(uint8_t sn, uint8_t protocol, uint16_t port, uint8_t flag);
int8_t close(uint8_t sn);
int8_t connect(uint8_t sn, uint8_t *addr, uint16_t port);
int8_t disconnect(uint8_t sn);
int32_t send(uint8_t sn, uint8_t *buf, uint16_t len);
int32_t recv(uint8_t sn, uint8_t *buf, uint16_t len);
int32_t sendto(uint8_t sn, uint8_t *buf, uint16_t len, uint8_t *addr, uint16_t port);
int32_t recvfrom(uint8_t sn, uint8_t *buf, uint16_t len, uint8_t *addr, uint16_t *port);
uint8_t getSn_SR(uint8_t sn);
uint16_t getSn_TX_FSR(uint8_t sn); /* w5500.h */
void wiz_recv_data(uint8_t sn, uint8_t *buf, uint16_t len);
void setSn_CR(uint8_t sn, uint8_t cr);
uint8_t getSn_CR(uint8_t sn);
#define Sn_CR_RECV 0x40
uint16_t getSn_RX_RSR(uint8_t sn);
uint8_t getVERSIONR(void);
void getSIPR(uint8_t *ip);
int8_t wizchip_init(uint8_t *txsize, uint8_t *rxsize);
void wizchip_setnetinfo(wiz_NetInfo *ni);
int8_t wizphy_getphylink(void);
void reg_wizchip_cs_cbfunc(void (*sel)(void), void (*desel)(void));
void reg_wizchip_spi_cbfunc(uint8_t (*rb)(void), void (*wb)(uint8_t));
void reg_wizchip_spiburst_cbfunc(void (*rb)(uint8_t *, uint16_t), void (*wb)(uint8_t *, uint16_t));
void DHCP_init(uint8_t s, uint8_t *buf);
uint8_t DHCP_run(void);
void DHCP_time_handler(void);
#endif
