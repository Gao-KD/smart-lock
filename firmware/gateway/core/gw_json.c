#include "gw_json.h"

#include <stdio.h>
#include <string.h>

/* ---------------- tokenizer ---------------- */

int jt_parse(const char *js, size_t len, jtok_t *t, int max)
{
    int n = 0;
    int stack[16], depth = 0;
    if (len > 0xFFFF || max < 2) return -1;
    max--; /* keep one slot for the terminator jt_skip stops at */
    for (size_t i = 0; i < len; i++) {
        char c = js[i];
        switch (c) {
        case '{':
        case '[':
            if (n >= max || depth >= 16) return -1;
            if (depth) t[stack[depth - 1]].size++;
            t[n] = (jtok_t){ (uint8_t)(c == '{' ? JT_OBJ : JT_ARR), (uint16_t)i, 0, 0 };
            stack[depth++] = n++;
            break;
        case '}':
        case ']':
            if (!depth) return -1;
            t[stack[--depth]].end = (uint16_t)(i + 1);
            break;
        case '"': {
            size_t s = ++i;
            while (i < len && js[i] != '"') {
                if (js[i] == '\\') i++;
                i++;
            }
            if (i >= len || n >= max) return -1;
            t[n++] = (jtok_t){ JT_STR, (uint16_t)s, (uint16_t)i, 0 };
            break;
        }
        case ' ': case '\t': case '\r': case '\n': case ':': case ',':
            break;
        default: {
            size_t s = i;
            while (i < len && js[i] != ',' && js[i] != '}' && js[i] != ']' && js[i] != ' ' && js[i] != '\n'
                   && js[i] != '\r' && js[i] != '\t') {
                i++;
            }
            if (n >= max) return -1;
            t[n++] = (jtok_t){ JT_PRIM, (uint16_t)s, (uint16_t)i, 0 };
            i--;
            break;
        }
        }
    }
    if (depth) return -1;
    t[n] = (jtok_t){ 0, 0, 0, 0 };
    /* sizes: count direct children (keys for objects, items for arrays) */
    for (int k = 0; k < n; k++) {
        if (t[k].type != JT_OBJ && t[k].type != JT_ARR) continue;
        uint16_t cnt = 0;
        int j = k + 1;
        while (j < n && t[j].start < t[k].end) {
            cnt++;
            if (t[k].type == JT_OBJ) j = jt_skip(t, j); /* key */
            j = jt_skip(t, j);                          /* value / item */
        }
        t[k].size = cnt;
    }
    return n;
}

int jt_skip(const jtok_t *t, int i)
{
    if (t[i].type != JT_OBJ && t[i].type != JT_ARR) return i + 1;
    int j = i + 1;
    /* every token inside the container's span belongs to it */
    while (t[j].type && t[j].start < t[i].end && t[j].start > t[i].start) j++;
    return j;
}

bool jt_eq(const char *js, const jtok_t *t, int i, const char *s)
{
    size_t l = strlen(s);
    return t[i].type == JT_STR && (size_t)(t[i].end - t[i].start) == l && memcmp(js + t[i].start, s, l) == 0;
}

int jt_get(const char *js, const jtok_t *t, int obj, const char *key)
{
    if (t[obj].type != JT_OBJ) return -1;
    int j = obj + 1;
    for (unsigned m = 0; m < t[obj].size; m++) {
        if (jt_eq(js, t, j, key)) return j + 1;
        j = jt_skip(t, j + 1);
    }
    return -1;
}

bool jt_u64(const char *js, const jtok_t *t, int i, int base, uint64_t *out)
{
    if (i < 0) return false;
    uint64_t v = 0;
    if (t[i].end <= t[i].start) return false;
    for (unsigned k = t[i].start; k < t[i].end; k++) {
        char c = js[k];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return false;
        v = v * (uint64_t)base + d;
    }
    *out = v;
    return true;
}

size_t jt_str(const char *js, const jtok_t *t, int i, char *out, size_t cap)
{
    if (i < 0 || cap == 0) return 0;
    size_t l = (size_t)(t[i].end - t[i].start);
    if (l >= cap) l = cap - 1;
    memcpy(out, js + t[i].start, l);
    out[l] = 0;
    return l;
}

/* ---------------- base64 ---------------- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64v(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int b64_decode(const char *in, size_t n, uint8_t *out, size_t cap)
{
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '=') break;
        int v = b64v(in[i]);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)o;
}

size_t b64_encode(const uint8_t *in, size_t n, char *out, size_t cap)
{
    size_t need = (n + 2) / 3 * 4;
    if (need + 1 > cap) return 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? B64[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

/* ---------------- RFC 3339 ---------------- */

static int num(const char *s, int n)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

/* days since 1970-01-01 (Howard Hinnant's days_from_civil) */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

bool rfc3339_ms(const char *s, size_t n, int64_t *out)
{
    if (n < 20 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != 't') || s[13] != ':' || s[16] != ':') {
        return false;
    }
    int y = num(s, 4), mo = num(s + 5, 2), d = num(s + 8, 2), h = num(s + 11, 2), mi = num(s + 14, 2),
        se = num(s + 17, 2);
    if (y < 0 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || mi < 0 || se < 0) return false;
    size_t i = 19;
    int ms = 0, scale = 100;
    if (i < n && s[i] == '.') {
        for (i++; i < n && s[i] >= '0' && s[i] <= '9'; i++) {
            ms += (s[i] - '0') * scale;
            scale /= 10;
        }
    }
    int off = 0;
    if (i < n && (s[i] == 'Z' || s[i] == 'z')) {
        i++;
    } else if (i + 6 <= n && (s[i] == '+' || s[i] == '-') && s[i + 3] == ':') {
        int oh = num(s + i + 1, 2), om = num(s + i + 4, 2);
        if (oh < 0 || om < 0) return false;
        off = (oh * 60 + om) * (s[i] == '+' ? 1 : -1);
        i += 6;
    } else {
        return false;
    }
    int64_t secs = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - (int64_t)off * 60;
    *out = secs * 1000 + ms;
    return i == n;
}

/* ---------------- writer ---------------- */

static void put(jw_t *w, const char *s, size_t n)
{
    if (!w->ok || w->n + n + 1 > w->cap) {
        w->ok = false;
        return;
    }
    memcpy(w->buf + w->n, s, n);
    w->n += n;
    w->buf[w->n] = 0;
}

static void key(jw_t *w, const char *k)
{
    if (!w->first) put(w, ",", 1);
    w->first = false;
    put(w, "\"", 1);
    put(w, k, strlen(k));
    put(w, "\":", 2);
}

void jw_init(jw_t *w, char *buf, size_t cap)
{
    w->buf = buf;
    w->cap = cap;
    w->n = 0;
    w->ok = cap > 0;
    w->first = true;
    if (cap) buf[0] = 0;
}

void jw_obj_begin(jw_t *w)
{
    put(w, "{", 1);
    w->first = true;
}

void jw_obj_end(jw_t *w) { put(w, "}", 1); }

void jw_str(jw_t *w, const char *k, const char *v)
{
    key(w, k);
    put(w, "\"", 1);
    for (const char *p = v; *p; p++) {
        if (*p == '"' || *p == '\\') put(w, "\\", 1);
        put(w, p, 1);
    }
    put(w, "\"", 1);
}

void jw_int(jw_t *w, const char *k, int64_t v)
{
    /* by hand: newlib-nano's printf (the MCU ports) has no %lld and prints "ld" */
    char b[24];
    size_t i = sizeof(b);
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    do {
        b[--i] = (char)('0' + u % 10u);
        u /= 10u;
    } while (u);
    if (v < 0) b[--i] = '-';
    key(w, k);
    put(w, b + i, sizeof(b) - i);
}

void jw_bool(jw_t *w, const char *k, bool v)
{
    key(w, k);
    put(w, v ? "true" : "false", v ? 4 : 5);
}

void jw_hex64(jw_t *w, const char *k, uint64_t v)
{
    char b[20];
    int n = snprintf(b, sizeof(b), "\"%08lx%08lx\"", (unsigned long)(v >> 32), (unsigned long)(v & 0xFFFFFFFFu));
    key(w, k);
    put(w, b, (size_t)n);
}

void jw_b64(jw_t *w, const char *k, const uint8_t *d, size_t n)
{
    char b[400];
    size_t l = b64_encode(d, n, b, sizeof(b));
    if (!l && n) {
        w->ok = false;
        return;
    }
    key(w, k);
    put(w, "\"", 1);
    put(w, b, l);
    put(w, "\"", 1);
}
