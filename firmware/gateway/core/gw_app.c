#include "gw_app.h"

#include <stdio.h>
#include <string.h>

#define STATUS_EVERY_MS 5000u
#define PUBACK_WAIT_MS  5000u

static void alog(gw_app_t *a, const char *m)
{
    if (a->radio.log) a->radio.log(a->radio.ctx, m);
}

size_t gw_app_topic(const gw_app_t *a, const char *kind, char *out, size_t cap)
{
    int n = snprintf(out, cap, "sl/v1/%s/%s/%s", a->tenant, a->gw.cfg.id, kind);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

static void pump(gw_app_t *a, uint32_t now);

/* Engine uplinks. */
static void on_publish(void *ctx, gw_up_t kind, const char *json, size_t n)
{
    gw_app_t *a = ctx;
    if (kind == GW_UP_STATUS) { /* latest only: straight out, never queued */
        if (a->mqtt.state != MQTT_UP) return;
        char t[GW_TOPIC_MAX];
        if (gw_app_topic(a, gw_up_topic[kind], t, sizeof(t)))
            mqtt_publish(&a->mqtt, t, (const uint8_t *)json, n, 1, true, false, 0, a->mqtt.last_tx_ms);
        a->status_sent++;
        return;
    }
    if (!outbox_push(&a->ob, (uint8_t)kind, json, n)) alog(a, "outbox: uplink too large, dropped");
    pump(a, a->now); /* straight out if nothing is in flight */
}

/* Sends the outbox head if nothing is in flight (or re-sends it). */
static void pump(gw_app_t *a, uint32_t now)
{
    if (a->mqtt.state != MQTT_UP || !a->ob.count) return;
    bool resend = a->inflight >= 0;
    if (resend && (uint32_t)(now - a->sent_at) < PUBACK_WAIT_MS) return;
    static char body[640];
    uint8_t kind;
    int n = outbox_peek(&a->ob, &kind, body, sizeof(body));
    char t[GW_TOPIC_MAX];
    if (n < 0 || kind == GW_UP_STATUS || kind > GW_UP_OTA || !gw_app_topic(a, gw_up_topic[kind], t, sizeof(t))) {
        outbox_pop(&a->ob); /* cannot be sent: never block the queue */
        a->inflight = -1;
        return;
    }
    int id = mqtt_publish(&a->mqtt, t, (const uint8_t *)body, (size_t)n, 1, false, resend,
                          resend ? (uint16_t)a->inflight : 0, now);
    if (id > 0) {
        a->inflight = id;
        a->sent_at = now;
    }
}

static void on_puback(void *ctx, uint16_t id)
{
    gw_app_t *a = ctx;
    if (a->inflight >= 0 && id == (uint16_t)a->inflight) {
        outbox_pop(&a->ob);
        a->inflight = -1;
        a->published++;
        pump(a, a->mqtt.last_rx_ms); /* next one straight away */
    }
}

static void on_connected(void *ctx)
{
    gw_app_t *a = ctx;
    char t[GW_TOPIC_MAX];
    uint32_t now = a->mqtt.last_rx_ms;
    if (gw_app_topic(a, "down/gw", t, sizeof(t))) mqtt_subscribe(&a->mqtt, t, 1, now);
    if (gw_app_topic(a, "down/cmd", t, sizeof(t))) mqtt_subscribe(&a->mqtt, t, 1, now);
    if (gw_app_topic(a, "down/ota", t, sizeof(t))) mqtt_subscribe(&a->mqtt, t, 1, now);
    alog(a, "mqtt: connected");
    gw_publish_status(&a->gw, true);
    a->status_at = now;
    a->inflight = -1; /* new session: send the head again */
    pump(a, now);
}

static bool topic_is(const gw_app_t *a, const char *topic, size_t tl, const char *kind)
{
    char t[GW_TOPIC_MAX];
    size_t n = gw_app_topic(a, kind, t, sizeof(t));
    return n && n == tl && !memcmp(t, topic, tl);
}

static void on_message(void *ctx, const char *topic, size_t tl, const uint8_t *p, size_t n)
{
    gw_app_t *a = ctx;
    uint32_t now = a->mqtt.last_rx_ms;
    if (topic_is(a, topic, tl, "down/cmd")) {
        if (gw_handle_batch(&a->gw, (const char *)p, n, now) < 0) alog(a, "down/cmd: bad batch");
    } else if (topic_is(a, topic, tl, "down/gw")) {
        int r = gw_apply_config(&a->gw, (const char *)p, n, now);
        if (r < 0) alog(a, "down/gw: bad config");
        else if (r > 0 && a->aops.config_save) a->aops.config_save(a->aops.ctx, (const char *)p, n);
    } else if (topic_is(a, topic, tl, "down/ota")) {
        if (gw_handle_ota(&a->gw, (const char *)p, n, now) < 0) alog(a, "down/ota: bad block");
    }
}

static int tcp_send(void *ctx, const uint8_t *d, size_t n)
{
    gw_app_t *a = ctx;
    return a->aops.tcp_send(a->aops.ctx, d, n);
}

void gw_app_init(gw_app_t *a, const gw_app_cfg_t *cfg, const gw_ops_t *radio, const gw_app_ops_t *aops,
                 uint32_t fc_start)
{
    memset(a, 0, sizeof(*a));
    a->aops = *aops;
    a->radio = *radio;
    a->inflight = -1;
    snprintf(a->tenant, sizeof(a->tenant), "%s", cfg->tenant);
    a->user = cfg->mqtt_user;
    a->pass = cfg->mqtt_pass;
    outbox_init(&a->ob);

    gw_ops_t ops = *radio;
    ops.publish = on_publish;
    ops.pub_ctx = a;
    gw_cfg_t gc;
    memset(&gc, 0, sizeof(gc));
    snprintf(gc.id, sizeof(gc.id), "%s", cfg->id);
    gc.eui = cfg->eui;
    gc.max_conns = cfg->max_conns;
    gw_init(&a->gw, &ops, &gc, fc_start);

    mqtt_ops_t mo = {tcp_send, on_message, on_connected, on_puback, a};
    mqtt_init(&a->mqtt, &mo);
}

void gw_app_load_config(gw_app_t *a, const char *json, size_t n, uint32_t now)
{
    if (!json || !n) return;
    if (gw_apply_config(&a->gw, json, n, now) > 0) alog(a, "config: stored lock list applied");
}

void gw_app_tcp_opened(gw_app_t *a, uint32_t now)
{
    char t[GW_TOPIC_MAX];
    gw_app_topic(a, "up/status", t, sizeof(t));
    gw_status_json(&a->gw, false, a->will, sizeof(a->will));
    mqtt_connect_t c = {a->gw.cfg.id, a->user, a->pass, t, a->will, true, false}; /* persistent session, like the Go gateway */
    mqtt_start(&a->mqtt, &c, now);
}

bool gw_app_tcp_input(gw_app_t *a, const uint8_t *d, size_t n, uint32_t now)
{
    a->now = now;
    return mqtt_input(&a->mqtt, d, n, now) != MQTT_CLOSED;
}

void gw_app_tcp_closed(gw_app_t *a)
{
    mqtt_closed(&a->mqtt);
    a->inflight = -1;
}

bool gw_app_online(const gw_app_t *a) { return a->mqtt.state == MQTT_UP; }

bool gw_app_tick(gw_app_t *a, uint32_t now)
{
    a->now = now;
    gw_tick(&a->gw, now);
    if (a->mqtt.state == MQTT_OFF) return true;
    if (mqtt_tick(&a->mqtt, now) == MQTT_CLOSED) return false;
    if (a->mqtt.state == MQTT_UP && (uint32_t)(now - a->status_at) >= STATUS_EVERY_MS) {
        a->status_at = now;
        gw_publish_status(&a->gw, true);
    }
    pump(a, now);
    return a->mqtt.state != MQTT_CLOSED;
}
