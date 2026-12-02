/*
 * Minimal JSON for the gateway <-> platform messages (no allocation):
 * a tokenizer for the two messages the gateway receives (down/cmd,
 * down/gw), a writer for the ones it sends, base64 and RFC 3339 time.
 */
#ifndef GW_JSON_H
#define GW_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { JT_OBJ = 1, JT_ARR, JT_STR, JT_PRIM } jt_type_t;

typedef struct {
    uint8_t  type;
    uint16_t start, end; /* [start, end) in the input; strings without quotes */
    uint16_t size;       /* children: members of an object (keys), items of an array */
} jtok_t;

/* Returns the number of tokens (t[] needs one spare entry), or -1 on bad
 * input / too many tokens.
 * Object members are key token followed by its value. Inputs up to 64 KiB. */
int jt_parse(const char *js, size_t len, jtok_t *t, int max);
/* Index of the token after the subtree at i. */
int jt_skip(const jtok_t *t, int i);
/* Value token of key in the object at obj, or -1. */
int jt_get(const char *js, const jtok_t *t, int obj, const char *key);
bool jt_eq(const char *js, const jtok_t *t, int i, const char *s);
/* Unsigned decimal (or hex with base 16) of a primitive / string token. */
bool jt_u64(const char *js, const jtok_t *t, int i, int base, uint64_t *out);
/* Copies a string token (no escape handling: the protocol never escapes). */
size_t jt_str(const char *js, const jtok_t *t, int i, char *out, size_t cap);

/* base64 (RFC 4648, standard alphabet, padded) */
int b64_decode(const char *in, size_t n, uint8_t *out, size_t cap); /* bytes, or -1 */
size_t b64_encode(const uint8_t *in, size_t n, char *out, size_t cap); /* chars (NUL added), 0 if no room */

/* "2026-12-01T08:00:30Z", "...30.123+08:00" -> Unix milliseconds. false if malformed. */
bool rfc3339_ms(const char *s, size_t n, int64_t *out);

/* Writer: appends to a fixed buffer; on overflow ok becomes false. */
typedef struct {
    char  *buf;
    size_t cap, n;
    bool   ok;
    bool   first; /* no comma before the next member */
} jw_t;

void jw_init(jw_t *w, char *buf, size_t cap);
void jw_obj_begin(jw_t *w);
void jw_obj_end(jw_t *w);
void jw_str(jw_t *w, const char *key, const char *val);
void jw_int(jw_t *w, const char *key, int64_t val);
void jw_bool(jw_t *w, const char *key, bool val);
void jw_hex64(jw_t *w, const char *key, uint64_t v); /* "%016x" string */
void jw_b64(jw_t *w, const char *key, const uint8_t *d, size_t n);

#ifdef __cplusplus
}
#endif

#endif
