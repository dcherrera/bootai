/*
 * test_fmath_ref.c — the exact division and square root of fmath_ref.h (the kernels' algorithm)
 * against the host's own IEEE division and sqrtf
 *
 *   make test-nvk80             sampled: every 65521st square root, 2 M divisions, the edge cases
 *   make test-nvk80-fmath-full  every non-negative finite float's square root (2^31 - 2^23),
 *                               200 M divisions
 *
 * Red (seen, sampled run): the denormal shift 1 - e as 2 - e, no normalizing when ma < mb, the
 * denormal sticky bit dropped, the odd-exponent shift 24 as 23, the sqrt round-up r > s as r >= s.
 * Equivalent by construction: r > mb as r >= mb (no quotient of two floats is exactly halfway between
 * two), and the denormal scale 2^24 as 2^25 (the exponent is adjusted by the scale either way).
 */

#include "fmath_ref.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

static int finite(uint32_t v) { return ((v >> 23) & 0xffu) != 0xffu; }

static int bad_sqrt(uint32_t a) {
    volatile float f = fref_float(a);
    uint32_t want = fref_bits(sqrtf(f)), got = fref_sqrt(a);
    if (a >> 31 && (a & 0x7fffffffu)) return !(got == 0xffc00000u && isnan(fref_float(want)));
    if (got != want) {
        printf("    sqrt(%08x): want %08x got %08x\n", a, want, got);
        return 1;
    }
    return 0;
}

static int bad_div(uint32_t a, uint32_t b) {
    volatile float x = fref_float(a), y = fref_float(b);
    volatile float q = x / y;
    uint32_t want = fref_bits(q), got = fref_div(a, b);
    if (got != want) {
        printf("    %08x / %08x: want %08x got %08x\n", a, b, want, got);
        return 1;
    }
    return 0;
}

/* a float of random bits, sometimes from a narrow exponent band (denormals, near the edges) */
static uint32_t rfloat(void) {
    uint32_t v = rnd(), k = rnd() % 8u;
    if (k == 0) v &= 0x807fffffu;                                   /* denormal */
    else if (k == 1) v = (v & 0x807fffffu) | ((rnd() % 4u) << 23);  /* the smallest normals */
    else if (k == 2) v = (v & 0x807fffffu) | ((250u + rnd() % 5u) << 23);
    else if (k == 3) v &= 0xbf800000u | (rnd() & 0x7fu);            /* short mantissas: exact quotients */
    return finite(v) ? v : v & 0xbfffffffu;
}

static void test_sqrt(int full) {
    int bad = 0;
    uint32_t n = 0;
    for (uint64_t a = 0; a < 0x7f800000ull; a += full ? 1u : 65521u, n++) bad += bad_sqrt((uint32_t)a);
    static const uint32_t edge[] = { 0, 0x80000000u, 1, 2, 3, 0x7fffffu, 0x800000u, 0x800001u, 0x3f800000u,
                                     0x3f800001u, 0x40000000u, 0x7f7fffffu, 0x3f7fffffu, 0x00400000u,
                                     0x358637bdu /* 1e-6 */, 0xbf800000u, 0x80000001u };
    for (unsigned i = 0; i < sizeof edge / sizeof edge[0]; i++, n++) bad += bad_sqrt(edge[i]);
    printf("  sqrt: %u inputs, %d wrong\n", n, bad);
    CHECK(bad == 0, "sqrt: every input as sqrtf");
}

static void test_div(int full) {
    int bad = 0;
    uint64_t n = full ? 200000000ull : 2000000ull, i;
    for (i = 0; i < n; i++) {
        uint32_t a = rfloat(), b = rfloat();
        if (!(b & 0x7fffffffu)) b |= 1u;
        bad += bad_div(a, b);
        if (bad > 20) break;
    }
    static const uint32_t edge[][2] = {
        { 0, 0x3f800000u }, { 0x80000000u, 0x3f800000u }, { 0, 0xbf800000u }, { 0x3f800000u, 0x3f800000u },
        { 0x3f800000u, 0x40400000u }, { 0x00000001u, 0x40000000u }, { 0x00000003u, 0x40000000u },
        { 0x00800000u, 0x40000000u }, { 0x00ffffffu, 0x40000000u }, { 0x7f7fffffu, 0x3f000000u },
        { 0x7f7fffffu, 0x00000001u }, { 0x00000001u, 0x7f7fffffu }, { 0x3f800000u, 0x7f7fffffu },
        { 0x3f800000u, 0x3f7fffffu }, { 0x3f7fffffu, 0x3f800000u }, { 0x00400000u, 0x3f800000u },
    };
    for (unsigned k = 0; k < sizeof edge / sizeof edge[0]; k++, i++) bad += bad_div(edge[k][0], edge[k][1]);
    printf("  div: %llu pairs, %d wrong\n", (unsigned long long)i, bad);
    CHECK(bad == 0, "div: every pair as the FPU's");
}

int main(int argc, char **argv) {
    int full = argc > 1 && !strcmp(argv[1], "full");
    test_sqrt(full);
    test_div(full);
    printf("nv fmath ref tests (%s): %d checks, %d failed\n", full ? "full" : "sampled", checks, failures);
    return failures ? 1 : 0;
}
