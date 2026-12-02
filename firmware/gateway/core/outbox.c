#include "outbox.h"

#include <string.h>

#define HDR 3u /* kind, length LE16 */

void outbox_init(outbox_t *o) { memset(o, 0, sizeof(*o)); }

static void put(outbox_t *o, const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        o->buf[o->tail] = d[i];
        o->tail = (o->tail + 1) % GW_OUTBOX_BYTES;
    }
    o->used += n;
}

static uint8_t at(const outbox_t *o, size_t off) { return o->buf[(o->head + off) % GW_OUTBOX_BYTES]; }

static size_t head_len(const outbox_t *o) { return HDR + (size_t)(at(o, 1) | (at(o, 2) << 8)); }

void outbox_pop(outbox_t *o)
{
    if (!o->count) return;
    size_t n = head_len(o);
    o->head = (o->head + n) % GW_OUTBOX_BYTES;
    o->used -= n;
    o->count--;
}

bool outbox_push(outbox_t *o, uint8_t kind, const char *json, size_t n)
{
    if (n > 0xFFFF || HDR + n > GW_OUTBOX_BYTES) return false;
    while (GW_OUTBOX_BYTES - o->used < HDR + n) {
        outbox_pop(o);
        o->dropped++;
    }
    uint8_t h[HDR] = {kind, (uint8_t)n, (uint8_t)(n >> 8)};
    put(o, h, HDR);
    put(o, (const uint8_t *)json, n);
    o->count++;
    return true;
}

int outbox_peek(const outbox_t *o, uint8_t *kind, char *out, size_t cap)
{
    if (!o->count) return -1;
    size_t n = head_len(o) - HDR;
    if (n > cap) return -1;
    *kind = at(o, 0);
    for (size_t i = 0; i < n; i++) out[i] = (char)at(o, HDR + i);
    return (int)n;
}
