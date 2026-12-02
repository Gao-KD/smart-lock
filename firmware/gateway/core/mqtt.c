#include "mqtt.h"

#include <string.h>

enum { CONNECT = 1, CONNACK = 2, PUBLISH = 3, PUBACK = 4, SUBSCRIBE = 8, SUBACK = 9, PINGREQ = 12, PINGRESP = 13,
       DISCONNECT = 14 };

void mqtt_init(mqtt_t *m, const mqtt_ops_t *ops)
{
    memset(m, 0, sizeof(*m));
    m->ops = *ops;
    m->next_id = 1;
}

void mqtt_closed(mqtt_t *m)
{
    m->state = MQTT_OFF;
    m->rx_n = 0;
    m->ping_out = false;
}

static size_t put_len(uint8_t *p, size_t len)
{
    size_t i = 0;
    do {
        uint8_t b = (uint8_t)(len % 128u);
        len /= 128u;
        if (len) b |= 0x80u;
        p[i++] = b;
    } while (len && i < 4);
    return i;
}

static size_t put_str(uint8_t *p, const char *s, size_t n)
{
    p[0] = (uint8_t)(n >> 8);
    p[1] = (uint8_t)n;
    memcpy(p + 2, s, n);
    return 2 + n;
}

/* fixed header + body assembled in tx, sent in one call */
static int send_pkt(mqtt_t *m, uint8_t hdr, const uint8_t *body, size_t blen, const uint8_t *tail, size_t tlen,
                    uint32_t now)
{
    uint8_t h[5];
    h[0] = hdr;
    size_t hl = 1 + put_len(h + 1, blen + tlen);
    static uint8_t tx[MQTT_TX_MAX]; /* static: keep the MCU stack small (single-threaded) */
    if (hl + blen + tlen <= sizeof(tx)) {
        memcpy(tx, h, hl);
        if (blen) memcpy(tx + hl, body, blen);
        if (tlen) memcpy(tx + hl + blen, tail, tlen);
        if (m->ops.send(m->ops.ctx, tx, hl + blen + tlen) < 0) return -1;
    } else { /* large payload: header+body, then the payload */
        if (hl + blen > sizeof(tx)) return -1;
        memcpy(tx, h, hl);
        if (blen) memcpy(tx + hl, body, blen);
        if (m->ops.send(m->ops.ctx, tx, hl + blen) < 0) return -1;
        if (tlen && m->ops.send(m->ops.ctx, tail, tlen) < 0) return -1;
    }
    m->last_tx_ms = now;
    return 0;
}

int mqtt_start(mqtt_t *m, const mqtt_connect_t *c, uint32_t now)
{
    static uint8_t b[MQTT_TX_MAX];
    size_t n = 0;
    n += put_str(b + n, "MQTT", 4);
    b[n++] = 4; /* 3.1.1 */
    uint8_t flags = c->clean_session ? 0x02 : 0;
    if (c->will_topic) flags |= 0x04 | 0x08 /* will QoS 1 */ | (c->will_retain ? 0x20 : 0);
    if (c->username) flags |= 0x80;
    if (c->password) flags |= 0x40;
    b[n++] = flags;
    b[n++] = 0;
    b[n++] = MQTT_KEEPALIVE_S;
    size_t l = strlen(c->client_id);
    if (n + 2 + l > sizeof(b)) return -1;
    n += put_str(b + n, c->client_id, l);
    if (c->will_topic) {
        size_t tl = strlen(c->will_topic), pl = strlen(c->will_payload);
        if (n + 4 + tl + pl > sizeof(b)) return -1;
        n += put_str(b + n, c->will_topic, tl);
        n += put_str(b + n, c->will_payload, pl);
    }
    if (c->username) {
        l = strlen(c->username);
        if (n + 2 + l > sizeof(b)) return -1;
        n += put_str(b + n, c->username, l);
    }
    if (c->password) {
        l = strlen(c->password);
        if (n + 2 + l > sizeof(b)) return -1;
        n += put_str(b + n, c->password, l);
    }
    m->rx_n = 0;
    m->ping_out = false;
    m->last_rx_ms = now;
    m->state = MQTT_CONNECTING;
    return send_pkt(m, CONNECT << 4, b, n, NULL, 0, now);
}

int mqtt_publish(mqtt_t *m, const char *topic, const uint8_t *p, size_t n, int qos, bool retain, bool dup,
                 uint16_t reuse_id, uint32_t now)
{
    if (m->state != MQTT_UP) return -1;
    uint8_t b[256];
    size_t tl = strlen(topic), o = 0;
    if (tl + 4 > sizeof(b)) return -1;
    o += put_str(b, topic, tl);
    uint16_t id = 0;
    if (qos > 0) {
        id = reuse_id ? reuse_id : m->next_id++;
        if (!m->next_id) m->next_id = 1;
        b[o++] = (uint8_t)(id >> 8);
        b[o++] = (uint8_t)id;
    }
    uint8_t hdr = (uint8_t)(PUBLISH << 4 | (dup ? 0x08 : 0) | (qos > 0 ? 0x02 : 0) | (retain ? 0x01 : 0));
    if (send_pkt(m, hdr, b, o, p, n, now) < 0) return -1;
    return id;
}

int mqtt_subscribe(mqtt_t *m, const char *topic, int qos, uint32_t now)
{
    uint8_t b[256];
    size_t tl = strlen(topic), o = 0;
    if (tl + 5 > sizeof(b)) return -1;
    uint16_t id = m->next_id++;
    b[o++] = (uint8_t)(id >> 8);
    b[o++] = (uint8_t)id;
    o += put_str(b + o, topic, tl);
    b[o++] = (uint8_t)qos;
    return send_pkt(m, SUBSCRIBE << 4 | 0x02, b, o, NULL, 0, now);
}

static void handle(mqtt_t *m, uint8_t hdr, const uint8_t *p, size_t n, uint32_t now)
{
    switch (hdr >> 4) {
    case CONNACK:
        if (n >= 2 && p[1] == 0) {
            m->state = MQTT_UP;
            if (m->ops.connected) m->ops.connected(m->ops.ctx);
        } else {
            m->state = MQTT_CLOSED; /* refused: bad credentials, id ... */
        }
        break;
    case PUBLISH: {
        int qos = (hdr >> 1) & 3;
        if (n < 2) break;
        size_t tl = (size_t)(p[0] << 8 | p[1]), o = 2 + tl;
        if (o > n) break;
        uint16_t id = 0;
        if (qos > 0) {
            if (o + 2 > n) break;
            id = (uint16_t)(p[o] << 8 | p[o + 1]);
            o += 2;
        }
        if (m->ops.message) m->ops.message(m->ops.ctx, (const char *)p + 2, tl, p + o, n - o);
        if (qos == 1) {
            uint8_t a[2] = { (uint8_t)(id >> 8), (uint8_t)id };
            (void)send_pkt(m, PUBACK << 4, a, 2, NULL, 0, now);
        }
        break;
    }
    case PUBACK:
        if (n >= 2 && m->ops.puback) m->ops.puback(m->ops.ctx, (uint16_t)(p[0] << 8 | p[1]));
        break;
    case PINGRESP:
        m->ping_out = false;
        break;
    case SUBACK:
        break;
    default:
        m->protocol_errors++;
        break;
    }
}

mqtt_state_t mqtt_input(mqtt_t *m, const uint8_t *d, size_t n, uint32_t now)
{
    m->last_rx_ms = now;
    for (size_t i = 0; i < n; i++) {
        if (m->rx_n < sizeof(m->rx)) {
            m->rx[m->rx_n++] = d[i];
        } else {
            m->state = MQTT_CLOSED; /* cannot resync inside a stream */
            return m->state;
        }
        /* complete packet? */
        for (;;) {
            if (m->rx_n < 2) break;
            size_t len = 0, mul = 1, k = 1;
            bool more = true;
            while (more && k < m->rx_n && k <= 4) {
                len += (size_t)(m->rx[k] & 0x7F) * mul;
                mul *= 128;
                more = (m->rx[k] & 0x80) != 0;
                k++;
            }
            if (more) {
                if (k > 4) {
                    m->state = MQTT_CLOSED;
                    return m->state;
                }
                break; /* length not complete yet */
            }
            if (len > MQTT_RX_MAX) {
                m->dropped_rx++;
                m->state = MQTT_CLOSED; /* oversize: drop the connection, the broker re-delivers QoS 1 */
                return m->state;
            }
            if (m->rx_n < k + len) break;
            handle(m, m->rx[0], m->rx + k, len, now);
            memmove(m->rx, m->rx + k + len, m->rx_n - k - len);
            m->rx_n -= k + len;
            if (m->state == MQTT_CLOSED) return m->state;
        }
    }
    return m->state;
}

mqtt_state_t mqtt_tick(mqtt_t *m, uint32_t now)
{
    if (m->state == MQTT_CONNECTING && now - m->last_tx_ms > 10000u) {
        m->state = MQTT_CLOSED; /* no CONNACK */
    } else if (m->state == MQTT_UP) {
        if (m->ping_out && now - m->ping_sent_ms > MQTT_KEEPALIVE_S * 1000u) {
            m->state = MQTT_CLOSED;
        } else if (!m->ping_out && now - m->last_tx_ms >= MQTT_KEEPALIVE_S * 1000u / 2u) {
            uint8_t none = 0;
            (void)none;
            if (send_pkt(m, PINGREQ << 4, NULL, 0, NULL, 0, now) < 0) {
                m->state = MQTT_CLOSED;
            } else {
                m->ping_out = true;
                m->ping_sent_ms = now;
            }
        }
    }
    return m->state;
}
