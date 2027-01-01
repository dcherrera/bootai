/*
 * ba_ssh_wire.c — SSH wire encoding, bounded (see ba_ssh_wire.h).
 */

#include "ssh/ba_ssh_wire.h"

uint32_t ba_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

void ba_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

void ba_rd_init(ba_rd *r, const uint8_t *p, size_t len) {
    r->p = p;
    r->len = len;
    r->pos = 0;
    r->bad = 0;
}

uint8_t ba_rd_u8(ba_rd *r) {
    if (r->bad || r->len - r->pos < 1) { r->bad = 1; return 0; }
    return r->p[r->pos++];
}

uint32_t ba_rd_u32(ba_rd *r) {
    if (r->bad || r->len - r->pos < 4) { r->bad = 1; return 0; }
    uint32_t v = ba_be32(r->p + r->pos);
    r->pos += 4;
    return v;
}

const uint8_t *ba_rd_str(ba_rd *r, uint32_t *n) {
    static const uint8_t empty[1];
    uint32_t len = ba_rd_u32(r);
    if (r->bad || len > r->len - r->pos) {
        r->bad = 1;
        *n = 0;
        return empty;
    }
    const uint8_t *s = r->p + r->pos;
    r->pos += len;
    *n = len;
    return s;
}

int ba_rd_done(const ba_rd *r) { return !r->bad && r->pos == r->len; }

void ba_wr_init(ba_wr *w, uint8_t *p, size_t cap) {
    w->p = p;
    w->cap = cap;
    w->len = 0;
    w->bad = 0;
}

void ba_wr_raw(ba_wr *w, const void *d, size_t n) {
    if (w->bad || w->cap - w->len < n) { w->bad = 1; return; }
    const uint8_t *s = (const uint8_t *)d;
    for (size_t i = 0; i < n; i++) w->p[w->len + i] = s[i];
    w->len += n;
}

void ba_wr_u8(ba_wr *w, uint8_t v) { ba_wr_raw(w, &v, 1); }

void ba_wr_u32(ba_wr *w, uint32_t v) {
    uint8_t b[4];
    ba_put_be32(b, v);
    ba_wr_raw(w, b, 4);
}

void ba_wr_str(ba_wr *w, const void *d, size_t n) {
    ba_wr_u32(w, (uint32_t)n);
    ba_wr_raw(w, d, n);
}

void ba_wr_cstr(ba_wr *w, const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    ba_wr_str(w, s, n);
}

void ba_wr_mpint(ba_wr *w, const uint8_t *be, size_t n) {
    while (n > 0 && be[0] == 0) { be++; n--; }
    if (n > 0 && (be[0] & 0x80)) {
        ba_wr_u32(w, (uint32_t)n + 1);
        ba_wr_u8(w, 0);
    } else {
        ba_wr_u32(w, (uint32_t)n);
    }
    ba_wr_raw(w, be, n);
}

int ba_str_is(const uint8_t *a, size_t an, const char *s) {
    size_t i = 0;
    for (; i < an; i++)
        if (s[i] == 0 || (uint8_t)s[i] != a[i]) return 0;
    return s[i] == 0;
}

int ba_namelist_has(const uint8_t *list, size_t len, const char *name) {
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || list[i] == ',') {
            if (ba_str_is(list + start, i - start, name)) return 1;
            start = i + 1;
        }
    }
    return 0;
}

int ba_namelist_next(const uint8_t *list, size_t len, size_t *pos, const uint8_t **name, size_t *nlen) {
    size_t i = *pos;
    if (i > len) return 0;
    while (i < len && list[i] != ',') i++;
    *name = list + *pos;
    *nlen = i - *pos;
    *pos = i + 1;
    return 1;
}

static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int ba_b64_decode(const char *in, size_t n, uint8_t *out, size_t cap) {
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0, pads = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '=') { pads++; continue; }
        if (pads) return -1;               /* data after padding */
        int v = b64_val(in[i]);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    if (pads > 2 || bits >= 6) return -1;
    return (int)o;
}

int ba_b64_encode(const uint8_t *in, size_t n, char *out, size_t cap, int pad) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        size_t k = n - i;
        if (k > 1) v |= (uint32_t)in[i + 1] << 8;
        if (k > 2) v |= in[i + 2];
        char q[4] = { tbl[(v >> 18) & 63], tbl[(v >> 12) & 63], tbl[(v >> 6) & 63], tbl[v & 63] };
        int emit = k >= 3 ? 4 : (int)k + 1;
        for (int j = 0; j < 4; j++) {
            if (j >= emit && !pad) break;
            if (o + 1 >= cap) return -1;
            out[o++] = j < emit ? q[j] : '=';
        }
    }
    if (o >= cap) return -1;
    out[o] = 0;
    return (int)o;
}
