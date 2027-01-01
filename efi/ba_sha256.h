/*
 * ba_sha256.h — SHA-256 (FIPS 180-4). Freestanding; shared by the model
 * fetch (manifest check) and, later, SSH.
 */

#ifndef BOOTAI_SHA256_H
#define BOOTAI_SHA256_H

#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t len;        /* bytes hashed so far */
    uint8_t  blk[64];
    uint32_t blk_len;
} ba_sha256_ctx;

void ba_sha256_init(ba_sha256_ctx *c);
void ba_sha256_update(ba_sha256_ctx *c, const void *data, uint64_t n);
void ba_sha256_final(ba_sha256_ctx *c, uint8_t out[32]);
void ba_sha256(const void *data, uint64_t n, uint8_t out[32]);

#endif /* BOOTAI_SHA256_H */
