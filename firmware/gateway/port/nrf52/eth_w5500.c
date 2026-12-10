/* W5500 glue, see eth_w5500.h. ioLibrary: https://github.com/Wiznet/ioLibrary_Driver
 * (Ethernet/wizchip_conf.c, Ethernet/socket.c, Ethernet/W5500/w5500.c,
 * Internet/DHCP/dhcp.c), built with -D_WIZCHIP_=W5500. */
#include "eth_w5500.h"

#include <string.h>

#include "app_error.h"
#include "board_nrf52.h"
#include "dhcp.h"
#include "nrf.h"
#include "nrf_delay.h"
#include "nrf_drv_spi.h"
#include "nrf_gpio.h"
#include "console.h"
#include "socket.h"
#include "wizchip_conf.h"

#define SPI_CHUNK        255u  /* nRF52832 EasyDMA: 8-bit MAXCNT */
#define TCP_LOCAL_PORT   40000u
#define SNTP_LOCAL_PORT  12300u
#define SNTP_RETRY_MS    5000u
#define SNTP_RESYNC_MS   3600000u
#define SEND_TIMEOUT_MS  2000u
#define NTP_UNIX_OFFSET  2208988800u

static const nrf_drv_spi_t spi = NRF_DRV_SPI_INSTANCE(0);
static eth_cfg_t cfg;
static uint8_t  dhcp_buf[548];
static bool     ip_ok, link_ok, tcp_open, tcp_connecting;
static uint32_t tcp_started;
static uint16_t tcp_port = TCP_LOCAL_PORT;
static int64_t  unix_at_sync;     /* Unix ms at sync_ms, 0 = unknown */
static uint32_t sync_ms, sntp_sent_ms, sntp_next_ms;
static bool     sntp_open;
/* W5500 answered (VERSIONR 0x04) and is set up. Until then nothing below
 * touches its registers: ioLibrary busy-waits on command registers, which
 * on an empty bus (no module, wiring wrong) would hang until the watchdog. */
static bool     present;
static bool     spi_ready;
static uint32_t probe_at;
#define PROBE_EVERY_MS 5000u

extern uint32_t gw_millis(void);

/* ---------- SPI for ioLibrary ---------- */

static void cs_sel(void) { nrf_gpio_pin_clear(PIN_ETH_CS); }
static void cs_desel(void) { nrf_gpio_pin_set(PIN_ETH_CS); }

static void spi_xfer(const uint8_t *tx, size_t txn, uint8_t *rx, size_t rxn)
{
    APP_ERROR_CHECK(nrf_drv_spi_transfer(&spi, tx, (uint8_t)txn, rx, (uint8_t)rxn));
}

static uint8_t spi_rb(void)
{
    uint8_t b = 0;
    spi_xfer(NULL, 0, &b, 1);
    return b;
}

static void spi_wb(uint8_t b) { spi_xfer(&b, 1, NULL, 0); }

static void spi_rburst(uint8_t *d, uint16_t n)
{
    while (n) {
        uint16_t k = n > SPI_CHUNK ? SPI_CHUNK : n;
        spi_xfer(NULL, 0, d, k);
        d += k;
        n -= k;
    }
}

static void spi_wburst(uint8_t *d, uint16_t n)
{
    static uint8_t bounce[SPI_CHUNK]; /* EasyDMA reads RAM only */
    while (n) {
        uint16_t k = n > SPI_CHUNK ? SPI_CHUNK : n;
        memcpy(bounce, d, k);
        spi_xfer(bounce, k, NULL, 0);
        d += k;
        n -= k;
    }
}

/* ---------- init ---------- */

static void mac_from_ficr(uint8_t mac[6])
{
    uint32_t a = NRF_FICR->DEVICEADDR[0], b = NRF_FICR->DEVICEADDR[1];
    mac[0] = (uint8_t)(((b >> 8) & 0xFE) | 0x02); /* locally administered, unicast */
    mac[1] = (uint8_t)b;
    mac[2] = (uint8_t)(a >> 24);
    mac[3] = (uint8_t)(a >> 16);
    mac[4] = (uint8_t)(a >> 8);
    mac[5] = (uint8_t)a;
}

/* Reset pulse, VERSIONR check, socket buffers and address. */
static bool probe(bool verbose)
{
    nrf_gpio_cfg_output(PIN_ETH_CS);
    cs_desel();
    nrf_gpio_cfg_output(PIN_ETH_RST);
    nrf_gpio_pin_clear(PIN_ETH_RST); /* >= 500 us reset pulse, then 50 ms for the PLL */
    nrf_delay_ms(2);
    nrf_gpio_pin_set(PIN_ETH_RST);
    nrf_delay_ms(60);

    nrf_drv_spi_config_t sc = NRF_DRV_SPI_DEFAULT_CONFIG;
    sc.sck_pin = PIN_ETH_SCK;
    sc.mosi_pin = PIN_ETH_MOSI;
    sc.miso_pin = PIN_ETH_MISO;
    sc.ss_pin = NRF_DRV_SPI_PIN_NOT_USED; /* ioLibrary frames CS itself */
    sc.frequency = NRF_DRV_SPI_FREQ_8M;
    sc.mode = NRF_DRV_SPI_MODE_0;
    sc.bit_order = NRF_DRV_SPI_BIT_ORDER_MSB_FIRST;
    if (!spi_ready) {
        APP_ERROR_CHECK(nrf_drv_spi_init(&spi, &sc, NULL, NULL));
        reg_wizchip_cs_cbfunc(cs_sel, cs_desel);
        reg_wizchip_spi_cbfunc(spi_rb, spi_wb);
        reg_wizchip_spiburst_cbfunc(spi_rburst, spi_wburst);
        spi_ready = true;
    }
    uint8_t ver = getVERSIONR();
    if (ver != 0x04) {
        if (verbose) {
            LOG("W5500 not found (VERSIONR 0x%02x): check SPI wiring and 3V3; retrying every %u s", (unsigned)ver,
                (unsigned)(PROBE_EVERY_MS / 1000u));
        }
        return false;
    }
    /* socket buffers in KB: MQTT gets the room (down/cmd batches) */
    uint8_t tx[8] = {4, 2, 2, 2, 2, 2, 2, 0}, rx[8] = {8, 2, 2, 2, 2, 0, 0, 0};
    if (wizchip_init(tx, rx) != 0) return false;

    wiz_NetInfo ni;
    memset(&ni, 0, sizeof(ni));
    mac_from_ficr(ni.mac);
    if (cfg.dhcp) {
        ni.dhcp = NETINFO_DHCP;
        wizchip_setnetinfo(&ni);
        DHCP_init(SOCK_DHCP, dhcp_buf);
    } else {
        memcpy(ni.ip, cfg.ip, 4);
        memcpy(ni.sn, cfg.mask, 4);
        memcpy(ni.gw, cfg.gw, 4);
        memcpy(ni.dns, cfg.dns, 4);
        ni.dhcp = NETINFO_STATIC;
        wizchip_setnetinfo(&ni);
        ip_ok = true;
    }
    LOG("W5500 up, MAC %02x:%02x:%02x:%02x:%02x:%02x", (unsigned)ni.mac[0], (unsigned)ni.mac[1],
        (unsigned)ni.mac[2], (unsigned)ni.mac[3], (unsigned)ni.mac[4], (unsigned)ni.mac[5]);
    present = true;
    return true;
}

bool eth_init(const eth_cfg_t *c)
{
    cfg = *c;
    present = ip_ok = link_ok = tcp_open = tcp_connecting = sntp_open = false;
    probe_at = gw_millis() + PROBE_EVERY_MS;
    return probe(true);
}

bool eth_present(void) { return present; }

void eth_second(void)
{
    if (present && cfg.dhcp) DHCP_time_handler();
}

bool eth_link_up(void) { return link_ok; }
bool eth_ip_ready(void) { return present && link_ok && ip_ok; }

const uint8_t *eth_ip(void)
{
    static uint8_t ip[4];
    getSIPR(ip);
    return ip;
}

/* ---------- TCP (MQTT) ---------- */

void eth_tcp_open(uint32_t now)
{
    if (tcp_open || tcp_connecting || !eth_ip_ready()) return;
    if (++tcp_port < TCP_LOCAL_PORT) tcp_port = TCP_LOCAL_PORT; /* new port: no stale peer state */
    if (socket(SOCK_MQTT, Sn_MR_TCP, tcp_port, SF_IO_NONBLOCK) != SOCK_MQTT) return;
    int8_t r = connect(SOCK_MQTT, cfg.broker, cfg.port);
    if (r != SOCK_OK && r != SOCK_BUSY) {
        close(SOCK_MQTT);
        return;
    }
    tcp_connecting = true;
    tcp_started = now;
}

void eth_tcp_close(void)
{
    if (!present) {
        tcp_open = tcp_connecting = false;
        return;
    }
    if (tcp_open) (void)disconnect(SOCK_MQTT);
    close(SOCK_MQTT);
    tcp_open = tcp_connecting = false;
}

bool eth_tcp_is_open(void) { return tcp_open; }

int eth_tcp_send(const uint8_t *d, size_t n)
{
    if (!present) return -1;
    uint32_t t0 = gw_millis();
    while (n) {
        if (getSn_SR(SOCK_MQTT) != SOCK_ESTABLISHED) return -1;
        int32_t w = send(SOCK_MQTT, (uint8_t *)d, (uint16_t)(n > 2048 ? 2048 : n));
        if (w > 0) {
            d += w;
            n -= (size_t)w;
        } else if (w != SOCK_BUSY || gw_millis() - t0 > SEND_TIMEOUT_MS) {
            return -1;
        }
    }
    return 0;
}

int eth_tcp_recv(uint8_t *d, size_t cap)
{
    if (!present || !tcp_open) return 0;
    uint16_t avail = getSn_RX_RSR(SOCK_MQTT);
    if (!avail) return 0;
    int32_t r = recv(SOCK_MQTT, d, (uint16_t)(avail < cap ? avail : cap));
    return r > 0 ? (int)r : 0;
}

/* ---------- SNTP ---------- */

int64_t eth_unix_ms(uint32_t now) { return unix_at_sync ? unix_at_sync + (int64_t)(uint32_t)(now - sync_ms) : 0; }

static void sntp_poll(uint32_t now)
{
    if (!eth_ip_ready() || !(cfg.ntp[0] | cfg.ntp[1] | cfg.ntp[2] | cfg.ntp[3])) return;
    if (!sntp_open) {
        if (socket(SOCK_SNTP, Sn_MR_UDP, SNTP_LOCAL_PORT, SF_IO_NONBLOCK) != SOCK_SNTP) return;
        sntp_open = true;
    }
    if (getSn_RX_RSR(SOCK_SNTP) >= 48) {
        uint8_t p[64], from[4];
        uint16_t port;
        int32_t n = recvfrom(SOCK_SNTP, p, sizeof(p), from, &port);
        uint8_t mode = p[0] & 7, stratum = p[1];
        if (n >= 48 && mode == 4 && stratum > 0 && stratum < 16 && !memcmp(from, cfg.ntp, 4)) {
            uint32_t sec = (uint32_t)p[40] << 24 | (uint32_t)p[41] << 16 | (uint32_t)p[42] << 8 | p[43];
            uint32_t frac = (uint32_t)p[44] << 24 | (uint32_t)p[45] << 16 | (uint32_t)p[46] << 8 | p[47];
            /* half the round trip as the one-way delay (LAN: a few ms) */
            uint32_t rtt = now - sntp_sent_ms;
            unix_at_sync = (int64_t)(sec - NTP_UNIX_OFFSET) * 1000 + (int64_t)(((uint64_t)frac * 1000) >> 32) +
                           rtt / 2;
            sync_ms = now;
            sntp_next_ms = now + SNTP_RESYNC_MS;
            LOG("SNTP: clock set (round trip %lu ms)", (unsigned long)rtt);
        }
    }
    if ((int32_t)(now - sntp_next_ms) >= 0) {
        uint8_t q[48];
        memset(q, 0, sizeof(q));
        q[0] = 0x23; /* LI 0, version 4, mode 3 (client) */
        (void)sendto(SOCK_SNTP, q, sizeof(q), cfg.ntp, 123);
        sntp_sent_ms = now;
        sntp_next_ms = now + (unix_at_sync ? SNTP_RESYNC_MS : SNTP_RETRY_MS);
    }
}

/* ---------- poll ---------- */

eth_tcp_evt_t eth_poll(uint32_t now)
{
    if (!present) {
        /* module missing or not wired yet: look again now and then (the
         * reset pulse takes ~60 ms, BLE keeps running around it) */
        if ((int32_t)(now - probe_at) >= 0) {
            probe_at = now + PROBE_EVERY_MS;
            if (probe(false)) LOG("Ethernet: W5500 found");
        }
        return ETH_TCP_NONE;
    }
    bool link = wizphy_getphylink() == PHY_LINK_ON;
    if (link != link_ok) {
        link_ok = link;
        LOG("Ethernet link %s", link ? "up" : "down");
        if (!link && cfg.dhcp) ip_ok = false;
    }
    if (link && cfg.dhcp) {
        switch (DHCP_run()) {
        case DHCP_IP_ASSIGN:
        case DHCP_IP_CHANGED:
        case DHCP_IP_LEASED:
            if (!ip_ok) {
                const uint8_t *ip = eth_ip();
                LOG("DHCP: %u.%u.%u.%u", (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3]);
            }
            ip_ok = true;
            break;
        case DHCP_FAILED:
            ip_ok = false;
            break;
        default:
            break;
        }
    }
    sntp_poll(now);

    uint8_t sr = getSn_SR(SOCK_MQTT);
    if (tcp_connecting) {
        if (sr == SOCK_ESTABLISHED) {
            tcp_connecting = false;
            tcp_open = true;
            return ETH_TCP_OPENED;
        }
        if (sr == SOCK_CLOSED || now - tcp_started > 5000u) {
            eth_tcp_close();
            return ETH_TCP_CLOSED;
        }
    } else if (tcp_open && (sr != SOCK_ESTABLISHED || !link)) {
        eth_tcp_close(); /* CLOSE_WAIT (broker closed), timeout or cable out */
        return ETH_TCP_CLOSED;
    }
    return ETH_TCP_NONE;
}
