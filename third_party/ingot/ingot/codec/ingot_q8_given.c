/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_q8_given.c
 * @brief  Q8_0 given-base type coder (mode QUANT_GIVEN, ingot_qtype.h): a fine-tune's Q8_0 tensor
 *         coded against the same tensor of its base model.
 *
 * @status Active
 * @issues None
 * @todo   None
 *
 * Per ggml block, in row order:
 * - Flag: 1 = the block equals the base block (copied, nothing more); context = the previous
 *   flag in the row.
 * - Scale: the step from the base block's BF16 amax to this block's (both scales reachable from
 *   a BF16 amax, ingot_q8.h); context = whether the previous differing block of the row kept its
 *   base scale. Otherwise escape symbol 119 and the step of the ordered fp16 pattern from the
 *   base scale's.
 * - Codes: each code's residual against the base code rescaled to this block's scale,
 *   p = round(q_base * d_base / d) in integers (ingot_q8_given_predict), as a step code in
 *   context 4 * (d == d_base) + min(bit length of the previous residual in the block, 3).
 */
#include <string.h>

#include "ingot/codec/ingot_q8.h"
#include "ingot/codec/ingot_qtype.h"
#include "ingot/core/ingot_bf16.h"

enum {
    FLAG_CONTEXTS = 2,
    SCALE_CONTEXTS = 2,
    SCALE_ESCAPE = INGOT_STEP_ALPHABET,
    SCALE_ALPHABET = INGOT_STEP_ALPHABET + 1,
    RESID_CONTEXTS = 8,
    CTX_FLAG = 0,
    CTX_SCALE = CTX_FLAG + FLAG_CONTEXTS,
    CTX_FP16 = CTX_SCALE + SCALE_CONTEXTS,
    CTX_RESID = CTX_FP16 + 1,
    BF16_FINITE = 0x7F80,
    SATURATE_SHIFT = 20, /* 2^20 / 2047 > 127: any nonzero code saturates */
    VANISH_SHIFT = 40,   /* 127 * 2047 / 2^40 < 1/2: every code rounds to 0 */
};

static inline uint16_t load16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* fp16 magnitude as m * 2^e (exponent field E > 0: m = 1024 + mantissa, e = E - 25; E = 0:
 * m = mantissa, e = -24). */
static void f16_parts(uint16_t h, uint64_t *m, int *e) {
    uint32_t E = (h >> 10) & 0x1Fu, mant = h & 0x3FFu;
    *m = E ? 1024u + mant : mant;
    *e = E ? (int)E - 25 : -24;
}

int ingot_q8_given_predict(int qb, uint16_t db, uint16_t dt) {
    if (db == dt || !qb)
        return qb;
    if (((db >> 10) & 0x1Fu) == 0x1Fu || ((dt >> 10) & 0x1Fu) == 0x1Fu)
        return qb; /* inf / NaN scale: no ratio */
    uint64_t mb = 0, mt = 0;
    int eb = 0, et = 0;
    f16_parts(db, &mb, &eb);
    f16_parts(dt, &mt, &et);
    if (!mt)
        return 0;
    int negative = (qb < 0) != (((db ^ dt) >> 15) & 1u);
    uint64_t num = (uint64_t)(qb < 0 ? -qb : qb) * mb, den = mt, q = 0;
    int shift = eb - et;
    if (!num)
        return 0;
    if (shift > SATURATE_SHIFT)
        q = 127;
#ifdef INGOT_Q8_GIVEN_RED /* test build with the rounding broken (truncates): must fail */
    else if (shift >= 0)
        q = (num << shift) / den;
    else if (-shift > VANISH_SHIFT)
        q = 0;
    else
        q = num / (den << -shift);
#else
    else if (shift >= 0)
        q = ((num << shift) * 2 + den) / (2 * den); /* half away from zero */
    else if (-shift > VANISH_SHIFT)
        q = 0;
    else
        q = (num * 2 + (den << -shift)) / (2 * (den << -shift));
#endif
    if (q > 127)
        q = 127;
    return negative ? -(int)q : (int)q;
}

static size_t given_scratch_bytes(uint64_t cols) {
    (void)cols;
    return 1;
}

static int given_model(ingot_fc_model *m, int with_base) {
    if (!with_base)
        return -INGOT_EINVAL;
    int rc = ingot_fc_model_add(m, FLAG_CONTEXTS, 2, NULL);
    if (!rc)
        rc = ingot_fc_model_add(m, SCALE_CONTEXTS, SCALE_ALPHABET, NULL);
    if (!rc)
        rc = ingot_fc_model_add(m, 1, INGOT_STEP_ALPHABET, NULL);
    if (!rc)
        rc = ingot_fc_model_add(m, RESID_CONTEXTS, INGOT_STEP_ALPHABET, NULL);
    return rc;
}

static void fail(ingot_fcoder *c) { c->err = c->err ? c->err : -INGOT_ECORRUPT; }

/* A differing block's scale given the base block's scale db. */
static uint16_t code_scale(ingot_fcoder *c, uint32_t ctx, uint16_t db, uint16_t dt) {
    uint16_t ab = 0, at = 0;
    int base_reach = ingot_q8_amax_of_scale(db, &ab) == 0;
    ingot_step_code sc = {SCALE_ESCAPE, 0, 0};
    if (ingot_fc_encoding(c) && base_reach && ingot_q8_amax_of_scale(dt, &at) == 0)
        sc = ingot_step_encode((int32_t)at - (int32_t)ab);
    uint32_t sym = ingot_fc_sym(c, ctx, sc.symbol);
    if (sym == SCALE_ESCAPE) {
        int32_t ref = ingot_bf16_ordered(db);
        int32_t ord = ref + ingot_fc_step(c, CTX_FP16,
                                          ingot_fc_encoding(c) ? ingot_bf16_ordered(dt) - ref : 0);
        if (ord < -32768 || ord > 32767) {
            fail(c);
            return 0;
        }
        return ingot_bf16_from_ordered(ord); /* same sign-magnitude ordering as BF16 */
    }
    uint32_t raw = ingot_fc_raw(c, ingot_step_raw_bits(sym), sc.raw);
    int32_t a = (int32_t)ab + ingot_step_join(sym, raw);
    if (!base_reach || a < 0 || a >= BF16_FINITE) {
        fail(c);
        return 0;
    }
    return ingot_q8_scale_of_amax((uint16_t)a);
}

static unsigned bit_length(uint32_t v) {
    unsigned n = 0;
    while (v) {
        n++;
        v >>= 1;
    }
    return n;
}

/* The 32 codes of a differing block as residuals against the rescaled base codes. */
static void code_residuals(ingot_fcoder *c, const int8_t *src, const int8_t *base, uint16_t db,
                           uint16_t dt, int8_t *dst) {
    uint32_t ctx0 = CTX_RESID + (db == dt ? 4u : 0u);
    uint32_t prev = 0;
    for (uint32_t k = 0; k < INGOT_Q8_BLOCK; k++) {
        int p = ingot_q8_given_predict(base[k], db, dt);
        int32_t r = ingot_fc_step(c, ctx0 + prev, src ? (int32_t)src[k] - p : 0);
        int v = p + r;
        if (v < -128 || v > 127) {
            fail(c);
            return;
        }
        if (dst)
            dst[k] = (int8_t)v;
        uint32_t len = bit_length((uint32_t)(r < 0 ? -r : r));
        prev = len > 3 ? 3 : len;
    }
}

static void given_code(ingot_fcoder *c, const ingot_qrows *q) {
    uint64_t blocks = q->cols / INGOT_Q8_BLOCK;
    for (uint64_t r = 0; r < q->rows && !c->err; r++) {
        uint32_t prev_flag = 0, prev_kept = 0;
        for (uint64_t b = 0; b < blocks && !c->err; b++) {
            uint64_t at = (r * blocks + b) * INGOT_Q8_BLOCK_BYTES;
            const uint8_t *bb = q->base + at;
            uint32_t same = ingot_fc_encoding(c) && !memcmp(q->src + at, bb, INGOT_Q8_BLOCK_BYTES);
            same = ingot_fc_sym(c, CTX_FLAG + prev_flag, same);
            prev_flag = same;
            if (same) {
                if (q->dst)
                    memcpy(q->dst + at, bb, INGOT_Q8_BLOCK_BYTES);
                continue;
            }
            uint16_t db = load16(bb);
            uint16_t dt = code_scale(c, CTX_SCALE + prev_kept, db,
                                     ingot_fc_encoding(c) ? load16(q->src + at) : 0);
            prev_kept = dt == db;
            if (q->dst) {
                q->dst[at] = (uint8_t)dt;
                q->dst[at + 1] = (uint8_t)(dt >> 8);
            }
            code_residuals(c, ingot_fc_encoding(c) ? (const int8_t *)(q->src + at + 2) : NULL,
                           (const int8_t *)(bb + 2), db, dt,
                           q->dst ? (int8_t *)(q->dst + at + 2) : NULL);
        }
    }
}

static const ingot_qtype Q8_GIVEN_TYPE = {given_scratch_bytes, given_model, given_code};

const ingot_qtype *ingot_q8_given_qtype(void) { return &Q8_GIVEN_TYPE; }
