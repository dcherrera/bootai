/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingot_sha256.c
 * @brief Implementation of SHA-256, from FIPS 180-4 §4.1.2, §4.2.2, §5.1.1 and §6.2. On ARMv8 with the
 *        SHA2 extension the compression runs on the SHA-256 instructions; on x86 with SSSE3 the
 *        message schedule runs four words at a time on SSE (same digest either way; define
 *        INGOT_SHA256_PORTABLE to force the C rounds).
 *
 * @status None
 * @issues None
 * @todo None
 */

#include "ingot_sha256.h"

#include <string.h>

#if defined(__ARM_FEATURE_SHA2) && !defined(INGOT_SHA256_PORTABLE)
#include <arm_neon.h>
#define INGOT_SHA256_ARM 1
#elif defined(__SSSE3__) && !defined(INGOT_SHA256_PORTABLE)
#include <tmmintrin.h>
#define INGOT_SHA256_SSSE3 1
#endif

/* FIPS 180-4 §4.2.2: the first 32 bits of the fractional parts of the cube roots of the
 * first 64 primes. */
static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

#ifndef INGOT_SHA256_ARM
static uint32_t sha256_rotr(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

/** Round t of §6.2.2 with the eight working variables named in place (the caller rotates the
 *  names, so no variable is copied): d += T1, h = T1 + T2. Ch and Maj in their two-operation
 *  forms, g ^ (e & (f ^ g)) and (a & b) | (c & (a | b)): the same bits as §4.1.2. */
#define SHA256_ROUND(a, b, c, d, e, f, g, h, t)                                                   \
    do {                                                                                          \
        uint32_t t1_ = (h) + (sha256_rotr(e, 6) ^ sha256_rotr(e, 11) ^ sha256_rotr(e, 25)) +     \
                       ((g) ^ ((e) & ((f) ^ (g)))) + SHA256_K[t] + w[(t) & 15u];                  \
        uint32_t t2_ = (sha256_rotr(a, 2) ^ sha256_rotr(a, 13) ^ sha256_rotr(a, 22)) +           \
                       (((a) & (b)) | ((c) & ((a) | (b))));                                       \
        (d) += t1_;                                                                               \
        (h) = t1_ + t2_;                                                                          \
    } while (0)

/** W[t] for t >= 16 in a 16-word ring, §6.2.2 step 1. */
#define SHA256_SCHEDULE(t)                                                                        \
    (w[(t) & 15u] += (sha256_rotr(w[((t) - 2u) & 15u], 17) ^ sha256_rotr(w[((t) - 2u) & 15u], 19) ^ \
                      (w[((t) - 2u) & 15u] >> 10)) +                                              \
                     w[((t) - 7u) & 15u] +                                                        \
                     (sha256_rotr(w[((t) - 15u) & 15u], 7) ^ sha256_rotr(w[((t) - 15u) & 15u], 18) ^ \
                      (w[((t) - 15u) & 15u] >> 3)))

/** Eight rounds from t: each round's variables are the previous round's shifted by one name. */
#define SHA256_EIGHT(t)                                                                           \
    do {                                                                                          \
        SHA256_ROUND(a, b, c, d, e, f, g, h, (t));                                                \
        SHA256_ROUND(h, a, b, c, d, e, f, g, (t) + 1u);                                           \
        SHA256_ROUND(g, h, a, b, c, d, e, f, (t) + 2u);                                           \
        SHA256_ROUND(f, g, h, a, b, c, d, e, (t) + 3u);                                           \
        SHA256_ROUND(e, f, g, h, a, b, c, d, (t) + 4u);                                           \
        SHA256_ROUND(d, e, f, g, h, a, b, c, (t) + 5u);                                           \
        SHA256_ROUND(c, d, e, f, g, h, a, b, (t) + 6u);                                           \
        SHA256_ROUND(b, c, d, e, f, g, h, a, (t) + 7u);                                           \
    } while (0)

#ifndef INGOT_SHA256_SSSE3
/** One 64-byte block, §6.2.2: eight rounds a step (a whole cycle of the names), the schedule in a
 *  16-word ring computed just before its round. */
static inline void sha256_compress(uint32_t state[8], const unsigned char block[64])
{
    uint32_t w[16];
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (unsigned t = 0; t < 16u; t++)
        w[t] = ((uint32_t)block[4u * t] << 24) | ((uint32_t)block[4u * t + 1u] << 16) |
               ((uint32_t)block[4u * t + 2u] << 8) | (uint32_t)block[4u * t + 3u];
    SHA256_EIGHT(0u);
    SHA256_EIGHT(8u);
    for (unsigned t = 16; t < 64u; t += 8u) {
        for (unsigned i = 0; i < 8u; i++)
            SHA256_SCHEDULE(t + i);
        SHA256_EIGHT(t);
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

/** `blocks` consecutive 64-byte blocks. */
static void sha256_blocks(uint32_t state[8], const unsigned char *p, size_t blocks)
{
    for (; blocks; blocks--, p += 64)
        sha256_compress(state, p);
}
#else
/** The schedule four words at a time on SSE (SSSE3 for the byte swap and the word shifts): W[t]
 *  for t >= 16 is s1(W[t-2]) + W[t-7] + s0(W[t-15]) + W[t-16], so the first two of each four take
 *  s1 from the previous four and the last two from the first two. W[t] + K[t] goes to wk[]; the
 *  rounds read it (scalar, as above: only the schedule is vectorized). */
#define SHA256_VROTR(x, n) _mm_or_si128(_mm_srli_epi32((x), (n)), _mm_slli_epi32((x), 32 - (n)))

static inline __m128i sha256_vs0(__m128i x)
{
    return _mm_xor_si128(_mm_xor_si128(SHA256_VROTR(x, 7), SHA256_VROTR(x, 18)),
                         _mm_srli_epi32(x, 3));
}

static inline __m128i sha256_vs1(__m128i x)
{
    return _mm_xor_si128(_mm_xor_si128(SHA256_VROTR(x, 17), SHA256_VROTR(x, 19)),
                         _mm_srli_epi32(x, 10));
}

/** W[t .. t+3] from W[t-16 .. t-1] in w0 .. w3. */
static inline __m128i sha256_vnext(__m128i w0, __m128i w1, __m128i w2, __m128i w3)
{
    __m128i zero = _mm_setzero_si128();
    __m128i s = _mm_add_epi32(_mm_add_epi32(w0, sha256_vs0(_mm_alignr_epi8(w1, w0, 4))),
                              _mm_alignr_epi8(w3, w2, 4));
    __m128i lo = sha256_vs1(_mm_shuffle_epi32(w3, 0x0E)); /* s1(W[t-2]), s1(W[t-1]) */
    s = _mm_add_epi32(s, _mm_unpacklo_epi64(lo, zero));
    return _mm_add_epi32(s, sha256_vs1(_mm_unpacklo_epi64(zero, s)));
}

#define SHA256_ROUND_WK(a, b, c, d, e, f, g, h, t)                                                \
    do {                                                                                          \
        uint32_t t1_ = (h) + (sha256_rotr(e, 6) ^ sha256_rotr(e, 11) ^ sha256_rotr(e, 25)) +     \
                       ((g) ^ ((e) & ((f) ^ (g)))) + wk[t];                                      \
        uint32_t t2_ = (sha256_rotr(a, 2) ^ sha256_rotr(a, 13) ^ sha256_rotr(a, 22)) +           \
                       (((a) & (b)) | ((c) & ((a) | (b))));                                       \
        (d) += t1_;                                                                               \
        (h) = t1_ + t2_;                                                                          \
    } while (0)

static inline __m128i sha256_vload(const void *p)
{
    return _mm_loadu_si128((const __m128i *)p);
}

static void sha256_blocks(uint32_t state[8], const unsigned char *p, size_t blocks)
{
    const __m128i bswap = _mm_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3);
    uint32_t wk[64] __attribute__((aligned(16)));

    for (; blocks; blocks--, p += 64) {
        __m128i w[4];

        for (unsigned i = 0; i < 4u; i++) {
            w[i] = _mm_shuffle_epi8(sha256_vload(p + 16u * i), bswap);
            _mm_store_si128((__m128i *)(void *)(wk + 4u * i),
                            _mm_add_epi32(w[i], sha256_vload(SHA256_K + 4u * i)));
        }
        for (unsigned i = 4; i < 16u; i++) {
            __m128i n = sha256_vnext(w[0], w[1], w[2], w[3]);

            w[0] = w[1];
            w[1] = w[2];
            w[2] = w[3];
            w[3] = n;
            _mm_store_si128((__m128i *)(void *)(wk + 4u * i),
                            _mm_add_epi32(n, sha256_vload(SHA256_K + 4u * i)));
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

        for (unsigned t = 0; t < 64u; t += 8u) {
            SHA256_ROUND_WK(a, b, c, d, e, f, g, h, t);
            SHA256_ROUND_WK(h, a, b, c, d, e, f, g, t + 1u);
            SHA256_ROUND_WK(g, h, a, b, c, d, e, f, t + 2u);
            SHA256_ROUND_WK(f, g, h, a, b, c, d, e, t + 3u);
            SHA256_ROUND_WK(e, f, g, h, a, b, c, d, t + 4u);
            SHA256_ROUND_WK(d, e, f, g, h, a, b, c, t + 5u);
            SHA256_ROUND_WK(c, d, e, f, g, h, a, b, t + 6u);
            SHA256_ROUND_WK(b, c, d, e, f, g, h, a, t + 7u);
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
}
#endif
#else
/** `blocks` consecutive 64-byte blocks on the SHA-256 instructions: four rounds a step (SHA256H /
 *  SHA256H2 on the ABCD / EFGH halves), the schedule W[t] for t >= 16 by SHA256SU0 / SHA256SU1. */
static void sha256_blocks(uint32_t state[8], const unsigned char *p, size_t blocks)
{
    uint32x4_t abcd = vld1q_u32(state), efgh = vld1q_u32(state + 4);

    for (; blocks; blocks--, p += 64) {
        uint32x4_t w[4], abcd0 = abcd, efgh0 = efgh;

        for (unsigned i = 0; i < 4u; i++)
            w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16u * i)));
        for (unsigned g = 0; g < 16u; g++) {
            uint32x4_t wk = vaddq_u32(w[g & 3u], vld1q_u32(SHA256_K + 4u * g));
            uint32x4_t prev = abcd;

            abcd = vsha256hq_u32(abcd, efgh, wk);
            efgh = vsha256h2q_u32(efgh, prev, wk);
            if (g < 12u)
                w[g & 3u] = vsha256su1q_u32(vsha256su0q_u32(w[g & 3u], w[(g + 1u) & 3u]),
                                            w[(g + 2u) & 3u], w[(g + 3u) & 3u]);
        }
        abcd = vaddq_u32(abcd, abcd0);
        efgh = vaddq_u32(efgh, efgh0);
    }
    vst1q_u32(state, abcd);
    vst1q_u32(state + 4, efgh);
}
#endif

void ingot_sha256_init(ingot_sha256_ctx *ctx)
{
    /* §5.3.3: the first 32 bits of the fractional parts of the square roots of the first
     * eight primes. */
    static const uint32_t initial[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

    memcpy(ctx->state, initial, sizeof(ctx->state));
    ctx->total_bytes = 0;
    ctx->block_used = 0;
}

void ingot_sha256_update(ingot_sha256_ctx *ctx, const void *data, size_t bytes)
{
    const unsigned char *cursor = (const unsigned char *)data;

    ctx->total_bytes += bytes;
    if (ctx->block_used) {
        size_t take = sizeof(ctx->block) - ctx->block_used;

        if (take > bytes)
            take = bytes;
        memcpy(ctx->block + ctx->block_used, cursor, take);
        ctx->block_used += take;
        cursor += take;
        bytes -= take;
        if (ctx->block_used < sizeof(ctx->block))
            return;
        sha256_blocks(ctx->state, ctx->block, 1);
        ctx->block_used = 0;
    }
    sha256_blocks(ctx->state, cursor, bytes / sizeof(ctx->block));
    cursor += bytes / sizeof(ctx->block) * sizeof(ctx->block);
    bytes %= sizeof(ctx->block);
    memcpy(ctx->block, cursor, bytes);
    ctx->block_used = bytes;
}

void ingot_sha256_final(ingot_sha256_ctx *ctx, unsigned char out[INGOT_SHA256_BYTES])
{
    uint64_t bit_length = ctx->total_bytes * 8u;

    /* §5.1.1: a 1 bit, zeros to 56 mod 64, then the 64-bit big-endian bit length. */
    ctx->block[ctx->block_used++] = 0x80u;
    if (ctx->block_used > 56u) {
        memset(ctx->block + ctx->block_used, 0, sizeof(ctx->block) - ctx->block_used);
        sha256_blocks(ctx->state, ctx->block, 1);
        ctx->block_used = 0;
    }
    memset(ctx->block + ctx->block_used, 0, 56u - ctx->block_used);
    for (unsigned i = 0; i < 8u; i++)
        ctx->block[56u + i] = (unsigned char)(bit_length >> (56u - 8u * i));
    sha256_blocks(ctx->state, ctx->block, 1);

    for (unsigned i = 0; i < 8u; i++) {
        out[4u * i] = (unsigned char)(ctx->state[i] >> 24);
        out[4u * i + 1u] = (unsigned char)(ctx->state[i] >> 16);
        out[4u * i + 2u] = (unsigned char)(ctx->state[i] >> 8);
        out[4u * i + 3u] = (unsigned char)ctx->state[i];
    }
}

void ingot_sha256(const void *data, size_t bytes, unsigned char out[INGOT_SHA256_BYTES])
{
    ingot_sha256_ctx ctx;

    ingot_sha256_init(&ctx);
    ingot_sha256_update(&ctx, data, bytes);
    ingot_sha256_final(&ctx, out);
}

void ingot_sha256_hex(const unsigned char digest[INGOT_SHA256_BYTES], char out[2u * INGOT_SHA256_BYTES + 1u])
{
    static const char digits[] = "0123456789abcdef";

    for (unsigned i = 0; i < INGOT_SHA256_BYTES; i++) {
        out[2u * i] = digits[digest[i] >> 4];
        out[2u * i + 1u] = digits[digest[i] & 0x0fu];
    }
    out[2u * INGOT_SHA256_BYTES] = '\0';
}
