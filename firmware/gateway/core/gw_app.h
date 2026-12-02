/*
 * Gateway application: the engine (gw.c) + MQTT (mqtt.c) + the outbox, wired
 * to the platform topics sl/v1/{tenant}/{gateway}/... exactly like the Go
 * gateway (gateway/cmd/blegw). Shared by every port; a port supplies only a
 * TCP stream to the broker, the BLE radio, the clock and config storage.
 *
 *   subscribe  down/gw  (QoS 1, retained lock list + wrapped keys)
 *              down/cmd (QoS 1, command batches)
 *   publish    up/status retained QoS 1, every 5 s; will = online:false
 *              up/ack, up/result, up/event, up/link: QoS 1 via the outbox,
 *              one in flight, in order, re-sent until PUBACK
 */
#ifndef GW_APP_H
#define GW_APP_H

#include "gw.h"
#include "mqtt.h"
#include "outbox.h"

#define GW_TENANT_MAX 32u
#define GW_TOPIC_MAX  96u

typedef struct {
    /* TCP stream to the broker: write all n bytes or fail (<0). */
    int (*tcp_send)(void *ctx, const uint8_t *d, size_t n);
    /* A new down/gw config was applied: store it (flash / file) for boot. */
    void (*config_save)(void *ctx, const char *json, size_t n);
    void *ctx;
} gw_app_ops_t;

typedef struct {
    char     tenant[GW_TENANT_MAX];
    char     id[GW_ID_MAX];
    uint64_t eui;
    uint8_t  max_conns;
    const char *mqtt_user, *mqtt_pass; /* NULL = anonymous */
} gw_app_cfg_t;

typedef struct {
    gw_t         gw;
    mqtt_t       mqtt;
    outbox_t     ob;
    gw_app_ops_t aops;
    gw_ops_t     radio; /* the port's ops; publish is replaced */
    char         tenant[GW_TENANT_MAX];
    char         will[320];
    const char  *user, *pass;
    int32_t      inflight;  /* QoS 1 packet id of the outbox head, -1 = none */
    uint32_t     sent_at, status_at;
    uint32_t     now; /* latest time given by the port */
    uint32_t     published, status_sent;
} gw_app_t;

void gw_app_init(gw_app_t *a, const gw_app_cfg_t *cfg, const gw_ops_t *radio, const gw_app_ops_t *aops,
                 uint32_t fc_start);
/* Boot: the config saved by config_save (no-op if NULL/empty). */
void gw_app_load_config(gw_app_t *a, const char *json, size_t n, uint32_t now);

/* Backhaul. tcp_input/tick return false when the port must close the socket
 * (then call tcp_closed, wait, reconnect, tcp_opened). */
void gw_app_tcp_opened(gw_app_t *a, uint32_t now);
bool gw_app_tcp_input(gw_app_t *a, const uint8_t *d, size_t n, uint32_t now);
void gw_app_tcp_closed(gw_app_t *a);
bool gw_app_online(const gw_app_t *a);

/* Every ~100 ms: engine timers, keep-alive, outbox, status. Ports also
 * call gw_app_set_now before feeding radio events, so uplinks leave at once. */
bool gw_app_tick(gw_app_t *a, uint32_t now);
static inline void gw_app_set_now(gw_app_t *a, uint32_t now) { a->now = now; }

/* Topic for kind ("up/ack", "down/cmd", ...). */
size_t gw_app_topic(const gw_app_t *a, const char *kind, char *out, size_t cap);

#endif
