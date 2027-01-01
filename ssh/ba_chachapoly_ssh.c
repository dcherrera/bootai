/*
 * ba_chachapoly_ssh.c — chacha20-poly1305@openssh.com on Monocypher's ChaCha20 and Poly1305.
 */

#include "ssh/ba_chachapoly_ssh.h"
#include "efi/crypto/monocypher.h"

static void seq_nonce(uint32_t seq, uint8_t n[8]) {
    n[0] = n[1] = n[2] = n[3] = 0;
    n[4] = (uint8_t)(seq >> 24);
    n[5] = (uint8_t)(seq >> 16);
    n[6] = (uint8_t)(seq >> 8);
    n[7] = (uint8_t)seq;
}

void ba_cpssh_init(ba_cpssh *c, const uint8_t key[BA_CPSSH_KEY_LEN]) {
    for (int i = 0; i < 32; i++) {
        c->k_main[i] = key[i];
        c->k_len[i] = key[32 + i];
    }
}

void ba_cpssh_wipe(ba_cpssh *c) { crypto_wipe(c, sizeof(*c)); }

uint32_t ba_cpssh_length(const ba_cpssh *c, uint32_t seq, const uint8_t enc_len[4]) {
    uint8_t n[8], p[4];
    seq_nonce(seq, n);
    crypto_chacha20_djb(p, enc_len, 4, c->k_len, n, 0);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void poly_key(const ba_cpssh *c, const uint8_t n[8], uint8_t pk[32]) {
    static const uint8_t zero[32];
    crypto_chacha20_djb(pk, zero, 32, c->k_main, n, 0);
}

int ba_cpssh_open(const ba_cpssh *c, uint32_t seq, uint8_t *pkt, size_t len,
                  const uint8_t tag[BA_CPSSH_TAG_LEN]) {
    uint8_t n[8], pk[32], want[16];
    if (len < 4) return -1;
    seq_nonce(seq, n);
    poly_key(c, n, pk);
    crypto_poly1305(want, pkt, len, pk);
    crypto_wipe(pk, sizeof(pk));
    if (crypto_verify16(want, tag) != 0) return -1;
    crypto_chacha20_djb(pkt + 4, pkt + 4, len - 4, c->k_main, n, 1);
    return 0;
}

void ba_cpssh_seal(const ba_cpssh *c, uint32_t seq, uint8_t *pkt, size_t len,
                   uint8_t tag[BA_CPSSH_TAG_LEN]) {
    uint8_t n[8], pk[32];
    seq_nonce(seq, n);
    crypto_chacha20_djb(pkt, pkt, 4, c->k_len, n, 0);
    crypto_chacha20_djb(pkt + 4, pkt + 4, len - 4, c->k_main, n, 1);
    poly_key(c, n, pk);
    crypto_poly1305(tag, pkt, len, pk);
    crypto_wipe(pk, sizeof(pk));
}
