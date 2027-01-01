/*
 * test_ssh_drbg.c — host test: the SSH random source's health tests and DRBG (ssh plan 0.2).
 *
 *   health: varied samples pass; a stuck source (RCT) and a dominant value (APT) fail; too few
 *           samples fail
 *   drbg:   no output before a passing seed; output differs per read and per seed; a failed
 *           health test leaves it unseeded; a trusted (firmware) seed works alone
 */

#include "ssh/ba_drbg.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

static uint32_t s[BA_JITTER_SAMPLES];
static uint64_t x = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) {
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return (uint32_t)x;
}

static void varied(void) {
    for (int i = 0; i < BA_JITTER_SAMPLES; i++) s[i] = 300 + rnd() % 97;
}

/* window at w: exactly n samples with low byte 0x88, spread evenly (no long runs); the others
 * have low bytes 0x00-0x60, each different from its neighbour */
static void skew(int w, int n) {
    int m = BA_APT_WINDOW - n;   /* m divides by gcd(m, 512), so exactly m slots fall below m */
    for (int j = 0; j < BA_APT_WINDOW; j++)
        s[w + j] = (j * m) % BA_APT_WINDOW < m ? 0x200u + (uint32_t)(j % 97) : 0x188u;
}

int main(void) {
    varied();
    CHECK(ba_jitter_health(s, BA_JITTER_SAMPLES) == 0, "health: varied samples pass");

    varied();
    for (int i = 700; i < 700 + BA_RCT_CUTOFF; i++) s[i] = 333;
    CHECK(ba_jitter_health(s, BA_JITTER_SAMPLES) == -1, "health: a stuck run of BA_RCT_CUTOFF fails the repetition count test");

    varied();
    for (int i = 1024; i < 1024 + BA_APT_WINDOW; i++) s[i] = (i % 16) ? 0x1234 : 0x1200 + i % 97;
    CHECK(ba_jitter_health(s, BA_JITTER_SAMPLES) == -2, "health: one value in 15/16 of a window fails the proportion test");

    /* a real board: one low byte in 380 of 512 in every window (measured worst) must pass */
    varied();
    for (int w = 0; w < BA_JITTER_SAMPLES; w += BA_APT_WINDOW) skew(w, 380);
    CHECK(ba_jitter_health(s, BA_JITTER_SAMPLES) == 0, "health: a board-like skew (380/512 one value) passes");

    /* the APT boundary: BA_APT_CUTOFF of one value passes, one more fails */
    for (int extra = 0; extra < 2; extra++) {
        varied();
        skew(0, BA_APT_CUTOFF + extra);
        CHECK(ba_jitter_health(s, BA_JITTER_SAMPLES) == (extra ? -2 : 0),
              extra ? "health: BA_APT_CUTOFF + 1 of one value fails" : "health: BA_APT_CUTOFF of one value passes");
    }

    for (int i = 0; i < BA_JITTER_SAMPLES; i++) s[i] = (uint32_t)i * 256u + 7u;  /* low byte constant */
    CHECK(ba_jitter_health(s, BA_JITTER_SAMPLES) != 0, "health: samples whose low byte never changes fail");

    varied();
    CHECK(ba_jitter_health(s, 100) != 0, "health: too few samples fail");

    ba_drbg d;
    memset(&d, 0, sizeof(d));
    uint8_t a[48], b[48], c[48];
    memset(a, 0, sizeof(a));
    CHECK(ba_drbg_read(&d, a, sizeof(a)) == -1, "drbg: no output before a seed");

    for (int i = 0; i < BA_JITTER_SAMPLES; i++) s[i] = 555;
    CHECK(ba_drbg_seed_jitter(&d, s, BA_JITTER_SAMPLES) != 0 && ba_drbg_read(&d, a, sizeof(a)) == -1,
          "drbg: a failed health test leaves it unseeded");

    varied();
    CHECK(ba_drbg_seed_jitter(&d, s, BA_JITTER_SAMPLES) == 0, "drbg: seeded from passing jitter");
    ba_drbg_read(&d, a, sizeof(a));
    ba_drbg_read(&d, b, sizeof(b));
    CHECK(memcmp(a, b, sizeof(a)) != 0, "drbg: two reads differ (key erased each block)");

    ba_drbg e;
    memset(&e, 0, sizeof(e));
    varied();
    ba_drbg_seed_jitter(&e, s, BA_JITTER_SAMPLES);
    ba_drbg_read(&e, c, sizeof(c));
    CHECK(memcmp(a, c, sizeof(a)) != 0, "drbg: a different seed gives different output");

    int zeros = 0;
    for (size_t i = 0; i < sizeof(a); i++) zeros += a[i] == 0;
    CHECK(zeros < 8, "drbg: output is not mostly zero");

    ba_drbg f;
    memset(&f, 0, sizeof(f));
    ba_drbg_seed_trusted(&f, "firmware rng bytes", 18);
    CHECK(ba_drbg_read(&f, a, 7) == 0, "drbg: a firmware seed alone works (odd length)");

    if (fails) {
        printf("%d FAILED\n", fails);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
