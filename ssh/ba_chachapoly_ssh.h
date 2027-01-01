/*
 * ba_chachapoly_ssh.h — chacha20-poly1305@openssh.com (OpenSSH PROTOCOL.chacha20poly1305).
 *
 * 64 bytes of key from the key exchange: bytes 0-31 are K_2 (payload key), bytes 32-63 are K_1
 * (length key). The packet sequence number, 64-bit big-endian, is the ChaCha20 nonce.
 *   length:  ChaCha20(K_1, seq, counter 0) over the 4-byte packet length
 *   payload: ChaCha20(K_2, seq, counter 1) over padding-length byte, payload and padding
 *   tag:     Poly1305, key = the first 32 bytes of ChaCha20(K_2, seq, counter 0), over the
 *            encrypted length and the encrypted payload
 */

#ifndef BOOTAI_CHACHAPOLY_SSH_H
#define BOOTAI_CHACHAPOLY_SSH_H

#include <stddef.h>
#include <stdint.h>

#define BA_CPSSH_KEY_LEN 64
#define BA_CPSSH_TAG_LEN 16

typedef struct {
    uint8_t k_main[32];   /* K_2 */
    uint8_t k_len[32];    /* K_1 */
} ba_cpssh;

void ba_cpssh_init(ba_cpssh *c, const uint8_t key[BA_CPSSH_KEY_LEN]);
void ba_cpssh_wipe(ba_cpssh *c);

/* Decrypt the 4-byte length field of packet `seq` (no authentication yet). */
uint32_t ba_cpssh_length(const ba_cpssh *c, uint32_t seq, const uint8_t enc_len[4]);

/* pkt = encrypted length (4) + encrypted body (len - 4). Checks the tag first; only on a match
 * decrypts the body in place (pkt[4..len)). Returns 0 ok, -1 bad tag (pkt unchanged). */
int ba_cpssh_open(const ba_cpssh *c, uint32_t seq, uint8_t *pkt, size_t len,
                  const uint8_t tag[BA_CPSSH_TAG_LEN]);

/* pkt = plain length (4) + plain body; encrypts in place and writes the tag. */
void ba_cpssh_seal(const ba_cpssh *c, uint32_t seq, uint8_t *pkt, size_t len,
                   uint8_t tag[BA_CPSSH_TAG_LEN]);

#endif /* BOOTAI_CHACHAPOLY_SSH_H */
