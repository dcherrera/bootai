/*
 * fmath_ref.h — the exact float division and square root of kernels/inc/fdiv.kasi and fsqrt.kasi,
 * step for step in C on 32-bit integers, so the host can prove the algorithm against its own IEEE
 * hardware (test_fmath.c: every square root, and divisions by the million); the kernels' words are
 * then checked against these on the fake SM, and against BootAI's divss/sqrtss on the die.
 *
 * Both round to nearest even, for finite inputs (normal or denormal, either sign, zeros). Not
 * handled (out of the domain BootAI's Qwen reaches): infinities, NaNs, division by zero.
 */

#pragma once

#include <stdint.h>
#include <string.h>

static inline uint32_t fref_bits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static inline float fref_float(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

/* |x| as (mantissa with its leading 1, unbiased exponent); a denormal is first scaled by 2^sc
 * (a float multiply: exact), so no count of leading zeros is needed */
static inline void fref_unpack(uint32_t ax, uint32_t sc, uint32_t *m, int32_t *e) {
    int32_t adj = 0;
    if ((ax >> 23) == 0) {
        ax = fref_bits(fref_float(ax) * fref_float((127u + sc) << 23));
        adj = (int32_t)sc;
    }
    *m = (ax & 0x7fffffu) | 0x800000u;
    *e = (int32_t)(ax >> 23) - 127 - adj;
}

/* a / b, b != 0 */
static inline uint32_t fref_div(uint32_t a, uint32_t b) {
    uint32_t s = (a ^ b) & 0x80000000u, aa = a & 0x7fffffffu, bb = b & 0x7fffffffu, ma, mb, q = 0, r;
    int32_t ea, eb;
    if (aa == 0) return s;
    fref_unpack(aa, 25, &ma, &ea);
    fref_unpack(bb, 25, &mb, &eb);
    int32_t e = ea - eb + 127;                      /* biased, when ma >= mb */
    if (ma < mb) { ma <<= 1; e -= 1; }              /* ma / mb in [1, 2) */
    r = ma;
    for (int i = 0; i < 24; i++) {                  /* q = floor(ma / mb * 2^23), r = 2 * remainder */
        uint32_t ge = r >= mb;
        if (ge) r -= mb;
        q = (q << 1) | ge;
        r <<= 1;
    }
    if (e >= 1) {                                   /* a normal result */
        uint32_t up = r > mb || (r == mb && (q & 1u));
        q += up;
        if (q == 0x1000000u) { q = 0x800000u; e += 1; }
        if (e >= 255) return s | 0x7f800000u;
        return s | ((uint32_t)e << 23) | (q & 0x7fffffu);
    }
    uint32_t sh = (uint32_t)(1 - e);                /* a denormal (or zero) result: round q at bit sh */
    if (sh > 25) return s;
    uint32_t qs = q >> sh, low = q & ((1u << sh) - 1u), half = 1u << (sh - 1u);
    uint32_t up = low > half || (low == half && (r != 0 || (qs & 1u)));
    return s | (qs + up);
}

/* sqrt(a), a >= 0 (-0 gives -0; a negative a gives x86's default NaN, as sqrtss) */
static inline uint32_t fref_sqrt(uint32_t a) {
    if ((a & 0x7fffffffu) == 0) return a;
    if (a >> 31) return 0xffc00000u;
    uint32_t m, s = 0, r = 0;
    int32_t e;
    fref_unpack(a, 24, &m, &e);
    uint32_t j = (e & 1) ? 24u : 23u;               /* X = m << j in [2^46, 2^48), (e - 23 - j) even */
    uint32_t xh = m >> (32u - j), xl = m << j;
    for (int i = 0; i < 24; i++) {                  /* two bits of X at a time, from the top */
        r = (r << 2) | ((xh >> 14) & 3u);
        xh = ((xh << 2) | (xl >> 30)) & 0xffffu;
        xl <<= 2;
        uint32_t t = (s << 2) | 1u, ge = r >= t;
        if (ge) r -= t;
        s = (s << 1) | ge;
    }
    s += r > s;                                     /* X > (s + 1/2)^2: no ties, never 2^24 */
    return ((uint32_t)((e >> 1) + 127) << 23) + (s & 0x7fffffu);
}

/* BootAI's expf (efi/uefi_libc.c), each float operation as it is written there: no FMA */
static inline float fref_expf(float x) {
    if (x != x) return x;
    if (x >= 88.72f) return fref_float(0x7f800000u);
    if (x <= -87.33f) return 0.0f;
    volatile float kf = x * 1.4426950408889634f;
    int k = (int)kf;
    if (kf < 0.0f && (float)k != kf) k--;
    volatile float fk = (float)k, t1 = fk * 0.6931381225585938f, t2 = fk * 9.058001005859191e-06f;
    volatile float r = x - t1;
    r = r - t2;
    volatile float p = r * 0.0013888889f;
    p = 0.0083333310f + p; p = r * p;
    p = 0.041666668f + p;  p = r * p;
    p = 0.16666667f + p;   p = r * p;
    p = 0.5f + p;          p = r * p;
    p = 1.0f + p;          p = r * p;
    p = 1.0f + p;
    return p * fref_float((uint32_t)(k + 127) << 23);
}

/* BootAI's fast_silu (model/qwen2.c) */
static inline float fref_silu(float x) {
    if (x > 10.0f) return x;
    if (x < -10.0f) return 0.0f;
    volatile float d = 1.0f + fref_expf(-x);
    return fref_float(fref_div(fref_bits(x), fref_bits(d)));
}
