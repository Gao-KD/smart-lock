/*
 * Uplink outbox in RAM: a byte ring of {kind, length, JSON} records, oldest
 * first. Every uplink except up/status goes through it and leaves only once
 * the broker has acknowledged it (MQTT QoS 1 PUBACK), so access records,
 * results and link events survive a backhaul outage, in order.
 *
 * GW_OUTBOX_BYTES: 12 KB on a PC, 4 KB on the nRF52832 (~25-40 records,
 * RAM is shared with the SoftDevice's 15 links). When it is full the oldest
 * record is dropped and counted. It does not survive a power cut (the Go
 * gateway keeps it on disk); access records also stay in the lock and the
 * platform finds gaps by LOG_SEQ (docs/gateway/nrf52-w5500.md).
 */
#ifndef GW_OUTBOX_H
#define GW_OUTBOX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef GW_OUTBOX_BYTES
#define GW_OUTBOX_BYTES 12288u
#endif

typedef struct {
    uint8_t  buf[GW_OUTBOX_BYTES];
    size_t   head, tail, used; /* head: oldest record; tail: next write */
    uint32_t count, dropped;
} outbox_t;

void outbox_init(outbox_t *o);
/* Appends a record, dropping the oldest ones if needed. false if it can
 * never fit. */
bool outbox_push(outbox_t *o, uint8_t kind, const char *json, size_t n);
/* Copies the oldest record into out (cap bytes); returns its length, or -1
 * if empty. The record stays until outbox_pop. */
int outbox_peek(const outbox_t *o, uint8_t *kind, char *out, size_t cap);
void outbox_pop(outbox_t *o);

#endif
