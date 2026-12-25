/*
 * BLE edition lock firmware on a Nordic DK (lock prototype for the bench):
 * the portable lock (app/lock_main_ble.c: lock_app + ble_node + keypad) on
 * the SoftDevice (ble_periph.c), the DK's buttons and LEDs (board_dk.h) and
 * a serial console that stands in for the card reader and the keypad.
 * It talks to the BLE gateway (the C gateway on a second DK, or any gateway
 * of the project) exactly like the production lock.
 *
 * Not the production lock: no motor, no reader, no low-power sleep (the
 * DK runs from USB), credentials kept in RAM only (as on the reference
 * port), keys typed in or derived from the demo master key.
 *
 * Steps: docs/ble/dk-lock-prototype.md.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_error.h"
#include "ble_periph.h"
#include "board_dk.h"
#include "console.h"
#include "hal.h"
#include "hal_nrf52.h"
#include "lock_main_ble.h"
#include "nrf.h"
#include "nrf_gpio.h"
#include "nrf_sdh.h"
#include "slp/ble.h"
#include "slp/crypto_host.h"

#define IDENT_MAGIC 0x4C4B4931u /* "LKI1" */
#define DEBOUNCE_MS 30u

/* Demo platform conventions (firmware/lock/port/sim/sim_net.h, simnet.go). */
#define DEMO_LOCK_EUI(b, f, r) (0x5A00000000000000ull | ((uint64_t)(b) << 16) | ((uint64_t)(f) << 8) | (uint64_t)(r))
#define DEMO_GW_EUI(b, g)      (0x6A00000000000000ull | ((uint64_t)(b) << 8) | (uint64_t)(g))

typedef struct {
    uint32_t magic;
    uint8_t  ngw;
    uint8_t  pad[3];
    uint64_t eui;
    uint8_t  k_link[16];
    uint8_t  k_app[16];
    ble_gw_t gw[SLB_MAX_GW];
    uint8_t  k_grp_link[SLB_MAX_GW][16];
    uint8_t  k_grp_app[SLB_MAX_GW][16];
} lock_ident_t;

typedef struct {
    ble_gw_t gw[SLB_MAX_GW];
    uint8_t  n;
} binding_nvm_t;

static lock_main_t lm;
static lock_ident_t id;
static bool started;
static uint8_t card_btn[10] = {0x01, 0x02, 0x03, 0x04};
static uint8_t card_btn_len = 4;
static bool door_open, knob_on;
static uint32_t next_wake;

/* Protocol v1.1 device info (DEV_INFO, BOOT heartbeat). No update slot on
 * this prototype: OTA_BEGIN answers UNKNOWN; OTA runs on the nRF54L15 DK. */
#ifndef LOCK_FW_VER
#define LOCK_FW_VER {1, 1, 0, 0}
#endif
static uint8_t reset_cause;
static ble_node_sys_t sys = {.fw_ver = LOCK_FW_VER, .hw_ver = 1, .model = "SL-DK52"};

static bool key_set(const uint8_t k[16])
{
    uint8_t o = 0;
    for (int i = 0; i < 16; i++) o |= k[i];
    return o != 0;
}

/* docs/ble/lock-protocol.md 19.3 */
static void kcv_str(const uint8_t k[16], char out[7])
{
    static const uint8_t zero[16];
    uint8_t c[16];
    if (!key_set(k)) {
        strcpy(out, "-");
        return;
    }
    slp_aes128_encrypt(k, zero, c);
    snprintf(out, 7, "%02x%02x%02x", c[0], c[1], c[2]);
}

/* RESET_CAUSE (20.2) from POWER.RESETREAS (then cleared) */
static uint8_t read_reset_cause(void)
{
    uint32_t r = NRF_POWER->RESETREAS;
    NRF_POWER->RESETREAS = r;
    if (r & (1u << 1)) return 1;  /* DOG */
    if (r & (1u << 3)) return 4;  /* LOCKUP */
    if (r & (1u << 2)) return 2;  /* SREQ */
    if (r & (1u << 0)) return 5;  /* RESETPIN */
    return 0;
}

static void sys_restart(void *ctx)
{
    (void)ctx;
    LOG("factory reset done, restarting");
    for (volatile uint32_t i = 0; i < 2000000u; i++) {
    }
    NVIC_SystemReset();
}

/* ---------------- helpers ---------------- */

static void derive(uint8_t tag, uint64_t eui, uint8_t out[16])
{
    static const uint8_t master[16] = {'s', 'm', 'a', 'r', 't', 'l', 'o', 'c',
                                       'k', '-', 's', 'i', 'm', '-', '0', '1'};
    uint8_t in[16] = {0};
    in[0] = tag;
    for (int i = 0; i < 8; i++) in[8 + i] = (uint8_t)(eui >> (8 * (7 - i)));
    slp_aes128_encrypt(master, in, out);
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Hex string (MSB first) to bytes; returns the byte count or -1. */
static int parse_hex(const char *s, uint8_t *out, int max)
{
    int n = (int)strlen(s);
    if (n == 0 || n % 2 || n / 2 > max) return -1;
    for (int i = 0; i < n / 2; i++) {
        int h = hexval(s[2 * i]), l = hexval(s[2 * i + 1]);
        if (h < 0 || l < 0) return -1;
        out[i] = (uint8_t)(h << 4 | l);
    }
    return n / 2;
}

static bool parse_u64(const char *s, uint64_t *v)
{
    uint8_t b[8];
    if (!s || strlen(s) != 16 || parse_hex(s, b, 8) != 8) return false;
    *v = 0;
    for (int i = 0; i < 8; i++) *v = *v << 8 | b[i];
    return true;
}

static void eui_str(uint64_t e, char out[17])
{
    snprintf(out, 17, "%08lx%08lx", (unsigned long)(e >> 32), (unsigned long)e);
}

/* Demo gateways take the low 6 bytes of their EUI as public address (the
 * gateway console's `sim` command, simnet.BLEAddr). */
static void demo_gw(ble_gw_t *g, uint64_t eui, uint8_t role)
{
    g->eui = eui;
    for (int k = 0; k < 6; k++) g->addr[k] = (uint8_t)(eui >> (8 * k));
    g->role = role;
}

/* simnet.Layout BLEPrimary / BLEBackup, 1-based gateway number in the building */
static int demo_primary(int f, int r, int rooms, int per_gw)
{
    int gpf = (rooms + per_gw - 1) / per_gw;
    return (f - 1) * gpf + (r - 1) / per_gw + 1;
}

static int demo_backup(int f, int r, int floors, int rooms, int per_gw)
{
    int gpf = (rooms + per_gw - 1) / per_gw;
    int seg = (r - 1) / per_gw;
    int c[2], n = 0;
    if (seg + 1 < gpf) c[n++] = (f - 1) * gpf + seg + 1;
    if (seg > 0) c[n++] = (f - 1) * gpf + seg - 1;
    if (n < 2 && f < floors) c[n++] = f * gpf + seg;
    if (n < 2 && f > 1) c[n++] = (f - 2) * gpf + seg;
    if (n < 2 && f + 2 <= floors) c[n++] = (f + 1) * gpf + seg;
    if (n < 2 && f > 2) c[n++] = (f - 3) * gpf + seg;
    return n ? c[((r - 1) % per_gw) % n] + 1 : 0;
}

/* ---------------- start ---------------- */

static void show(void)
{
    char e[17];
    eui_str(id.eui, e);
    LOG("eui %s", e);
    LOG("klink %s, kapp %s", id.k_link[0] | id.k_link[1] ? "set" : "-", id.k_app[0] | id.k_app[1] ? "set" : "-");
    for (uint8_t i = 0; i < id.ngw; i++) {
        eui_str(id.gw[i].eui, e);
        const uint8_t *a = id.gw[i].addr;
        LOG("gateway %u: %s EUI %s, address %02x%02x%02x%02x%02x%02x", (unsigned)i,
            id.gw[i].role == SLB_ROLE_PRIMARY ? "primary" : "backup", e, a[5], a[4], a[3], a[2], a[1], a[0]);
    }
    if (!id.ngw) LOG("no gateway bound");
}

static void hook_log(void *ctx, const char *msg)
{
    (void)ctx;
    LOG("[%lu] %s", (unsigned long)hal_millis(), msg);
}

static void start(void)
{
    slp_host_key_set(KEY_LINK, id.k_link);
    slp_host_key_set(KEY_APP, id.k_app);
    for (uint8_t i = 0; i < SLB_MAX_GW; i++) {
        slp_host_key_set(KEY_GRP_LINK(i), id.k_grp_link[i]);
        slp_host_key_set(KEY_GRP_APP(i), id.k_grp_app[i]);
    }
    hal_nrf52_set_eui(id.eui);

    uint32_t txctr = 0;
    (void)hal_nvm_read(NVM_TXCTR, &txctr, sizeof(txctr));
    static const char keymap[KP_CHANNELS] = BOARD_KEYMAP;
    static const lock_main_hooks_t hooks = {.keypad_feedback = NULL, .log = hook_log};
    uint32_t now = hal_millis();
    lock_main_init(&lm, &ble_periph_ops, NULL, &hooks, NULL, id.eui, KEY_LINK, KEY_APP, ble_periph_random() | 1u,
                   txctr, keymap, now);
    sys.reset_cause = reset_cause;
    sys.reboot = sys_restart;
    ble_node_set_sys(&lm.node, &sys, NULL, now);

    /* binding: changed over the air (CFG_BLE_GW) wins over the console one */
    binding_nvm_t b;
    memset(&b, 0, sizeof(b));
    const ble_gw_t *gws = id.gw;
    uint8_t n = id.ngw;
    /* a record with n = 0 is a factory reset: install mode */
    if (hal_nvm_read(NVM_BINDING, &b, sizeof(b)) > 0 && b.n <= SLB_MAX_GW) {
        gws = b.gw;
        n = b.n;
    }
    for (uint8_t i = 0; i < n; i++) ble_node_set_group_keys(&lm.node, i, KEY_GRP_LINK(i), KEY_GRP_APP(i));
    ble_node_bind(&lm.node, gws, n, now); /* n = 0: install mode */
    started = true;
    next_wake = now;
    show();
    LOG("lock running%s", n ? "" : " (install mode: any card / 123456# opens until bound)");
}

static void save_and_restart(void)
{
    if (!id.eui || !key_set(id.k_link) || !key_set(id.k_app)) {
        LOG("err missing eui/klink/kapp");
        return;
    }
    id.magic = IDENT_MAGIC;
    if (hal_nvm_write(NVM_IDENTITY, &id, sizeof(id)) != 0) {
        LOG("err save failed");
        return;
    }
    LOG("save ok");
    for (volatile uint32_t i = 0; i < 2000000u; i++) {
    }
    NVIC_SystemReset();
}

/* ---------------- console ---------------- */

static void type_keys(const char *s, uint32_t now)
{
    static const char map[KP_CHANNELS] = BOARD_KEYMAP;
    for (; *s; s++) {
        for (unsigned ch = 0; ch < KP_CHANNELS; ch++) {
            if (map[ch] && map[ch] == *s) {
                lock_main_keys(&lm, (uint16_t)(1u << ch), now); /* press */
                lock_main_keys(&lm, 0, now);                     /* release */
                break;
            }
        }
    }
}

static void status(void)
{
    static const char *const ls[] = {"unbound", "advertising", "connected (auth)", "READY"};
    const ble_node_t *n = &lm.node;
    char e[17];
    eui_str(id.eui, e);
    LOG("lock %s, link %s%s, phone %s, unix %lu", e, (unsigned)n->link.state < 4 ? ls[n->link.state] : "?",
        n->link.cur >= 0 && n->link.gw[n->link.cur].role == SLB_ROLE_BACKUP ? " (backup gateway)" : "",
        ble_periph_phone_connected() ? "connected" : "-", (unsigned long)hal_unix_time());
    LOG("door %s, knob %s, battery %u mV, queued records %u", door_open ? "open" : "closed", knob_on ? "on" : "off",
        (unsigned)hal_battery_mv(), (unsigned)(lm.app.evq_count + n->upq.count));
    LOG("frames rx %lu, commands %lu, uplinks %lu, MIC failures %lu, replays %lu, disconnects %lu",
        (unsigned long)n->rx_frames, (unsigned long)n->cmds, (unsigned long)n->uplinks, (unsigned long)n->mic_fail,
        (unsigned long)n->replays, (unsigned long)n->link.disconnects);
}

static void help(void)
{
    LOG("identity (then 'save'):");
    LOG("  sim <building> <floor> <room> [rooms/floor=10] [floors=1] [locks/gw=10]   demo platform lock");
    LOG("  eui <16 hex> | klink <32 hex> | kapp <32 hex>");
    LOG("  bind <primary gw EUI> <addr 12 hex|demo> [<backup gw EUI> <addr|demo>]");
    LOG("  grp <0|1> <K_grp_link 32 hex> <K_grp_app 32 hex>     group keys per bound gateway");
    LOG("  show | save | erase | reboot");
    LOG("at the door: setup = short indoor service-key press (bench only)");
    LOG("  card <uid hex> | cardbtn <uid hex> | pin <digits>  (e.g. pin 123456#) | bell");
    LOG("  door open|closed | knob on|off | tamper | mechkey | batt <mV> | status");
    LOG("modules:");
    LOG("  motor engage|release      drive the clutch motor once (DRV8833)");
    LOG("  voice <track> | vol <0-30>  play /MP3/<track>.mp3 on the DFPlayer, set its volume");
}

static void cli(char *line, uint32_t now)
{
    char *argv[8];
    int argc = 0;
    for (char *t = strtok(line, " \t"); t && argc < 8; t = strtok(NULL, " \t")) argv[argc++] = t;
    if (!argc) return;
    const char *c = argv[0];
    bool ok = true;

    if (!strcmp(c, "help") || !strcmp(c, "?")) {
        help();
    } else if (!strcmp(c, "sim") && argc >= 4) {
        int b = atoi(argv[1]), f = atoi(argv[2]), r = atoi(argv[3]);
        int rooms = argc > 4 ? atoi(argv[4]) : 10, floors = argc > 5 ? atoi(argv[5]) : 1;
        int per = argc > 6 ? atoi(argv[6]) : 10;
        ok = b >= 1 && b <= 255 && f >= 1 && f <= floors && r >= 1 && r <= rooms && rooms <= 99 && per >= 1;
        if (ok) {
            memset(&id, 0, sizeof(id));
            id.eui = DEMO_LOCK_EUI(b, f, r);
            derive('L', id.eui, id.k_link);
            derive('A', id.eui, id.k_app);
            int gp = demo_primary(f, r, rooms, per), gb = demo_backup(f, r, floors, rooms, per);
            int gl[2] = {gp, gb};
            for (int s = 0; s < 2; s++) {
                if (gl[s] <= 0) continue;
                uint64_t ge = DEMO_GW_EUI(b, gl[s]);
                demo_gw(&id.gw[id.ngw], ge, s == 0 ? SLB_ROLE_PRIMARY : SLB_ROLE_BACKUP);
                derive('G', ge, id.k_grp_link[id.ngw]);
                derive('g', ge, id.k_grp_app[id.ngw]);
                LOG("%s gateway gw-%d-%d", s == 0 ? "primary" : "backup", b, gl[s]);
                id.ngw++;
            }
            show();
            LOG("type 'save' to store and restart");
        }
    } else if (!strcmp(c, "info")) {
        char e[17];
        eui_str(id.eui, e);
        LOG("info role=lock fw=%u.%u.%u+%u eui=%s prov=%d", sys.fw_ver[0], sys.fw_ver[1], sys.fw_ver[2],
            sys.fw_ver[3], id.eui ? e : "-", started ? 1 : 0);
        return;
    } else if (!strcmp(c, "devid")) {
        LOG("devid %08lx%08lx", (unsigned long)NRF_FICR->DEVICEID[1], (unsigned long)NRF_FICR->DEVICEID[0]);
        return;
    } else if (!strcmp(c, "kcv")) {
        char a[7], b[7];
        kcv_str(id.k_link, a);
        kcv_str(id.k_app, b);
        LOG("kcv klink=%s kapp=%s", a, b);
        return;
    } else if ((!strcmp(c, "eui") || !strcmp(c, "klink") || !strcmp(c, "kapp")) && argc == 2) {
        if (started) {
            LOG("err provisioned (type 'erase' first)");
            return;
        }
        if (!strcmp(c, "eui")) {
            ok = parse_u64(argv[1], &id.eui);
        } else {
            ok = parse_hex(argv[1], !strcmp(c, "klink") ? id.k_link : id.k_app, 16) == 16;
        }
        if (ok) {
            LOG("%s ok", c);
        } else {
            LOG("err bad hex");
        }
        return;
    } else if (!strcmp(c, "bind") && (argc == 3 || argc == 5)) {
        ble_gw_t g[SLB_MAX_GW];
        memset(g, 0, sizeof(g));
        uint8_t n = (uint8_t)((argc - 1) / 2);
        for (uint8_t i = 0; ok && i < n; i++) {
            uint64_t ge;
            ok = parse_u64(argv[1 + 2 * i], &ge);
            if (!ok) break;
            demo_gw(&g[i], ge, i == 0 ? SLB_ROLE_PRIMARY : SLB_ROLE_BACKUP);
            if (strcmp(argv[2 + 2 * i], "demo") != 0) {
                uint8_t msb[6];
                ok = parse_hex(argv[2 + 2 * i], msb, 6) == 6;
                for (int k = 0; ok && k < 6; k++) g[i].addr[k] = msb[5 - k];
            }
        }
        if (ok) {
            memcpy(id.gw, g, sizeof(g));
            id.ngw = n;
        }
    } else if (!strcmp(c, "grp") && argc == 4) {
        int i = atoi(argv[1]);
        ok = (i == 0 || i == 1) && parse_hex(argv[2], id.k_grp_link[i], 16) == 16 &&
             parse_hex(argv[3], id.k_grp_app[i], 16) == 16;
    } else if (!strcmp(c, "show")) {
        show();
    } else if (!strcmp(c, "save")) {
        save_and_restart();
    } else if (!strcmp(c, "erase")) {
        hal_nvm_erase_all();
        LOG("erased (identity, frame counter, binding), restarting");
        for (volatile uint32_t i = 0; i < 2000000u; i++) {
        }
        NVIC_SystemReset();
    } else if (!strcmp(c, "reboot")) {
        NVIC_SystemReset();
    } else if (!started) {
        LOG("not provisioned yet: 'sim ...' or eui/klink/kapp/bind, then 'save' ('help')");
    } else if (!strcmp(c, "setup")) {
        lock_main_input(&lm, LOCK_IN_SETUP_KEY, true, now);
        lock_main_input(&lm, LOCK_IN_SETUP_KEY, false, now);
    } else if (!strcmp(c, "card") && argc == 2) {
        uint8_t uid[10];
        int n = parse_hex(argv[1], uid, sizeof(uid));
        ok = n >= 4;
        if (ok) lock_main_card(&lm, uid, (uint8_t)n, now);
    } else if (!strcmp(c, "cardbtn") && argc == 2) {
        int n = parse_hex(argv[1], card_btn, sizeof(card_btn));
        ok = n >= 4;
        if (ok) card_btn_len = (uint8_t)n;
    } else if (!strcmp(c, "pin") && argc == 2) {
        type_keys(argv[1], now);
    } else if (!strcmp(c, "bell")) {
        type_keys("B", now);
    } else if (!strcmp(c, "door") && argc == 2) {
        door_open = !strcmp(argv[1], "open");
        lock_main_input(&lm, LOCK_IN_DOOR, door_open, now);
    } else if (!strcmp(c, "knob") && argc == 2) {
        knob_on = !strcmp(argv[1], "on");
        lock_main_input(&lm, LOCK_IN_DOUBLE_LOCK, knob_on, now);
    } else if (!strcmp(c, "tamper")) {
        lock_main_input(&lm, LOCK_IN_TAMPER, true, now);
        lock_main_input(&lm, LOCK_IN_TAMPER, false, now);
    } else if (!strcmp(c, "mechkey")) {
        lock_main_input(&lm, LOCK_IN_MECH_KEY, true, now);
        lock_main_input(&lm, LOCK_IN_MECH_KEY, false, now);
    } else if (!strcmp(c, "batt") && argc == 2) {
        int mv = atoi(argv[1]);
        ok = mv >= 3000 && mv <= 7000;
        if (ok) {
            hal_nrf52_set_battery((uint16_t)mv);
            lm.batt_due_ms = now; /* check at the next tick */
        }
    } else if (!strcmp(c, "motor") && argc == 2 && (!strcmp(argv[1], "engage") || !strcmp(argv[1], "release"))) {
        (void)hal_clutch_drive(!strcmp(argv[1], "engage"));
    } else if (!strcmp(c, "voice") && argc == 2) {
        hal_nrf52_voice((uint8_t)strtoul(argv[1], NULL, 10));
    } else if (!strcmp(c, "vol") && argc == 2) {
        hal_nrf52_voice_volume((uint8_t)strtoul(argv[1], NULL, 10));
    } else if (!strcmp(c, "status")) {
        status();
    } else {
        ok = false;
    }
    if (!ok) LOG("err %s (type 'help')", c);
    next_wake = now; /* run the lock logic right after any command */
}

/* ---------------- buttons ---------------- */

static const uint32_t btn_pin[4] = {PIN_BTN1, PIN_BTN2, PIN_BTN3, PIN_BTN4};

static void buttons(uint32_t now)
{
    static bool down[4];
    static uint32_t since[4];
    for (int i = 0; i < 4; i++) {
        bool d = nrf_gpio_pin_read(btn_pin[i]) == 0;
        if (d == down[i] || now - since[i] < DEBOUNCE_MS) continue;
        down[i] = d;
        since[i] = now;
        if (!d || !started) continue;
        switch (i) {
        case 0:
            LOG("button 1: card");
            lock_main_card(&lm, card_btn, card_btn_len, now);
            break;
        case 1:
            door_open = !door_open;
            LOG("button 2: door %s", door_open ? "open" : "closed");
            lock_main_input(&lm, LOCK_IN_DOOR, door_open, now);
            break;
        case 2:
            LOG("button 3: keypad touch (phone-key window open for 30 s)");
            type_keys("*", now);
            break;
        default:
            knob_on = !knob_on;
            LOG("button 4: double-lock knob %s", knob_on ? "on" : "off");
            lock_main_input(&lm, LOCK_IN_DOUBLE_LOCK, knob_on, now);
            break;
        }
        next_wake = now;
    }
}

/* Real door sensor (MC-38 reed to GND, pull-up: low = closed). It takes
 * over from Button 2 once it has read "closed", so an unwired pin (reads
 * high = open) changes nothing. */
static void door_sensor(uint32_t now)
{
    static bool seen_closed, last_open;
    static uint32_t since;
    bool open = nrf_gpio_pin_read(PIN_DOOR) != 0;
    if (!seen_closed) {
        if (open) return;
        seen_closed = true;
        last_open = false;
        LOG("door sensor connected (closed)");
        if (door_open && started) {
            door_open = false;
            lock_main_input(&lm, LOCK_IN_DOOR, false, now);
        }
        return;
    }
    if (open == last_open || now - since < DEBOUNCE_MS) return;
    last_open = open;
    since = now;
    if (open == door_open) return;
    door_open = open;
    LOG("door sensor: %s", open ? "OPEN" : "closed");
    if (!open) hal_nrf52_voice(VOICE_CLOSED);
    if (started) {
        lock_main_input(&lm, LOCK_IN_DOOR, open, now);
        next_wake = now;
    }
}

/* ---------------- main ---------------- */

int main(void)
{
    reset_cause = read_reset_cause();
    console_init();
    LOG("smart-lock BLE lock prototype, " BOARD_NAME);
    for (int i = 0; i < 4; i++) nrf_gpio_cfg_input(btn_pin[i], NRF_GPIO_PIN_PULLUP);
    nrf_gpio_cfg_input(PIN_DOOR, NRF_GPIO_PIN_PULLUP);

    APP_ERROR_CHECK(nrf_sdh_enable_request()); /* LF clock for RTC2; FDS goes through the SoftDevice */
    hal_nrf52_init();
    ble_periph_init(&lm);

    memset(&id, 0, sizeof(id));
    if (hal_nvm_read(NVM_IDENTITY, &id, sizeof(id)) == (int)sizeof(id) && id.magic == IDENT_MAGIC && id.eui) {
        start();
    } else {
        memset(&id, 0, sizeof(id));
        LOG("not provisioned: 'sim 1 1 1' for room 101 of the demo platform, then 'save' ('help')");
    }

    for (;;) {
        nrf_sdh_evts_poll();
        uint32_t now = hal_millis();
        const char *line = console_line();
        if (line) {
            static char buf[160];
            strncpy(buf, line, sizeof(buf) - 1);
            buf[sizeof(buf) - 1] = 0;
            cli(buf, now);
        }
        buttons(now);
        door_sensor(now);
        if (!started) {
            hal_nrf52_poll(true);
            continue;
        }
        if (ble_periph_process(now)) next_wake = now;
        if ((int32_t)(now - next_wake) >= 0) next_wake = lock_main_tick(&lm, now);
        nrf_gpio_pin_write(PIN_LED2, !ble_node_ready(&lm.node));
        hal_nrf52_poll(lm.app.install_mode);
    }
}

/* Errors: print and restart. */
void app_error_fault_handler(uint32_t id_, uint32_t pc, uint32_t info)
{
    LOG("fatal error id 0x%08lx pc 0x%08lx info 0x%08lx: restarting", (unsigned long)id_, (unsigned long)pc,
        (unsigned long)info);
    for (volatile uint32_t i = 0; i < 2000000u; i++) {
    }
    NVIC_SystemReset();
}
