/*
 * Building gateway, BLE edition, on nRF52832 (S132) or nRF52840 (S140) + W5500.
 * Same engine, MQTT client and outbox as the PC build (core/); this file
 * wires them to the SoftDevice (ble_central.c), the W5500 (eth_w5500.c),
 * flash (storage.c) and the serial console (cli.c).
 *
 * Main loop (single-threaded; SoftDevice events are polled):
 *   SoftDevice events -> engine
 *   W5500: link / DHCP / SNTP / TCP -> MQTT -> engine
 *   every 100 ms: engine timers, MQTT keep-alive, outbox, status
 *   console line -> provisioning command
 */
#include <string.h>

#include "app_error.h"
#include "ble_central.h"
#include "board_nrf52.h"
#include "cli.h"
#include "console.h"
#include "eth_w5500.h"
#include "gw_app.h"
#include "nrf.h"
#include "nrf_gpio.h"
#include "nrf_sdh.h"
#include "slp/crypto_host.h"
#include "storage.h"

#define TICK_MS          100u
#define RECONNECT_MS     2000u

static gw_app_t app;
static prov_t   prov;
static bool     running;

/* ---------- time ---------- */

/* Milliseconds since boot from RTC2 (32768 Hz, 24 bit, free running on the
 * LF clock the SoftDevice starts). Called at least every 100 ms, far below
 * the 512 s wrap. RTC0 belongs to the SoftDevice, RTC1 stays free. */
static void clock_start(void)
{
    NRF_RTC2->PRESCALER = 0;
    NRF_RTC2->TASKS_START = 1;
}

/* Watchdog: 8 s; the main loop feeds it. A hang (SPI, flash, a bug) resets
 * the gateway, which serves its locks again from the stored list. */
static void wdt_start(void)
{
    NRF_WDT->CONFIG = 0x01;           /* keep running while the CPU sleeps, pause on debug halt */
    NRF_WDT->CRV = 8u * 32768u;
    NRF_WDT->RREN = 0x01;
    NRF_WDT->TASKS_START = 1;
}

static void wdt_feed(void) { NRF_WDT->RR[0] = 0x6E524635u; }

uint32_t gw_millis(void)
{
    static uint32_t last;
    static uint64_t ticks;
    uint32_t now = NRF_RTC2->COUNTER;
    ticks += (now - last) & 0xFFFFFFu;
    last = now;
    return (uint32_t)((ticks * 1000u) >> 15);
}

static int64_t op_unix_ms(void *ctx)
{
    (void)ctx;
    return eth_unix_ms(gw_millis());
}

/* ---------- engine operations ---------- */

static void op_key_set(void *ctx, slp_key_handle_t h, const uint8_t k[16])
{
    (void)ctx;
    slp_host_key_set(h, k);
}

static void op_log(void *ctx, const char *m)
{
    (void)ctx;
    LOG("%s", m);
}

static int tcp_send(void *ctx, const uint8_t *d, size_t n)
{
    (void)ctx;
    return eth_tcp_send(d, n);
}

static void config_save(void *ctx, const char *json, size_t n)
{
    (void)ctx;
    if (!storage_config_save(json, n)) LOG("config: not stored (too large or flash busy)");
}

static void leds(void)
{
    nrf_gpio_pin_write(PIN_LED_NET, !(running && gw_app_online(&app)));
#ifdef PIN_LED_CLOCK
    nrf_gpio_pin_write(PIN_LED_CLOCK, !(eth_unix_ms(gw_millis()) != 0));
    nrf_gpio_pin_write(PIN_LED_LOCKS, !(running && gw_ready_count(&app.gw) > 0));
    nrf_gpio_pin_write(PIN_LED_SETUP, running);
#endif
}

/* ---------- start ---------- */

static void start_gateway(void)
{
    slp_host_key_set(GW_KEY_WRAP, prov.k_wrap); /* see docs: APPROTECT on production boards */

    gw_app_cfg_t c;
    memset(&c, 0, sizeof(c));
    memcpy(c.tenant, prov.tenant, sizeof(c.tenant));
    memcpy(c.id, prov.id, sizeof(c.id));
    c.eui = prov.eui;
    c.max_conns = prov.max_conns ? prov.max_conns : GW_MAX_CONNS;
    c.mqtt_user = prov.mqtt_user[0] ? prov.mqtt_user : NULL;
    c.mqtt_pass = prov.mqtt_user[0] ? prov.mqtt_pass : NULL;
    gw_ops_t radio = {ble_central_connect, ble_central_disconnect, ble_central_write, NULL, op_key_set,
                      op_unix_ms, op_log, NULL, NULL};
    gw_app_ops_t aops = {tcp_send, config_save, NULL};
    gw_app_init(&app, &c, &radio, &aops, storage_fc_boot());

    size_t n = 0;
    const char *saved = storage_config(&n);
    if (saved) gw_app_load_config(&app, saved, n, gw_millis()); /* serve the locks before the backhaul is up */

    ble_central_init(&app, prov.ble_addr_set ? prov.ble_addr : NULL);
    if (!eth_init(&prov.net)) LOG("Ethernet: no W5500 yet, BLE runs on its own; the module is picked up when it answers");
    running = true;
    int locks = 0;
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) locks += app.gw.locks[i].used;
    LOG("gateway %s (EUI %08lx%08lx): up to %u BLE links, %d locks in the stored list", prov.id,
        (unsigned long)(prov.eui >> 32), (unsigned long)prov.eui, (unsigned)c.max_conns, locks);
}

int main(void)
{
    nrf_gpio_cfg_output(PIN_LED_NET);
#ifdef PIN_LED_CLOCK
    nrf_gpio_cfg_output(PIN_LED_CLOCK);
    nrf_gpio_cfg_output(PIN_LED_LOCKS);
    nrf_gpio_cfg_output(PIN_LED_SETUP);
#endif
    console_init();
    LOG("smart-lock BLE gateway, " BOARD_NAME " + W5500");
    uint32_t rr = NRF_POWER->RESETREAS;
    NRF_POWER->RESETREAS = rr; /* write 1 to clear */
    LOG("reset reason 0x%08lx%s%s%s%s", (unsigned long)rr, (rr & 1u) ? " pin" : "", (rr & 2u) ? " WATCHDOG" : "",
        (rr & 4u) ? " software" : "", (rr & 8u) ? " LOCKUP" : "");

    APP_ERROR_CHECK(nrf_sdh_enable_request()); /* LF clock for RTC2; FDS writes through the SoftDevice */
    clock_start();
    wdt_start();
    storage_init();
    memset(&prov, 0, sizeof(prov));
    if (!storage_prov_load(&prov) || !prov_complete(&prov)) {
        prov.net.dhcp = true;
        prov.net.port = 1883;
        LOG("not provisioned: enter the settings, then 'save' (type 'show')");
    } else {
        start_gateway();
    }

    uint32_t last_tick = 0, last_sec = 0, retry_at = 0;
    for (;;) {
        wdt_feed();
        nrf_sdh_evts_poll();
        uint32_t now = gw_millis();
        const char *line = console_line();
        if (line) cli_exec(line, &prov, running ? &app : NULL);
        if (!running) {
            leds();
            continue;
        }

        switch (eth_poll(now)) {
        case ETH_TCP_OPENED:
            LOG("broker: TCP connected");
            gw_app_tcp_opened(&app, now);
            break;
        case ETH_TCP_CLOSED:
            if (app.mqtt.state != MQTT_OFF) LOG("broker: connection lost");
            gw_app_tcp_closed(&app);
            retry_at = now + RECONNECT_MS;
            break;
        default:
            break;
        }
        if (!eth_tcp_is_open() && eth_ip_ready() && (int32_t)(now - retry_at) >= 0) {
            eth_tcp_open(now);
            retry_at = now + RECONNECT_MS;
        }
        static uint8_t rx[512];
        int n;
        while ((n = eth_tcp_recv(rx, sizeof(rx))) > 0) {
            if (!gw_app_tcp_input(&app, rx, (size_t)n, now)) {
                eth_tcp_close();
                gw_app_tcp_closed(&app);
                retry_at = now + RECONNECT_MS;
                break;
            }
        }

        if (now - last_tick >= TICK_MS) {
            last_tick = now;
            if (!gw_app_tick(&app, now) && eth_tcp_is_open()) {
                LOG("broker: %s", app.mqtt.ping_out ? "no PINGRESP" : "no CONNACK within 10 s");
                eth_tcp_close();
                gw_app_tcp_closed(&app);
                retry_at = now + RECONNECT_MS;
            }
            storage_fc_check(app.gw.fc);
            leds();
        }
        if (now - last_sec >= 1000u) {
            last_sec = now;
            eth_second();
        }
    }
}

/* Errors: print and restart (the gateway must come back on its own).
 * A SoftDevice assert arrives here at high priority, where the UART
 * interrupt cannot run, so the line goes out through console_panic. */
void app_error_fault_handler(uint32_t id, uint32_t pc, uint32_t info)
{
    if (id == NRF_FAULT_ID_SDK_ERROR && info) {
        const error_info_t *e = (const error_info_t *)info;
        console_panic("fatal: error %lu at %s:%lu: restarting", (unsigned long)e->err_code,
                      e->p_file_name ? (const char *)e->p_file_name : "?", (unsigned long)e->line_num);
    } else {
        console_panic("fatal error id 0x%08lx pc 0x%08lx info 0x%08lx: restarting", (unsigned long)id,
                      (unsigned long)pc, (unsigned long)info);
    }
    NVIC_SystemReset();
}

/* HardFault: print where it happened instead of spinning until the watchdog. */
void hardfault_report(const uint32_t *sp) __attribute__((used));
void hardfault_report(const uint32_t *sp)
{
    console_panic("HardFault pc 0x%08lx lr 0x%08lx cfsr 0x%08lx hfsr 0x%08lx bfar 0x%08lx: restarting",
                  (unsigned long)sp[6], (unsigned long)sp[5], (unsigned long)SCB->CFSR,
                  (unsigned long)SCB->HFSR, (unsigned long)SCB->BFAR);
    NVIC_SystemReset();
}

__attribute__((naked)) void HardFault_Handler(void)
{
    __asm volatile("tst lr, #4\n"
                   "ite eq\n"
                   "mrseq r0, msp\n"
                   "mrsne r0, psp\n"
                   "b hardfault_report\n");
}
