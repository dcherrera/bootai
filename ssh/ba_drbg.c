/*
 * ba_drbg.c — jitter health tests + ChaCha20 DRBG (see ba_drbg.h).
 */

#include "ssh/ba_drbg.h"
#include "efi/ba_sha256.h"
#include "efi/crypto/monocypher.h"

int ba_jitter_health(const uint32_t *s, size_t n) {
    if (n < BA_APT_WINDOW) return -2;
    size_t run = 1;
    for (size_t i = 1; i < n; i++) {
        run = (s[i] & 0xff) == (s[i - 1] & 0xff) ? run + 1 : 1;
        if (run >= BA_RCT_CUTOFF) return -1;
    }
    for (size_t w = 0; w + BA_APT_WINDOW <= n; w += BA_APT_WINDOW) {
        uint8_t first = (uint8_t)s[w];
        size_t count = 0;
        for (size_t i = w; i < w + BA_APT_WINDOW; i++) count += (uint8_t)s[i] == first;
        if (count > BA_APT_CUTOFF) return -2;
        /* the test above only follows the window's first value; also catch a dominant value */
        uint16_t hist[256] = { 0 };
        for (size_t i = w; i < w + BA_APT_WINDOW; i++)
            if (++hist[(uint8_t)s[i]] > BA_APT_CUTOFF) return -2;
    }
    return 0;
}

void ba_drbg_mix(ba_drbg *d, uint8_t tag, const void *data, size_t n) {
    ba_sha256_ctx h;
    ba_sha256_init(&h);
    ba_sha256_update(&h, d->key, 32);
    ba_sha256_update(&h, &tag, 1);
    ba_sha256_update(&h, data, n);
    ba_sha256_final(&h, d->key);
    crypto_wipe(&h, sizeof(h));
}

int ba_drbg_seed_jitter(ba_drbg *d, const uint32_t *samples, size_t n) {
    int r = ba_jitter_health(samples, n);
    if (r != 0) return r;
    ba_drbg_mix(d, 'J', samples, n * sizeof(uint32_t));
    d->seeded = 1;
    return 0;
}

void ba_drbg_seed_trusted(ba_drbg *d, const void *data, size_t n) {
    ba_drbg_mix(d, 'R', data, n);
    d->seeded = 1;
}

int ba_drbg_read(ba_drbg *d, uint8_t *out, size_t n) {
    static const uint8_t nonce[8];
    uint8_t blk[64];
    if (!d->seeded) return -1;
    while (n > 0) {
        /* fast key erasure: each 64-byte block gives a new key (32) and up to 32 output bytes */
        crypto_chacha20_djb(blk, 0, 64, d->key, nonce, 0);
        for (int i = 0; i < 32; i++) d->key[i] = blk[i];
        size_t k = n < 32 ? n : 32;
        for (size_t i = 0; i < k; i++) out[i] = blk[32 + i];
        out += k;
        n -= k;
    }
    crypto_wipe(blk, sizeof(blk));
    return 0;
}
