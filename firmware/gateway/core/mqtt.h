/*
 * Minimal MQTT 3.1.1 client for the gateway: CONNECT (with will), SUBSCRIBE,
 * PUBLISH QoS 0/1 both ways, PUBACK, PINGREQ. No allocation; one TCP
 * stream given by the port (W5500 socket on nRF52832, BSD socket on a PC).
 *
 * The caller feeds received bytes to mqtt_input() and calls mqtt_tick()
 * periodically; outgoing bytes go through ops.send. When mqtt_input/tick
 * report MQTT_CLOSED the port closes the socket and later reconnects
 * (mqtt_start again).
 */
#ifndef GW_MQTT_H
#define GW_MQTT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MQTT_RX_MAX
#define MQTT_RX_MAX 4096u /* largest packet accepted (down/cmd, down/gw) */
#endif
#ifndef MQTT_TX_MAX
#define MQTT_TX_MAX 1024u
#endif
#define MQTT_KEEPALIVE_S 30u

typedef struct {
    /* Writes all n bytes or fails (<0). */
    int (*send)(void *ctx, const uint8_t *d, size_t n);
    /* An application message arrived (topic not NUL-terminated). */
    void (*message)(void *ctx, const char *topic, size_t tlen, const uint8_t *payload, size_t plen);
    /* CONNACK accepted: subscribe and publish what is waiting. */
    void (*connected)(void *ctx);
    /* PUBACK for one of our QoS 1 publishes. */
    void (*puback)(void *ctx, uint16_t packet_id);
    void *ctx;
} mqtt_ops_t;

typedef enum { MQTT_OFF = 0, MQTT_CONNECTING, MQTT_UP, MQTT_CLOSED } mqtt_state_t;

typedef struct {
    mqtt_ops_t   ops;
    mqtt_state_t state;
    uint8_t      rx[MQTT_RX_MAX + 8];
    size_t       rx_n;
    uint16_t     next_id;
    uint32_t     last_tx_ms, last_rx_ms, ping_sent_ms;
    bool         ping_out;
    uint32_t     dropped_rx, protocol_errors;
} mqtt_t;

typedef struct {
    const char *client_id;
    const char *username, *password; /* NULL = none */
    const char *will_topic;          /* NULL = no will */
    const char *will_payload;
    bool        will_retain;
    bool        clean_session;
} mqtt_connect_t;

void mqtt_init(mqtt_t *m, const mqtt_ops_t *ops);
/* Sends CONNECT on a freshly opened TCP connection. */
int mqtt_start(mqtt_t *m, const mqtt_connect_t *c, uint32_t now_ms);
/* Returns the state after consuming the bytes. */
mqtt_state_t mqtt_input(mqtt_t *m, const uint8_t *d, size_t n, uint32_t now_ms);
/* Keep-alive; returns MQTT_CLOSED when the broker went silent. */
mqtt_state_t mqtt_tick(mqtt_t *m, uint32_t now_ms);
/* qos 0 or 1. Returns the packet id (QoS 1), 0 (QoS 0), or -1. */
int mqtt_publish(mqtt_t *m, const char *topic, const uint8_t *p, size_t n, int qos, bool retain, bool dup,
                 uint16_t reuse_id, uint32_t now_ms);
int mqtt_subscribe(mqtt_t *m, const char *topic, int qos, uint32_t now_ms);
void mqtt_closed(mqtt_t *m);

#ifdef __cplusplus
}
#endif

#endif
