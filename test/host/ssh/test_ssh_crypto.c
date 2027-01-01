/*
 * test_ssh_crypto.c — host test: the crypto under BootAI's SSH server (ssh plan 1.4).
 *
 *   sha256:     FIPS 180-4 "abc" and the 448-bit two-block message
 *   x25519:     RFC 7748 §6.1 (both sides agree on the published secret)
 *   ed25519:    RFC 8032 §7.1 tests 1 and 2 (key pair, signature, check); a flipped
 *               signature bit and a flipped message bit are rejected
 *   chachapoly: chacha20-poly1305@openssh.com against a vector made independently with
 *               the OpenSSL CLI (commands below); a corrupted tag, a corrupted byte and
 *               the wrong sequence number are each rejected, and leave the packet as it was
 *
 * The chachapoly vector (K_2 = 00..1f, K_1 = 20..3f, seq 7, plain length 00000010 and
 * body 0a 05 "hello, bootai" 00), from OpenSSL 3, where -iv is counter(LE32) || nonce(12)
 * and the djb 64-bit nonce is the last 8 bytes:
 *   openssl enc -chacha20 -K $K1 -iv 00000000000000000000000000000007 -in len  -> enc len
 *   openssl enc -chacha20 -K $K2 -iv 01000000000000000000000000000007 -in body -> enc body
 *   openssl enc -chacha20 -K $K2 -iv 00000000000000000000000000000007 (32 zero bytes) -> pk
 *   openssl mac -macopt hexkey:$PK -in enc_len||enc_body Poly1305 -> tag
 */

#include "efi/ba_sha256.h"
#include "efi/crypto/monocypher.h"
#include "efi/crypto/monocypher-ed25519.h"
#include "ssh/ba_chachapoly_ssh.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

static void unhex(const char *h, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static int eq_hex(const uint8_t *d, size_t n, const char *want) {
    uint8_t w[128];
    unhex(want, w, n);
    return memcmp(d, w, n) == 0;
}

static void test_sha256(void) {
    uint8_t d[32];
    ba_sha256("abc", 3, d);
    CHECK(eq_hex(d, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256 abc");
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    ba_sha256(m, strlen(m), d);
    CHECK(eq_hex(d, 32, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "sha256 448-bit");
}

static void test_x25519(void) {
    uint8_t a[32], b[32], pa[32], pb[32], sa[32], sb[32];
    unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", a, 32);
    unhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", b, 32);
    crypto_x25519_public_key(pa, a);
    crypto_x25519_public_key(pb, b);
    CHECK(eq_hex(pa, 32, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"), "x25519 alice public");
    CHECK(eq_hex(pb, 32, "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"), "x25519 bob public");
    crypto_x25519(sa, a, pb);
    crypto_x25519(sb, b, pa);
    CHECK(eq_hex(sa, 32, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742") &&
          memcmp(sa, sb, 32) == 0, "x25519 shared secret");
}

static void ed_case(const char *name, const char *seed_hex, const char *pub_hex,
                    const char *msg_hex, size_t msg_len, const char *sig_hex) {
    uint8_t seed[32], sk[64], pk[32], msg[64], sig[64];
    char label[96];
    unhex(seed_hex, seed, 32);
    unhex(msg_hex, msg, msg_len);
    crypto_ed25519_key_pair(sk, pk, seed);
    snprintf(label, sizeof(label), "ed25519 %s public key", name);
    CHECK(eq_hex(pk, 32, pub_hex), label);
    crypto_ed25519_sign(sig, sk, msg, msg_len);
    snprintf(label, sizeof(label), "ed25519 %s signature", name);
    CHECK(eq_hex(sig, 64, sig_hex), label);
    snprintf(label, sizeof(label), "ed25519 %s check", name);
    CHECK(crypto_ed25519_check(sig, pk, msg, msg_len) == 0, label);
    sig[10] ^= 0x01;
    snprintf(label, sizeof(label), "ed25519 %s flipped signature refused", name);
    CHECK(crypto_ed25519_check(sig, pk, msg, msg_len) != 0, label);
    sig[10] ^= 0x01;
    uint8_t other[65];
    memcpy(other, msg, msg_len);
    other[msg_len] = 0x5a;
    snprintf(label, sizeof(label), "ed25519 %s other message refused", name);
    CHECK(crypto_ed25519_check(sig, pk, other, msg_len + 1) != 0, label);
}

static void test_ed25519(void) {
    ed_case("rfc8032 test 1",
            "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
            "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "", 0,
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bac"
            "c61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    ed_case("rfc8032 test 2",
            "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
            "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72", 1,
            "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e"
            "458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");
}

static void test_chachapoly(void) {
    uint8_t key[64], pkt[20], tag[16], want_tag[16], plain[20], saved[20];
    for (int i = 0; i < 64; i++) key[i] = (uint8_t)i;
    ba_cpssh c;
    ba_cpssh_init(&c, key);

    static const uint8_t body[16] = { 0x0a, 0x05, 'h', 'e', 'l', 'l', 'o', ',', ' ',
                                      'b', 'o', 'o', 't', 'a', 'i', 0x00 };
    plain[0] = 0; plain[1] = 0; plain[2] = 0; plain[3] = 0x10;
    memcpy(plain + 4, body, 16);
    memcpy(pkt, plain, 20);
    ba_cpssh_seal(&c, 7, pkt, 20, tag);
    CHECK(eq_hex(pkt, 20, "a39afcba22437d2622ef45724c0fd49fa3eeba2c"), "chachapoly ciphertext (openssl vector)");
    unhex("a37f1e0a9c2aeea93e8399eec79e61ac", want_tag, 16);
    CHECK(memcmp(tag, want_tag, 16) == 0, "chachapoly tag (openssl vector)");
    CHECK(ba_cpssh_length(&c, 7, pkt) == 0x10, "chachapoly length decrypts");

    memcpy(saved, pkt, 20);
    tag[3] ^= 0x80;
    CHECK(ba_cpssh_open(&c, 7, pkt, 20, tag) == -1 && memcmp(pkt, saved, 20) == 0,
          "chachapoly corrupted tag refused, packet untouched");
    tag[3] ^= 0x80;
    pkt[9] ^= 0x01;
    CHECK(ba_cpssh_open(&c, 7, pkt, 20, tag) == -1, "chachapoly corrupted payload refused");
    pkt[9] ^= 0x01;
    pkt[1] ^= 0x01;
    CHECK(ba_cpssh_open(&c, 7, pkt, 20, tag) == -1, "chachapoly corrupted length refused");
    pkt[1] ^= 0x01;
    CHECK(ba_cpssh_open(&c, 8, pkt, 20, tag) == -1, "chachapoly wrong sequence number refused (replay)");
    CHECK(ba_cpssh_open(&c, 7, pkt, 20, tag) == 0 && memcmp(pkt + 4, body, 16) == 0,
          "chachapoly opens and decrypts");
    ba_cpssh_wipe(&c);
}

int main(void) {
    test_sha256();
    test_x25519();
    test_ed25519();
    test_chachapoly();
    if (fails) {
        printf("%d FAILED\n", fails);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
