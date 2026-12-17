/*
 * Console commands:
 *   show                         provisioning
 *   status                       links, queue, backhaul, clock
 *   id gw-1-1 | tenant school-demo | eui 6a00000000000101
 *   kwrap <32 hex>               key-wrapping key from the platform
 *   sim <building> <index>       demo platform: id, EUI, K_wrap and BLE address
 *                                of that simulated gateway (simulator master key)
 *   bleaddr <12 hex, MSB first> | bleaddr auto   BLE address the locks whitelist
 *   dhcp | ip <ip> <mask> <gw> [dns]
 *   broker <ip>[:port] | ntp <ip>
 *   mqtt <user> <pass> | mqtt -
 *   maxconns <1..15>
 *   save                         store and reboot
 *   erase                        forget provisioning and the lock list
 *   flash                        FDS statistics (records, pages, corruption)
 *   eth                          W5500 wiring check (MISO, manual SPI, 1/4/8 MHz)
 *   ethpin sck|mosi|cs|rst 0|1   hold a pin for a multimeter; ethpin off
 *   reboot
 * Factory (tools/provision, docs/manufacturing.md), one answer line each:
 *   info                         info role=gateway fw=<ver> id=<id|-> eui=<16 hex|-> prov=0|1
 *   devid                        devid <chip ID, 16 hex> addr <BLE address, 12 hex MSB first> type public|random
 *   kcv                          kcv kwrap=<6 hex>  (AES-128(K_wrap, 0^16)[0..2]; keys are never printed)
 */
#include "cli.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ble_central.h"
#include "console.h"
#include "nrf.h"
#include "slp/crypto_host.h"

extern uint32_t gw_millis(void);

/* Give the UART time to send what is queued (512 bytes at 115200 baud is
 * about 45 ms) so the last lines are not lost to the reset. */
static void reboot(void)
{
    uint32_t t = gw_millis();
    while (gw_millis() - t < 100) {
    }
    NVIC_SystemReset();
}

static bool ip4(const char *s, uint8_t out[4])
{
    unsigned a, b, c, d;
    if (!s || sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return false;
    out[0] = (uint8_t)a, out[1] = (uint8_t)b, out[2] = (uint8_t)c, out[3] = (uint8_t)d;
    return true;
}

static bool hex(const char *s, uint8_t *out, size_t n)
{
    if (!s || strlen(s) != 2 * n) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return false;
        out[i] = (uint8_t)v;
    }
    return true;
}

static void copy(char *dst, size_t cap, const char *src)
{
    if (src) snprintf(dst, cap, "%s", src);
}

bool prov_complete(const prov_t *p)
{
    static const uint8_t zero[16];
    return p->id[0] && p->tenant[0] && p->eui && memcmp(p->k_wrap, zero, 16) && p->net.port &&
           (p->net.broker[0] | p->net.broker[1] | p->net.broker[2] | p->net.broker[3]);
}

/* The demo platform derives every key from one master key
 * (common/slpgo/simnet): K = AES-128(master, tag | 0^7 | EUI big-endian). */
static void sim_key(uint8_t tag, uint64_t eui, uint8_t out[16])
{
    static const uint8_t master[16] = {'s', 'm', 'a', 'r', 't', 'l', 'o', 'c', 'k', '-', 's', 'i', 'm', '-', '0', '1'};
    uint8_t in[16] = {tag};
    for (int i = 0; i < 8; i++) in[8 + i] = (uint8_t)(eui >> (56 - 8 * i));
    slp_aes128_encrypt(master, in, out);
}

static void show(const prov_t *p)
{
    const eth_cfg_t *n = &p->net;
    LOG("id %s  tenant %s  eui %08lx%08lx  kwrap %s", p->id, p->tenant, (unsigned long)(p->eui >> 32),
        (unsigned long)p->eui, p->k_wrap[0] | p->k_wrap[15] ? "set" : "-");
    if (n->dhcp) LOG("network dhcp");
    else LOG("network %u.%u.%u.%u/%u.%u.%u.%u gw %u.%u.%u.%u", n->ip[0], n->ip[1], n->ip[2], n->ip[3], n->mask[0],
             n->mask[1], n->mask[2], n->mask[3], n->gw[0], n->gw[1], n->gw[2], n->gw[3]);
    LOG("broker %u.%u.%u.%u:%u  ntp %u.%u.%u.%u  mqtt user %s  maxconns %u", n->broker[0], n->broker[1],
        n->broker[2], n->broker[3], n->port, n->ntp[0], n->ntp[1], n->ntp[2], n->ntp[3],
        p->mqtt_user[0] ? p->mqtt_user : "-", p->max_conns);
    if (p->ble_addr_set)
        LOG("bleaddr %02x%02x%02x%02x%02x%02x", p->ble_addr[5], p->ble_addr[4], p->ble_addr[3], p->ble_addr[2],
            p->ble_addr[1], p->ble_addr[0]);
    else LOG("bleaddr auto (chip address)");
    LOG(prov_complete(p) ? "provisioning complete" : "provisioning incomplete: id, tenant, eui, kwrap, broker");
}

#ifndef GW_FW_VERSION
#define GW_FW_VERSION "1.0.0"
#endif

static void info(const prov_t *p)
{
    char e[17] = "-";
    if (p->eui) snprintf(e, sizeof(e), "%08lx%08lx", (unsigned long)(p->eui >> 32), (unsigned long)p->eui);
    LOG("info role=gateway fw=%s id=%s eui=%s prov=%d", GW_FW_VERSION, p->id[0] ? p->id : "-", e,
        prov_complete(p) ? 1 : 0);
}

/* The chip's factory ID (FICR DEVICEID) is the gateway EUI; the BLE address
 * the locks whitelist goes into their binding, so the platform needs both.
 * Without `bleaddr` the SoftDevice uses its default identity: the random
 * static address from FICR DEVICEADDR (top two bits set), computed here so
 * it is known before the BLE stack runs (unprovisioned board). */
static void devid(const prov_t *p)
{
    uint8_t a[6];
    bool pub = p->ble_addr_set;
    if (pub) {
        memcpy(a, p->ble_addr, 6);
    } else {
        uint32_t lo = NRF_FICR->DEVICEADDR[0], hi = NRF_FICR->DEVICEADDR[1];
        for (int i = 0; i < 4; i++) a[i] = (uint8_t)(lo >> (8 * i));
        a[4] = (uint8_t)hi;
        a[5] = (uint8_t)((hi >> 8) | 0xC0u);
    }
    LOG("devid %08lx%08lx addr %02x%02x%02x%02x%02x%02x type %s", (unsigned long)NRF_FICR->DEVICEID[1],
        (unsigned long)NRF_FICR->DEVICEID[0], a[5], a[4], a[3], a[2], a[1], a[0], pub ? "public" : "random");
}

static void kcv(const prov_t *p)
{
    static const uint8_t zero[16];
    uint8_t out[16];
    if (!memcmp(p->k_wrap, zero, 16)) {
        LOG("kcv kwrap=-");
        return;
    }
    slp_aes128_encrypt(p->k_wrap, zero, out);
    LOG("kcv kwrap=%02x%02x%02x", out[0], out[1], out[2]);
}

static void status(gw_app_t *a)
{
    if (!a) {
        LOG("not running (provision first)");
        return;
    }
    int locks = 0, pending = 0;
    for (unsigned i = 0; i < GW_MAX_LOCKS; i++) {
        locks += a->gw.locks[i].used;
        pending += a->gw.locks[i].inflight >= 0;
    }
    const gw_stats_t *s = &a->gw.stats;
    LOG("locks %d, ready %d, BLE links %u/%u, in flight %d", locks, gw_ready_count(&a->gw),
        (unsigned)ble_central_links(), (unsigned)a->gw.cfg.max_conns, pending);
    LOG("mqtt %s, outbox %lu records (%lu dropped), published %lu, config v%lu", gw_app_online(a) ? "up" : "down",
        (unsigned long)a->ob.count, (unsigned long)a->ob.dropped, (unsigned long)a->published,
        (unsigned long)a->gw.cfg_version);
    LOG("connects %lu, auth ok %lu / fail %lu, delivered %lu, retries %lu, failed %lu, uplinks %lu, "
        "rejected adverts %lu",
        (unsigned long)s->connects, (unsigned long)s->auth_ok, (unsigned long)s->auth_fail,
        (unsigned long)s->delivered, (unsigned long)s->retries, (unsigned long)s->failed, (unsigned long)s->uplinks,
        (unsigned long)s->rejected);
    uint8_t me[6], type;
    ble_central_addr(me, &type);
    if (eth_present()) {
        LOG("BLE address %02x:%02x:%02x:%02x:%02x:%02x, IP %u.%u.%u.%u", me[5], me[4], me[3], me[2], me[1], me[0],
            eth_ip()[0], eth_ip()[1], eth_ip()[2], eth_ip()[3]);
    } else {
        LOG("BLE address %02x:%02x:%02x:%02x:%02x:%02x, Ethernet: no W5500 (probing every 5 s)", me[5], me[4],
            me[3], me[2], me[1], me[0]);
    }
    int64_t t = a->gw.ops.unix_ms(a->gw.ops.ctx);
    LOG("clock %s, up %lu s", t ? "set (SNTP)" : "unknown: no lock is connected until SNTP answers",
        (unsigned long)(gw_millis() / 1000));
}

void cli_exec(const char *line, prov_t *p, gw_app_t *app)
{
    char buf[160], *argv[6] = {0};
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *t = strtok(buf, " \t"); t && argc < 6; t = strtok(NULL, " \t")) argv[argc++] = t;
    if (!argc) return;
    const char *c = argv[0], *a1 = argv[1], *a2 = argv[2];
    bool ok = true;
    if (!strcmp(c, "show")) show(p);
    else if (!strcmp(c, "info")) info(p);
    else if (!strcmp(c, "devid")) devid(p);
    else if (!strcmp(c, "kcv")) kcv(p);
    else if (!strcmp(c, "status")) status(app);
    else if (!strcmp(c, "eth")) eth_diag();
    else if (!strcmp(c, "ethpin") && a1) ok = eth_pin(a1, a2);
    else if (!strcmp(c, "id") && a1) copy(p->id, sizeof(p->id), a1);
    else if (!strcmp(c, "tenant") && a1) copy(p->tenant, sizeof(p->tenant), a1);
    else if (!strcmp(c, "eui") && a1) p->eui = strtoull(a1, NULL, 16);
    else if (!strcmp(c, "kwrap")) ok = hex(a1, p->k_wrap, 16);
    else if (!strcmp(c, "sim") && a1 && a2) {
        int b = atoi(a1), i = atoi(a2);
        snprintf(p->id, sizeof(p->id), "gw-%d-%d", b, i);
        p->eui = 0x6A00000000000000ull | ((uint64_t)b << 8) | (uint64_t)i;
        sim_key('W', p->eui, p->k_wrap);
        for (int k = 0; k < 6; k++) p->ble_addr[k] = (uint8_t)(p->eui >> (8 * k)); /* simnet.BLEAddr */
        p->ble_addr_set = 1;
        if (!p->tenant[0]) copy(p->tenant, sizeof(p->tenant), "school-demo");
        LOG("demo gateway %s (EUI %08lx%08lx), K_wrap from the simulator master key", p->id,
            (unsigned long)(p->eui >> 32), (unsigned long)p->eui);
    } else if (!strcmp(c, "bleaddr") && a1) {
        if (!strcmp(a1, "auto")) p->ble_addr_set = 0;
        else {
            uint8_t msb[6];
            ok = hex(a1, msb, 6);
            for (int k = 0; ok && k < 6; k++) p->ble_addr[k] = msb[5 - k];
            if (ok) p->ble_addr_set = 1;
        }
    } else if (!strcmp(c, "dhcp")) p->net.dhcp = true;
    else if (!strcmp(c, "ip")) {
        ok = ip4(a1, p->net.ip) && ip4(a2, p->net.mask) && ip4(argv[3], p->net.gw);
        if (ok && argv[4]) ok = ip4(argv[4], p->net.dns);
        if (ok) p->net.dhcp = false;
    } else if (!strcmp(c, "broker") && a1) {
        char h[24];
        copy(h, sizeof(h), a1);
        char *colon = strchr(h, ':');
        p->net.port = 1883;
        if (colon) {
            *colon = 0;
            p->net.port = (uint16_t)atoi(colon + 1);
        }
        ok = ip4(h, p->net.broker);
    } else if (!strcmp(c, "ntp")) ok = ip4(a1, p->net.ntp);
    else if (!strcmp(c, "mqtt") && a1) {
        if (!strcmp(a1, "-")) p->mqtt_user[0] = p->mqtt_pass[0] = 0;
        else {
            copy(p->mqtt_user, sizeof(p->mqtt_user), a1);
            copy(p->mqtt_pass, sizeof(p->mqtt_pass), a2 ? a2 : "");
        }
    } else if (!strcmp(c, "maxconns") && a1) {
        int n = atoi(a1);
        ok = n >= 1 && n <= (int)GW_MAX_CONNS;
        if (ok) p->max_conns = (uint8_t)n;
    } else if (!strcmp(c, "save")) {
        LOG("saving...");
        bool saved = storage_prov_save(p);
        if (!prov_complete(p)) {
            /* stay up so the missing settings can be entered */
            LOG(saved ? "saved; still missing: id, tenant, eui, kwrap or broker (see 'show'), then 'save' again"
                      : "save failed");
        } else {
            LOG(saved ? "saved, rebooting" : "save failed, rebooting");
            reboot();
        }
    } else if (!strcmp(c, "erase")) {
        storage_prov_erase();
        storage_config_erase();
        LOG("erased, rebooting");
        reboot();
    } else if (!strcmp(c, "flash")) storage_report();
    else if (!strcmp(c, "reboot")) reboot();
    else ok = false;
    if (!ok) LOG("? %s  (commands: show info devid kcv status id tenant eui kwrap sim bleaddr dhcp ip broker ntp mqtt maxconns save erase flash eth ethpin reboot)", c);
}
