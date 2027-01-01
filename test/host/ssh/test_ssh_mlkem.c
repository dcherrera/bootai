/*
 * test_ssh_mlkem.c — host test: ML-KEM-768 (FIPS 203, the vendored mlkem-native) against the
 * NIST ACVP vectors in vectors/mlkem768_acvp.txt (gen_mlkem768_acvp.sh makes that file):
 *
 *   keygen:   (d, z) -> (ek, dk)                          25 vectors
 *   encap:    (ek, m) -> (c, K)                           25 vectors
 *   decap:    (dk, c) -> K, valid and modified c          10 vectors (implicit rejection)
 *   ekcheck:  encapsulation key input check (§7.2)        10 vectors (5 pass, 5 fail)
 *   dkcheck:  decapsulation key input check (§7.3)        10 vectors (5 pass, 5 fail)
 *
 * Then a round trip with a flipped ciphertext bit: the two sides must disagree.
 * Usage: test_ssh_mlkem [vectors file]
 */

#include "efi/ba_sha256.h"
#include "efi/crypto/ba_mlkem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PK MLKEM768_PUBLICKEYBYTES
#define SK MLKEM768_SECRETKEYBYTES
#define CT MLKEM768_CIPHERTEXTBYTES

static int fails;

static int unhex(const char *h, uint8_t *out, size_t n) {
    if (strlen(h) != 2 * n) return -1;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(h + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return 0;
}

static int eq_hash(const uint8_t *d, size_t n, const uint8_t want[32]) {
    uint8_t h[32];
    ba_sha256(d, n, h);
    return memcmp(h, want, 32) == 0;
}

int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "test/host/ssh/vectors/mlkem768_acvp.txt";
    FILE *f = fopen(path, "r");
    if (!f) { printf("FAIL cannot open %s\n", path); return 1; }

    static char line[16384];
    static uint8_t pk[PK], sk[SK], ct[CT], ct2[CT];
    uint8_t d[64], m[32] = {0}, k[32], k2[32], hp[32], hs[32];
    int n_kg = 0, n_enc = 0, n_dec = 0, n_ek = 0, n_dk = 0, bad_kg = 0, bad_enc = 0, bad_dec = 0, bad_ek = 0, bad_dk = 0;

    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        line[strcspn(line, "\n")] = 0;
        char *kind = strtok(line, " ");
        char *a = strtok(0, " "), *b = strtok(0, " "), *c = strtok(0, " "), *e = strtok(0, " ");
        if (!kind || !a || !b) { printf("FAIL malformed line\n"); fails++; continue; }

        if (strcmp(kind, "keygen") == 0) {
            n_kg++;
            int ok = c && e && unhex(a, d, 32) == 0 && unhex(b, d + 32, 32) == 0 && unhex(c, hp, 32) == 0 &&
                     unhex(e, hs, 32) == 0 && ba_mlkem_keypair_derand(pk, sk, d) == 0 &&
                     eq_hash(pk, PK, hp) && eq_hash(sk, SK, hs);
            bad_kg += !ok;
        } else if (strcmp(kind, "encap") == 0) {
            n_enc++;
            int ok = c && e && unhex(a, pk, PK) == 0 && unhex(b, m, 32) == 0 && unhex(c, hp, 32) == 0 &&
                     unhex(e, k2, 32) == 0 && ba_mlkem_enc_derand(ct, k, pk, m) == 0 &&
                     eq_hash(ct, CT, hp) && memcmp(k, k2, 32) == 0;
            bad_enc += !ok;
        } else if (strcmp(kind, "decap") == 0) {
            n_dec++;
            int ok = c && unhex(a, sk, SK) == 0 && unhex(b, ct, CT) == 0 && unhex(c, k2, 32) == 0 &&
                     ba_mlkem_dec(k, ct, sk) == 0 && memcmp(k, k2, 32) == 0;
            bad_dec += !ok;
        } else if (strcmp(kind, "ekcheck") == 0) {
            n_ek++;
            int want = a[0] == '1';
            int ok = unhex(b, pk, PK) == 0 && (ba_mlkem_check_pk(pk) == 0) == want &&
                     (ba_mlkem_enc_derand(ct, k, pk, m) == 0) == want;   /* encaps runs the same check */
            bad_ek += !ok;
        } else if (strcmp(kind, "dkcheck") == 0) {
            n_dk++;
            int want = a[0] == '1';
            int ok = unhex(b, sk, SK) == 0 && (ba_mlkem_check_sk(sk) == 0) == want;
            bad_dk += !ok;
        } else {
            printf("FAIL unknown vector kind %s\n", kind);
            fails++;
        }
    }
    fclose(f);

#define REPORT(name, n, want, bad) do { \
        if ((n) == (want) && (bad) == 0) printf("ok   mlkem768: %d/%d ACVP %s vectors\n", (n) - (bad), (n), name); \
        else { printf("FAIL mlkem768: %s %d of %d wrong (expected %d vectors)\n", name, bad, n, want); fails++; } \
    } while (0)
    REPORT("keygen", n_kg, 25, bad_kg);
    REPORT("encap", n_enc, 25, bad_enc);
    REPORT("decap", n_dec, 10, bad_dec);
    REPORT("ek check", n_ek, 10, bad_ek);
    REPORT("dk check", n_dk, 10, bad_dk);

    /* Round trip, then a flipped ciphertext bit: implicit rejection gives a different key. */
    for (int i = 0; i < 64; i++) d[i] = (uint8_t)(i * 7 + 1);
    for (int i = 0; i < 32; i++) m[i] = (uint8_t)(i * 13 + 5);
    int rt = ba_mlkem_keypair_derand(pk, sk, d) == 0 && ba_mlkem_enc_derand(ct, k, pk, m) == 0 &&
             ba_mlkem_dec(k2, ct, sk) == 0 && memcmp(k, k2, 32) == 0;
    if (rt) printf("ok   mlkem768: round trip agrees\n");
    else { printf("FAIL mlkem768: round trip\n"); fails++; }
    memcpy(ct2, ct, CT);
    ct2[500] ^= 0x04;
    int rej = ba_mlkem_dec(k2, ct2, sk) == 0 && memcmp(k, k2, 32) != 0;
    if (rej) printf("ok   mlkem768: a flipped ciphertext bit gives a different key\n");
    else { printf("FAIL mlkem768: flipped ciphertext bit not rejected\n"); fails++; }

    if (fails) { printf("%d FAILED\n", fails); return 1; }
    printf("all ok\n");
    return 0;
}
