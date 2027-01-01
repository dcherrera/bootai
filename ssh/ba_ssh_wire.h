/*
 * ba_ssh_wire.h — SSH wire encoding (RFC 4251 §5): a bounded reader and writer for byte,
 * boolean, uint32, string, name-list and mpint; base64 for key files and fingerprints.
 *
 * The reader never reads past its end: a short or malformed field sets `bad` and every later
 * read returns zero/empty. The writer never writes past its capacity: overflow sets `bad`.
 */

#ifndef BOOTAI_SSH_WIRE_H
#define BOOTAI_SSH_WIRE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t pos;
    int bad;
} ba_rd;

typedef struct {
    uint8_t *p;
    size_t cap;
    size_t len;
    int bad;
} ba_wr;

void     ba_rd_init(ba_rd *r, const uint8_t *p, size_t len);
uint8_t  ba_rd_u8(ba_rd *r);
uint32_t ba_rd_u32(ba_rd *r);
/* A string: returns a pointer into the buffer (not NUL-terminated) and its length. */
const uint8_t *ba_rd_str(ba_rd *r, uint32_t *n);
int      ba_rd_done(const ba_rd *r);          /* 1 if all read and nothing bad */

void ba_wr_init(ba_wr *w, uint8_t *p, size_t cap);
void ba_wr_u8(ba_wr *w, uint8_t v);
void ba_wr_u32(ba_wr *w, uint32_t v);
void ba_wr_raw(ba_wr *w, const void *d, size_t n);
void ba_wr_str(ba_wr *w, const void *d, size_t n);
void ba_wr_cstr(ba_wr *w, const char *s);
/* mpint from an unsigned big-endian byte string (leading zeros dropped, 0x00 added if the top
 * bit is set), as OpenSSH encodes the curve25519 shared secret. */
void ba_wr_mpint(ba_wr *w, const uint8_t *be, size_t n);

uint32_t ba_be32(const uint8_t *p);
void     ba_put_be32(uint8_t *p, uint32_t v);

/* 1 if the comma-separated list (len bytes) contains name exactly. */
int ba_namelist_has(const uint8_t *list, size_t len, const char *name);
/* Walk a comma-separated list in order: sets *name / *nlen to the entry at *pos and moves *pos
 * past it. Start with *pos = 0; returns 0 once the list is exhausted. */
int ba_namelist_next(const uint8_t *list, size_t len, size_t *pos, const uint8_t **name, size_t *nlen);
/* 1 if a[0..an) equals the C string s. */
int ba_str_is(const uint8_t *a, size_t an, const char *s);

/* Base64 (RFC 4648, padded). decode returns bytes written or -1 on bad input / overflow;
 * encode writes no padding when `pad` is 0 (OpenSSH fingerprints) and returns the length. */
int ba_b64_decode(const char *in, size_t n, uint8_t *out, size_t cap);
int ba_b64_encode(const uint8_t *in, size_t n, char *out, size_t cap, int pad);

#endif /* BOOTAI_SSH_WIRE_H */
