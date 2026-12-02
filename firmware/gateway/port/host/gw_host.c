/*
 * PC port of the C gateway: the same code as the nRF52832 board (core/),
 * with the BLE controller replaced by the blesim UDP link and the W5500 by
 * a BSD TCP socket. Runs against blesim + the platform's MQTT broker, so the
 * firmware's engine, MQTT client and outbox are tested end to end
 * (scripts/blesim.sh with GW_IMPL=c).
 *
 *   gw_host --building 1 --index 3 --mqtt 127.0.0.1:1883 --ble 127.0.0.1:9302 \
 *           --config gw3.json [--tenant school-demo] [--max-conns 15]
 *
 * blesim wire (gateway side): [type][EUI LE 8][body]; see
 * common/slpgo/simnet/blesim.go.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE /* MSG_DONTWAIT on macOS */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* SIGPIPE is ignored in main() */
#endif

#include "gw_app.h"
#include "sim_net.h"
#include "slp/crypto_host.h"

enum {
    BLE_HELLO = 0x11, BLE_CONNECT = 0x12, BLE_DISCONNECT = 0x13, BLE_WRITE = 0x14,
    BLE_ADV = 0x91, BLE_CONNECTED = 0x92, BLE_CONNECT_FAILED = 0x93, BLE_DISCONNECTED = 0x94, BLE_NOTIFY = 0x95
};
#define SIM_TAG_GW_WRAP 'W'

static gw_app_t app;
static int udp = -1, tcp = -1;
static uint64_t gw_eui;
static const char *cfg_path;
static volatile sig_atomic_t stop;

static uint32_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000u + t.tv_nsec / 1000000u);
}

static int64_t wall_ms(void *ctx)
{
    (void)ctx;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void lg(void *ctx, const char *m)
{
    (void)ctx;
    time_t t = time(NULL);
    char ts[16];
    strftime(ts, sizeof(ts), "%H:%M:%S", localtime(&t));
    printf("%s %s: %s\n", ts, app.gw.cfg.id, m);
    fflush(stdout);
}

/* ---------- radio: blesim UDP ---------- */

static int ble_send(uint8_t type, uint64_t eui, const uint8_t *body, size_t n)
{
    uint8_t m[256];
    if (n + 9 > sizeof(m)) return -1;
    m[0] = type;
    for (int i = 0; i < 8; i++) m[1 + i] = (uint8_t)(eui >> (8 * i));
    if (n) memcpy(m + 9, body, n);
    return send(udp, m, n + 9, 0) < 0 ? -1 : 0;
}

static int r_connect(void *c, uint8_t idx, uint64_t eui, const uint8_t addr[7])
{
    (void)c, (void)idx, (void)addr;
    return ble_send(BLE_CONNECT, eui, NULL, 0);
}
static int r_disconnect(void *c, uint8_t idx, uint64_t eui)
{
    (void)c, (void)idx;
    return ble_send(BLE_DISCONNECT, eui, NULL, 0);
}
static int r_write(void *c, uint8_t idx, uint64_t eui, const uint8_t *f, size_t n)
{
    (void)c, (void)idx;
    return ble_send(BLE_WRITE, eui, f, n);
}
static void r_key_set(void *c, slp_key_handle_t h, const uint8_t k[16])
{
    (void)c;
    slp_host_key_set(h, k);
}

static void on_udp(const uint8_t *m, size_t n, uint32_t now)
{
    if (n < 9) return;
    uint64_t eui = 0;
    for (int i = 0; i < 8; i++) eui |= (uint64_t)m[1 + i] << (8 * i);
    if (m[0] == BLE_ADV) {
        if (n < 10) return;
        uint8_t addr[7] = {0};
        for (int i = 0; i < 6; i++) addr[i] = (uint8_t)(eui >> (8 * i));
        gw_on_adv(&app.gw, addr, (int8_t)m[9], m + 10, n - 10, now);
        return;
    }
    int idx = gw_find(&app.gw, eui);
    if (idx < 0) return;
    switch (m[0]) {
    case BLE_CONNECTED: gw_on_connected(&app.gw, (uint8_t)idx, n >= 10 ? (int8_t)m[9] : 0, now); break;
    case BLE_CONNECT_FAILED: gw_on_connect_failed(&app.gw, (uint8_t)idx, now); break;
    case BLE_DISCONNECTED: gw_on_disconnected(&app.gw, (uint8_t)idx, n >= 10 ? m[9] : 0, now); break;
    case BLE_NOTIFY: gw_on_notify(&app.gw, (uint8_t)idx, m + 9, n - 9, now); break;
    default: break;
    }
}

/* ---------- backhaul: TCP to the broker ---------- */

static int t_send(void *c, const uint8_t *d, size_t n)
{
    (void)c;
    while (n) {
        ssize_t w = send(tcp, d, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd p = {tcp, POLLOUT, 0};
                if (poll(&p, 1, 1000) <= 0) return -1;
                continue;
            }
            return -1;
        }
        d += w;
        n -= (size_t)w;
    }
    return 0;
}

static void config_save(void *c, const char *js, size_t n)
{
    (void)c;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", cfg_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    bool ok = fwrite(js, 1, n, f) == n;
    ok = (fclose(f) == 0) && ok;
    if (ok) rename(tmp, cfg_path);
}

static int dial(const char *hostport, int type)
{
    char host[128];
    snprintf(host, sizeof(host), "%s", hostport);
    char *colon = strrchr(host, ':');
    if (!colon) return -1;
    *colon = 0;
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = type;
    if (getaddrinfo(host, colon + 1, &hints, &res)) return -1;
    int s = socket(res->ai_family, res->ai_socktype, 0);
    if (s >= 0 && connect(s, res->ai_addr, res->ai_addrlen) < 0) {
        close(s);
        s = -1;
    }
    freeaddrinfo(res);
    return s;
}

static void on_sig(int s)
{
    (void)s;
    stop = 1;
}

static const char *arg(int argc, char **argv, const char *name, const char *def)
{
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], name)) return argv[i + 1];
    return def;
}

int main(int argc, char **argv)
{
    int building = atoi(arg(argc, argv, "--building", "1"));
    int index = atoi(arg(argc, argv, "--index", "1"));
    const char *broker = arg(argc, argv, "--mqtt", "127.0.0.1:1883");
    const char *ble = arg(argc, argv, "--ble", "127.0.0.1:9300");
    int max_conns = atoi(arg(argc, argv, "--max-conns", "15"));
    char defcfg[64];
    snprintf(defcfg, sizeof(defcfg), "gw-%d-%d.config.json", building, index);
    cfg_path = arg(argc, argv, "--config", defcfg);

    gw_eui = SIM_GW_EUI(building, index);
    uint8_t k[16];
    sim_derive_key(SIM_TAG_GW_WRAP, gw_eui, k); /* board: provisioned, read-protected flash */
    slp_host_key_set(GW_KEY_WRAP, k);

    gw_app_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.tenant, sizeof(cfg.tenant), "%s", arg(argc, argv, "--tenant", "school-demo"));
    snprintf(cfg.id, sizeof(cfg.id), "gw-%d-%d", building, index);
    cfg.eui = gw_eui;
    cfg.max_conns = (uint8_t)max_conns;
    cfg.mqtt_user = arg(argc, argv, "--mqtt-user", NULL);
    cfg.mqtt_pass = arg(argc, argv, "--mqtt-pass", NULL);
    gw_ops_t radio = {r_connect, r_disconnect, r_write, NULL, r_key_set, wall_ms, lg, NULL, NULL};
    gw_app_ops_t aops = {t_send, config_save, NULL};
    uint32_t fc = (uint32_t)((wall_ms(NULL) / 1000 - 1700000000LL) * 64);
    gw_app_init(&app, &cfg, &radio, &aops, fc);

    static char saved[8192];
    FILE *f = fopen(cfg_path, "rb");
    if (f) {
        size_t n = fread(saved, 1, sizeof(saved), f);
        fclose(f);
        gw_app_load_config(&app, saved, n, mono_ms());
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    udp = dial(ble, SOCK_DGRAM);
    if (udp < 0) {
        fprintf(stderr, "cannot open UDP to %s\n", ble);
        return 1;
    }
    char m[160];
    snprintf(m, sizeof(m), "C gateway (EUI %016llx): up to %d connections, controller at %s, broker %s",
             (unsigned long long)gw_eui, max_conns, ble, broker);
    lg(NULL, m);

    uint32_t last_hello = 0, last_tick = 0, retry_at = 0;
    bool hello_sent = false;
    while (!stop) {
        uint32_t now = mono_ms();
        if (!hello_sent || now - last_hello >= 1000) {
            ble_send(BLE_HELLO, gw_eui, NULL, 0);
            last_hello = now;
            hello_sent = true;
        }
        if (tcp < 0 && (int32_t)(now - retry_at) >= 0) {
            tcp = dial(broker, SOCK_STREAM);
            if (tcp >= 0) {
                int one = 1;
                setsockopt(tcp, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                gw_app_tcp_opened(&app, now);
            } else {
                retry_at = now + 1000;
            }
        }
        struct pollfd p[2] = {{udp, POLLIN, 0}, {tcp, POLLIN, 0}};
        int np = tcp >= 0 ? 2 : 1;
        poll(p, (nfds_t)np, 20);
        now = mono_ms();
        if (p[0].revents & POLLIN) {
            uint8_t b[2048];
            for (int i = 0; i < 64; i++) {
                ssize_t n = recv(udp, b, sizeof(b), MSG_DONTWAIT);
                if (n <= 0) break;
                gw_app_set_now(&app, now);
                on_udp(b, (size_t)n, now);
            }
        }
        bool drop = false;
        if (tcp >= 0 && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            uint8_t b[4096];
            ssize_t n = recv(tcp, b, sizeof(b), MSG_DONTWAIT);
            if (n <= 0 && !(n < 0 && (errno == EAGAIN || errno == EINTR))) drop = true;
            else if (n > 0 && !gw_app_tcp_input(&app, b, (size_t)n, now)) drop = true;
        }
        if (now - last_tick >= 100) {
            last_tick = now;
            if (!gw_app_tick(&app, now) && tcp >= 0) drop = true;
        }
        if (drop) {
            lg(NULL, "mqtt: connection lost, retrying");
            close(tcp);
            tcp = -1;
            gw_app_tcp_closed(&app);
            retry_at = now + 1000;
        }
    }
    if (tcp >= 0) {
        gw_publish_status(&app.gw, false);
        close(tcp);
    }
    return 0;
}
