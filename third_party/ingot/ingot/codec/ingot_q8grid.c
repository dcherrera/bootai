/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_q8grid.c
 * @brief  Q8_0 source-grid type coder (mode QUANT_GRID): the release chain, the per-block fit,
 *         the form probe and the qtype coder (see ingot_q8grid.h).
 *
 * @status Active
 * @issues None
 * @todo   None
 *
 * Per row of a coded block:
 * - Pass 1, every ggml block in order: the on-grid flag (context = the previous flag in the row,
 *   0 at its start). On grid, form NVFP4: S of both groups (one context), then the v of each group
 *   with S != 0 (context = its S); the block is rebuilt. Form MX: E, M, then the 32 codes (context
 *   M). Escaped: the scale as mode 3 codes it (ingot_q8_fields_scale; refs over the escaped
 *   blocks of the coded block).
 * - Pass 2: every escaped block's codes as mode 3 codes them, in the code context of its scale
 *   against the median of the row's scales (all blocks).
 */
#include "ingot_q8grid.h"

#include <float.h>
#include <math.h>
#include <string.h>

#include "ingot/codec/ingot_q8.h"
#include "ingot/codec/ingot_qtype.h"
#include "ingot/core/ingot_bf16.h"

#if !defined(FLT_EVAL_METHOD) || FLT_EVAL_METHOD != 0
#error "the source-grid chain needs binary32 arithmetic evaluated in binary32"
#endif
#ifdef __FAST_MATH__
#error "the source-grid chain needs IEEE arithmetic (no fast math)"
#endif

enum {
    FLAG_CONTEXTS = 2,
    CTX_FLAG = 0,
    CTX_FIELDS = CTX_FLAG + FLAG_CONTEXTS, /* the 12 mode 3 Q8_0 contexts */
    CTX_FORM = CTX_FIELDS + 12,
    /* form NVFP4 */
    CTX_S = CTX_FORM,
    CTX_V = CTX_S + 1, /* + S */
    /* form MX */
    CTX_E = CTX_FORM,
    CTX_M = CTX_E + 1,
    CTX_MX_CODE = CTX_M + 1, /* + M */
    BF16_FINITE = 0x7F80,
    SAMPLE_BLOCKS = 4096,
};

static const float E2M1[8] = {0.0f, 0.5f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f, 6.0f};

static inline uint16_t load16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

float ingot_q8grid_e4m3(uint32_t s) {
    uint32_t e = (s >> 3) & 15u, m = s & 7u;
    return e ? ldexpf(1.0f + (float)m / 8.0f, (int)e - 7) : ldexpf((float)m, -9);
}

float ingot_q8grid_e2m1(uint32_t m) { return E2M1[m & 7u]; }

int ingot_q8grid_lut_build(ingot_q8grid_lut *l, float t) {
    l->t = t;
    if (!(t >= 0.0f) || !isfinite(t) || signbit(t)) {
        memset(l->w, 0, sizeof(l->w));
        return -1;
    }
    for (uint32_t s = 0; s < INGOT_Q8GRID_SCALES; s++) {
        float sc = ingot_q8grid_e4m3(s);
        for (uint32_t m = 0; m < 8; m++) {
            float p = E2M1[m] * sc; /* exact: 2 x 4 significant bits */
            float w = p * t;        /* one binary32 rounding, as the converter */
            l->w[s][m] = ingot_f32_to_bf16(w);
        }
    }
    /* the table rises with s and m; its largest entry bounds every rebuilt weight */
    return l->w[INGOT_Q8GRID_SCALES - 1][7] < BF16_FINITE ? 0 : -1;
}

/* ggml reference: d = amax / 127, id = d ? 1 / d : 0; -1 if id overflows. */
static inline int inverse_scale(uint16_t amax, float *id) {
    float d = ingot_bf16_to_f32(amax) / 127.0f;
    *id = d != 0.0f ? 1.0f / d : 0.0f;
    return isfinite(*id) ? 0 : -1;
}

int ingot_q8grid_rebuild(const ingot_q8grid_lut *l, const uint8_t *s, const uint8_t *v,
                         uint8_t *blk) {
    uint16_t amax = 0;
    for (int g = 0; g < 2; g++) {
        uint32_t mmax = 0;
        for (int j = 0; j < INGOT_Q8GRID_GROUP; j++)
            mmax = (v[16 * g + j] & 7u) > mmax ? (v[16 * g + j] & 7u) : mmax;
        uint16_t a = l->w[s[g]][mmax]; /* entries rise with m */
        amax = a > amax ? a : amax;
    }
    float id = 0.0f;
    if (inverse_scale(amax, &id))
        return -1;
    uint16_t d16 = ingot_q8_scale_of_amax(amax);
    blk[0] = (uint8_t)d16;
    blk[1] = (uint8_t)(d16 >> 8);
    for (int g = 0; g < 2; g++) {
        int8_t code[8]; /* roundf is odd, so -w gives -code: one rounding per magnitude */
        for (uint32_t m = 0; m < 8; m++)
            code[m] = (int8_t)(int)roundf(ingot_bf16_to_f32(l->w[s[g]][m]) * id);
        for (int j = 0; j < INGOT_Q8GRID_GROUP; j++) {
            uint8_t x = v[16 * g + j];
            int c = code[x & 7u];
            blk[2 + 16 * g + j] = (uint8_t)(int8_t)((x & 8u) ? -c : c);
        }
    }
    return 0;
}

static inline int qcode(const ingot_q8grid_lut *l, uint32_t s, uint32_t m, float id) {
    return (int)roundf(ingot_bf16_to_f32(l->w[s][m]) * id);
}

/* One 16-group: S and v for codes q[16] under id. */
static int fit_group(const ingot_q8grid_lut *l, const int8_t *q, float id, uint8_t *s,
                     uint8_t *v) {
    static const uint8_t ORDER[7] = {7, 6, 5, 4, 3, 2, 1};
    int qmax = 0;
    for (int j = 0; j < INGOT_Q8GRID_GROUP; j++) {
        if (q[j] == -128)
            return 0;
        int a = q[j] < 0 ? -q[j] : q[j];
        qmax = a > qmax ? a : qmax;
    }
    if (!qmax) {
        *s = 0;
        memset(v, 0, INGOT_Q8GRID_GROUP);
        return 1;
    }
    for (int k = 0; k < 7; k++) {
        uint32_t m = ORDER[k], lo = 1, hi = INGOT_Q8GRID_SCALES;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (qcode(l, mid, m, id) >= qmax)
                hi = mid;
            else
                lo = mid + 1;
        }
        for (uint32_t sc = lo; sc < INGOT_Q8GRID_SCALES && qcode(l, sc, m, id) == qmax; sc++) {
            int row[8], ok = 1;
            for (uint32_t mm = 0; mm < 8; mm++)
                row[mm] = qcode(l, sc, mm, id);
            for (int j = 0; j < INGOT_Q8GRID_GROUP && ok; j++) {
                int a = q[j] < 0 ? -q[j] : q[j], mm = 0;
                while (mm < 8 && row[mm] != a)
                    mm++;
                if (mm == 8)
                    ok = 0;
                else
                    v[j] = (uint8_t)((q[j] < 0 ? 8 : 0) | mm);
            }
            if (ok) {
                *s = (uint8_t)sc;
                return 1;
            }
        }
    }
    return 0;
}

int ingot_q8grid_fit_block(const ingot_q8grid_lut *l, const uint8_t *blk, uint8_t *s,
                           uint8_t *v) {
    uint16_t d16 = load16(blk), a16 = 0;
    float id = 0.0f;
    if (d16 && (ingot_q8_amax_of_scale(d16, &a16) || !a16 || inverse_scale(a16, &id)))
        return 0;
    const int8_t *q = (const int8_t *)(blk + 2);
    if (!fit_group(l, q, id, &s[0], v) || !fit_group(l, q + 16, id, &s[1], v + 16))
        return 0;
    uint8_t back[INGOT_Q8_BLOCK_BYTES];
    return !ingot_q8grid_rebuild(l, s, v, back) && !memcmp(back, blk, sizeof(back));
}

int ingot_q8grid_mx_amax(const uint8_t *blk, uint16_t *amax) {
    uint16_t d16 = load16(blk);
    return !ingot_q8_amax_of_scale(d16, amax) && !(*amax & 15u) && *amax < BF16_FINITE &&
           ingot_q8_scale_of_amax(*amax) == d16;
}

uint32_t ingot_q8grid_detect(const uint8_t *blocks, uint64_t n) {
    uint64_t stride = n > SAMPLE_BLOCKS ? n / SAMPLE_BLOCKS : 1, groups = 0, few = 0, mx = 0,
             sampled = 0;
    for (uint64_t b = 0; b < n && sampled < SAMPLE_BLOCKS; b += stride, sampled++) {
        const uint8_t *blk = blocks + b * INGOT_Q8_BLOCK_BYTES;
        uint16_t a = 0;
        mx += (uint64_t)ingot_q8grid_mx_amax(blk, &a);
        for (int g = 0; g < 2; g++) {
            uint8_t seen[128] = {0};
            int distinct = 0, nonzero = 0;
            for (int j = 0; j < INGOT_Q8GRID_GROUP; j++) {
                int q = (int8_t)blk[2 + 16 * g + j], m = q < 0 ? -q : q;
                m = m > 127 ? 127 : m;
                nonzero |= m;
                distinct += !seen[m];
                seen[m] = 1;
            }
            if (!nonzero)
                continue;
            groups++;
            few += (uint64_t)(distinct <= 8);
        }
    }
    uint32_t forms = 0;
    if (groups && few * 2 >= groups)
        forms |= 1u << INGOT_Q8GRID_FORM_NVFP4;
    if (sampled && mx * 2 >= sampled)
        forms |= 1u << INGOT_Q8GRID_FORM_MX;
    return forms;
}

/* ---- the type coder ---- */

typedef struct {
    ingot_q8grid_lut lut;
    uint64_t slab; /* slab the table is for (UINT64_MAX: none) */
    uint16_t *d16;
    uint16_t *sorted;
    uint8_t *flag;
} grid_scratch;

static size_t grid_scratch_bytes(uint64_t cols) {
    return sizeof(grid_scratch) + (size_t)(cols / INGOT_Q8_BLOCK) * 5 + 16;
}

static int model_common(ingot_fc_model *m) {
    int rc = ingot_fc_model_add(m, FLAG_CONTEXTS, 2, NULL);
    return rc ? rc : ingot_q8_fields_model(m);
}

static int nvfp4_model(ingot_fc_model *m, int with_base) {
    int rc = with_base ? -INGOT_EINVAL : model_common(m);
    if (!rc)
        rc = ingot_fc_model_add(m, 1, INGOT_Q8GRID_SCALES, NULL);
    return rc ? rc : ingot_fc_model_add(m, INGOT_Q8GRID_SCALES, INGOT_Q8GRID_VALUES, NULL);
}

static int mx_model(ingot_fc_model *m, int with_base) {
    int rc = with_base ? -INGOT_EINVAL : model_common(m);
    if (!rc)
        rc = ingot_fc_model_add(m, 1, 256, NULL);
    if (!rc)
        rc = ingot_fc_model_add(m, 1, 8, NULL);
    return rc ? rc : ingot_fc_model_add(m, 8, 256, NULL);
}

static inline void set_err(ingot_fcoder *c, int err) { c->err = c->err ? c->err : err; }

/* The table of row r's slab. */
static int row_lut(const ingot_qrows *q, uint64_t r, grid_scratch *w) {
    const ingot_qgrid_params *g = q->grid;
    uint64_t slab = (q->row0 + r) / g->slab_rows;
    if (slab >= g->slabs)
        return -INGOT_ECORRUPT;
    if (slab != w->slab) {
        float t = g->t[slab];
#if defined(INGOT_Q8GRID_RED) && INGOT_Q8GRID_RED == 2
        t = q->dst ? t * (1.0f + 1.0f / 128.0f) : t; /* red: T one BF16 step up */
#endif
        if (ingot_q8grid_lut_build(&w->lut, t))
            return -INGOT_ECORRUPT;
        w->slab = slab;
    }
    return 0;
}

/* Form NVFP4, one on-grid block's symbols (s, v: the fit when encoding); decoding rebuilds it. */
static void nvfp4_block(ingot_fcoder *c, const grid_scratch *w, uint8_t *s, uint8_t *v,
                        uint8_t *dst) {
    s[0] = (uint8_t)ingot_fc_sym(c, CTX_S, s[0]);
    s[1] = (uint8_t)ingot_fc_sym(c, CTX_S, s[1]);
    for (int g = 0; g < 2; g++) {
        if (!s[g]) {
            memset(v + 16 * g, 0, INGOT_Q8GRID_GROUP);
            continue;
        }
        uint32_t sym[INGOT_Q8GRID_GROUP];
        for (int j = 0; j < INGOT_Q8GRID_GROUP; j++)
            sym[j] = v[16 * g + j];
        ingot_fc_syms(c, CTX_V + s[g], sym, INGOT_Q8GRID_GROUP);
        for (int j = 0; j < INGOT_Q8GRID_GROUP; j++)
            v[16 * g + j] = (uint8_t)sym[j];
    }
#if defined(INGOT_Q8GRID_RED) && INGOT_Q8GRID_RED == 3
    for (int g = 0; dst && g < 2; g++) /* red: S one step up */
        s[g] = (uint8_t)(s[g] && s[g] < INGOT_Q8GRID_SCALES - 1 ? s[g] + 1 : s[g]);
#endif
    if (dst && !c->err && ingot_q8grid_rebuild(&w->lut, s, v, dst))
        set_err(c, -INGOT_ECORRUPT);
}

/* Form MX, one on-grid block (amax: its BF16 amax when encoding); returns its fp16 scale. */
static uint16_t mx_block(ingot_fcoder *c, uint16_t amax, const uint8_t *src, uint8_t *dst) {
    uint32_t e = ingot_fc_sym(c, CTX_E, (uint32_t)amax >> 7);
    uint32_t m = ingot_fc_sym(c, CTX_M, ((uint32_t)amax >> 4) & 7u);
    uint32_t sym[INGOT_Q8_BLOCK];
    for (int j = 0; j < INGOT_Q8_BLOCK; j++)
        sym[j] = src ? src[2 + j] : 0;
    ingot_fc_syms(c, CTX_MX_CODE + m, sym, INGOT_Q8_BLOCK);
#if defined(INGOT_Q8GRID_RED) && INGOT_Q8GRID_RED == 3
    m = dst ? (m + 1) & 7u : m; /* red: M one step */
#endif
    uint32_t a = e << 7 | m << 4;
    if (a >= BF16_FINITE) {
        set_err(c, -INGOT_ECORRUPT);
        return 0;
    }
    uint16_t d16 = ingot_q8_scale_of_amax((uint16_t)a);
    if (dst) {
        dst[0] = (uint8_t)d16;
        dst[1] = (uint8_t)(d16 >> 8);
        for (int j = 0; j < INGOT_Q8_BLOCK; j++)
            dst[2 + j] = (uint8_t)sym[j];
    }
    return d16;
}

static void grid_code(ingot_fcoder *c, const ingot_qrows *q) {
    const ingot_qgrid_params *g = q->grid;
    uint64_t blocks = q->cols / INGOT_Q8_BLOCK;
    grid_scratch *w = q->scratch;
    w->slab = UINT64_MAX;
    w->d16 = (uint16_t *)(void *)(w + 1);
    w->sorted = w->d16 + blocks;
    w->flag = (uint8_t *)(w->sorted + blocks);
    if (!g || !g->slab_rows || (g->form == INGOT_Q8GRID_FORM_NVFP4 && !g->t)) {
        set_err(c, -INGOT_EINVAL);
        return;
    }
    ingot_q8_fields f;
    ingot_q8_fields_init(&f, CTX_FIELDS);
    const int nvfp4 = g->form == INGOT_Q8GRID_FORM_NVFP4, enc = ingot_fc_encoding(c);
    for (uint64_t r = 0; r < q->rows && !c->err; r++) {
        if (nvfp4) {
            int rc = row_lut(q, r, w);
            if (rc) {
                set_err(c, rc);
                return;
            }
        }
        uint32_t prev = 0;
        for (uint64_t b = 0; b < blocks && !c->err; b++) {
            uint64_t at = (r * blocks + b) * INGOT_Q8_BLOCK_BYTES;
            const uint8_t *src = enc ? q->src + at : NULL;
            uint8_t *dst = q->dst ? q->dst + at : NULL;
            uint8_t s[2] = {0}, v[INGOT_Q8_BLOCK] = {0};
            uint16_t amax = 0;
            uint32_t on = 0;
            if (enc)
                on = nvfp4 ? (uint32_t)ingot_q8grid_fit_block(&w->lut, src, s, v)
                           : (uint32_t)ingot_q8grid_mx_amax(src, &amax);
            on = ingot_fc_sym(c, CTX_FLAG + prev, on);
#if defined(INGOT_Q8GRID_RED) && INGOT_Q8GRID_RED == 1
            on ^= (uint32_t)(dst && b == 0); /* red: the first flag of every row flipped */
#endif
            prev = on;
            w->flag[b] = (uint8_t)on;
            if (!on) {
                w->d16[b] = ingot_q8_fields_scale(c, &f, b == 0, enc ? load16(src) : 0);
                if (dst) {
                    dst[0] = (uint8_t)w->d16[b];
                    dst[1] = (uint8_t)(w->d16[b] >> 8);
                }
            } else if (nvfp4) {
                nvfp4_block(c, w, s, v, dst);
                w->d16[b] = c->err ? 0 : load16(dst ? dst : src);
            } else {
                w->d16[b] = mx_block(c, amax, src, dst);
            }
        }
        if (c->err)
            return;
        uint16_t median = ingot_q8_row_median(w->d16, w->sorted, blocks);
        for (uint64_t b = 0; b < blocks; b++) {
            if (w->flag[b])
                continue;
            uint64_t at = (r * blocks + b) * INGOT_Q8_BLOCK_BYTES;
            ingot_q8_fields_codes(c, &f, w->d16[b], median, enc ? q->src + at : NULL,
                                  q->dst ? q->dst + at : NULL);
        }
    }
}

static const ingot_qtype NVFP4_TYPE = {grid_scratch_bytes, nvfp4_model, grid_code};
static const ingot_qtype MX_TYPE = {grid_scratch_bytes, mx_model, grid_code};

const ingot_qtype *ingot_q8grid_qtype(uint32_t form) {
    return form == INGOT_Q8GRID_FORM_NVFP4 ? &NVFP4_TYPE
           : form == INGOT_Q8GRID_FORM_MX  ? &MX_TYPE
                                           : NULL;
}
