/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_q8grid_search.c
 * @brief  Encoder-side search of the NVFP4 slab scale T (see ingot_q8grid.h). T is stored in the
 *         payload, so nothing here is part of the format.
 *
 * @status Active
 * @issues None
 * @todo   None
 *
 * 1. Anchors: up to 1024 block amaxes (from the fp16 scales) spread over the slab. Each is the
 *    BF16 of v * S * T for some product p = e2m1 * e4m3, so it bounds T to amax / p.
 * 2. For a seed anchor and each product, the T interval is narrowed by every other anchor that
 *    admits one product only; an interval that at most 2% of the anchors reject survives.
 * 3. Survivors are scored on 256 sampled blocks (up to 64 binary32 values each); the ones within
 *    90% of the best score are refined (step 4) on a sub-slab of 8192 blocks, the best of those
 *    on the whole slab. Power-of-two twins of T differ only where a group scale leaves the e4m3
 *    range, which the larger sets settle.
 * 4. Refinement: every block is fitted loosely (a weight within 1/64 code of a rounding edge);
 *    each weight's code then bounds its BF16 and so T, a block's interval is the intersection
 *    over its weights, and the T covered by the most intervals is tested exactly with its
 *    neighbours.
 */
#include "ingot_q8grid.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ingot/codec/ingot_q8.h"
#include "ingot/core/ingot_bf16.h"
#include "ingot/core/ingot_error.h"
#include "ingot/core/ingot_parallel.h"

enum {
    T_ANCHORS = 1024,
    T_SAMPLE = 256,
    T_SEEDS = 8,
    T_MAX_SURV = 64,
    T_MAX_TEST = 64,
    T_SUB = 8192,
    PRODUCTS = 7 * (INGOT_Q8GRID_SCALES - 1),
};

static inline uint16_t load16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* The real interval BF16 round-to-nearest maps to positive a, widened for the binary32 step. */
static void bf16_interval(uint16_t a, double *lo, double *hi) {
    double v = ingot_bf16_to_f32(a), vm = ingot_bf16_to_f32((uint16_t)(a - 1)),
           vp = ingot_bf16_to_f32((uint16_t)(a + 1));
    *lo = (vm + v) / 2 * (1 - ldexp(1, -20));
    *hi = (v + vp) / 2 * (1 + ldexp(1, -20));
}

static uint64_t count_ok(const ingot_q8grid_lut *l, const uint8_t *blocks, size_t n) {
    uint64_t ok = 0;
    uint8_t s[2], v[INGOT_Q8_BLOCK];
    for (size_t b = 0; b < n; b++)
        ok += (uint64_t)ingot_q8grid_fit_block(l, blocks + b * INGOT_Q8_BLOCK_BYTES, s, v);
    return ok;
}

/* Smallest positive finite BF16 b with roundf(b * id) >= q (0x7F80 if none). */
static uint16_t bf16_at_least(int q, float id) {
    uint32_t lo = 1, hi = 0x7F80u;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if ((int)roundf(ingot_bf16_to_f32((uint16_t)mid) * id) >= q)
            hi = mid;
        else
            lo = mid + 1;
    }
    return (uint16_t)lo;
}

/* Loose group fit: a weight matches magnitude m when |x * id - |q|| < 0.5 + 1/64 (x its BF16);
 * the closest match is taken. */
static int loose_group(const ingot_q8grid_lut *l, const int8_t *q, float id, uint8_t *s,
                       uint8_t *v) {
    static const uint8_t ORDER[7] = {7, 6, 5, 4, 3, 2, 1};
    const float tol = 0.5f + 1.0f / 64.0f;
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
            if (ingot_bf16_to_f32(l->w[mid][m]) * id > (float)qmax - tol)
                hi = mid;
            else
                lo = mid + 1;
        }
        for (uint32_t sc = lo; sc < INGOT_Q8GRID_SCALES; sc++) {
            if (ingot_bf16_to_f32(l->w[sc][m]) * id >= (float)qmax + tol)
                break;
            float row[8];
            for (uint32_t mm = 0; mm < 8; mm++)
                row[mm] = ingot_bf16_to_f32(l->w[sc][mm]) * id;
            int ok = 1;
            for (int j = 0; j < INGOT_Q8GRID_GROUP && ok; j++) {
                int a = q[j] < 0 ? -q[j] : q[j], best = -1;
                float bd = tol;
                for (int mm = 0; mm < 8; mm++) {
                    float dd = fabsf(row[mm] - (float)a);
                    if (dd < bd) {
                        bd = dd;
                        best = mm;
                    }
                }
                if (best < 0 || (a && !best))
                    ok = 0;
                else
                    v[j] = (uint8_t)((q[j] < 0 ? 8 : 0) | best);
            }
            if (ok) {
                *s = (uint8_t)sc;
                return 1;
            }
        }
    }
    return 0;
}

typedef struct {
    double x;
    int d;
} tevent;

static int cmp_event(const void *a, const void *b) {
    const tevent *p = a, *q = b;
    if (p->x != q->x)
        return (p->x > q->x) - (p->x < q->x);
    return q->d - p->d; /* opens before closes: closed intervals */
}

/* Block blk's T interval under loose fit at table l; 0 if it gives none. */
static int block_interval(const ingot_q8grid_lut *l, const uint8_t *blk, double *ilo,
                          double *ihi) {
    uint16_t d16 = load16(blk), a16 = 0;
    if (!d16 || ingot_q8_amax_of_scale(d16, &a16) || !a16)
        return 0;
    float id = 1.0f / (ingot_bf16_to_f32(a16) / 127.0f);
    if (!isfinite(id))
        return 0;
    const int8_t *q = (const int8_t *)(blk + 2);
    uint8_t s[2], v[INGOT_Q8_BLOCK];
    if (!loose_group(l, q, id, &s[0], v) || !loose_group(l, q + 16, id, &s[1], v + 16))
        return 0;
    double lo = 0, hi = INFINITY;
    for (int i = 0; i < INGOT_Q8_BLOCK && lo <= hi; i++) {
        uint32_t m = v[i] & 7u, sc = s[i >> 4];
        if (!m || !sc)
            continue;
        int a = q[i] < 0 ? -q[i] : q[i];
        uint16_t bmin, bmax;
        if (a == 127) {
            bmin = bmax = a16;
        } else {
            bmin = bf16_at_least(a, id);
            bmax = (uint16_t)(bf16_at_least(a + 1, id) - 1);
            bmax = bmax > a16 ? a16 : bmax;
        }
        if (bmin > bmax || bmin < 1)
            return 0;
        double p = (double)ingot_q8grid_e2m1(m) * (double)ingot_q8grid_e4m3(sc);
        double blo = ((double)ingot_bf16_to_f32((uint16_t)(bmin - 1)) + ingot_bf16_to_f32(bmin)) / 2;
        double bhi = ((double)ingot_bf16_to_f32(bmax) + ingot_bf16_to_f32((uint16_t)(bmax + 1))) / 2;
        lo = fmax(lo, blo / p);
        hi = fmin(hi, bhi / p);
    }
    if (lo > hi || hi == INFINITY)
        return 0;
    *ilo = lo;
    *ihi = hi;
    return 1;
}

/* Refine t0 on n blocks: *t (t0 if nothing better) and the blocks it rebuilds. */
static int refine_t(const uint8_t *blocks, size_t n, float t0, float *t, uint64_t *ok_out) {
    *t = t0;
    ingot_q8grid_lut *l = malloc(sizeof(*l));
    tevent *ev = malloc(2 * (n ? n : 1) * sizeof(*ev));
    if (!l || !ev) {
        free(l);
        free(ev);
        return -INGOT_ENOMEM;
    }
    uint64_t ok = ingot_q8grid_lut_build(l, t0) ? 0 : count_ok(l, blocks, n);
    size_t ne = 0;
    for (size_t b = 0; b < n; b++) {
        double lo = 0, hi = 0;
        if (block_interval(l, blocks + b * INGOT_Q8_BLOCK_BYTES, &lo, &hi)) {
            ev[ne++] = (tevent){lo, +1};
            ev[ne++] = (tevent){hi, -1};
        }
    }
    qsort(ev, ne, sizeof(*ev), cmp_event);
    int64_t cov = 0, best = 0;
    double seg_lo = 0, seg_hi = 0;
    for (size_t i = 0; i < ne; i++) {
        cov += ev[i].d;
        if (ev[i].d > 0 && cov > best && i + 1 < ne) {
            best = cov;
            seg_lo = ev[i].x;
            seg_hi = ev[i + 1].x;
        }
    }
    free(ev);
    if (best > 0) {
        float c = (float)((seg_lo + seg_hi) / 2);
        for (int k = 0; k <= 6 && ok < n; k = k > 0 ? -k : -k + 1) {
            float x = c;
            for (int j = 0; j < (k < 0 ? -k : k); j++)
                x = nextafterf(x, k < 0 ? 0.0f : INFINITY);
            uint64_t got = ingot_q8grid_lut_build(l, x) ? 0 : count_ok(l, blocks, n);
            if (got > ok) {
                ok = got;
                *t = x;
            }
        }
    }
    free(l);
    *ok_out = ok;
    return 0;
}

/* The products v * S, distinct, ascending, built once. */
static double PROD[PRODUCTS];
static size_t PROD_COUNT;
static pthread_once_t PROD_ONCE = PTHREAD_ONCE_INIT;

static void build_products(void) {
    double *prod = PROD;
    size_t np = 0;
    for (uint32_t s = 1; s < INGOT_Q8GRID_SCALES; s++)
        for (uint32_t m = 1; m < 8; m++)
            prod[np++] = (double)ingot_q8grid_e2m1(m) * (double)ingot_q8grid_e4m3(s);
    qsort(prod, np, sizeof(double), cmp_double);
    size_t u = 0;
    for (size_t i = 0; i < np; i++)
        if (!u || prod[i] != prod[u - 1])
            prod[u++] = prod[i];
    PROD_COUNT = u;
}

/* Steps 1-2: surviving T intervals. */
static uint32_t survivors(const uint8_t *blocks, size_t n, double *slo, double *shi) {
    pthread_once(&PROD_ONCE, build_products);
    const double *prod = PROD;
    size_t np = PROD_COUNT;
    double alo[T_ANCHORS], ahi[T_ANCHORS];
    size_t na = 0, stride = n / T_ANCHORS ? n / T_ANCHORS : 1;
    for (size_t b = 0; b < n && na < T_ANCHORS; b += stride) {
        uint16_t a16 = 0, d16 = load16(blocks + b * INGOT_Q8_BLOCK_BYTES);
        if (d16 && !ingot_q8_amax_of_scale(d16, &a16) && a16 && a16 < 0x7F80u) {
            bf16_interval(a16, &alo[na], &ahi[na]);
            na++;
        }
    }
    if (na < 16)
        return 0;
    size_t max_miss = na / 50;
    uint32_t ns = 0;
    for (size_t seed = 0; seed < T_SEEDS && !ns; seed++) {
        for (size_t pi = 0; pi < np; pi++) {
            double ilo = alo[seed] / prod[pi], ihi = ahi[seed] / prod[pi];
            size_t miss = 0;
            for (size_t i = 0; i < na && miss <= max_miss; i++) {
                if (i == seed)
                    continue;
                double rlo = alo[i] / ihi, rhi = ahi[i] / ilo, nlo = 0, nhi = 0;
                size_t a = 0, b = np;
                while (a < b) {
                    size_t mid = (a + b) / 2;
                    if (prod[mid] < rlo)
                        a = mid + 1;
                    else
                        b = mid;
                }
                int hits = 0;
                for (size_t k = a; k < np && prod[k] <= rhi; k++) {
                    double xlo = fmax(ilo, alo[i] / prod[k]), xhi = fmin(ihi, ahi[i] / prod[k]);
                    if (xlo <= xhi) {
                        hits++;
                        nlo = xlo;
                        nhi = xhi;
                    }
                }
                if (!hits)
                    miss++;
                else if (hits == 1) {
                    ilo = nlo;
                    ihi = nhi;
                }
            }
            if (miss <= max_miss && ns < T_MAX_SURV) {
                slo[ns] = ilo;
                shi[ns] = ihi;
                ns++;
            }
        }
    }
    return ns;
}

int ingot_q8grid_find_t(const uint8_t *blocks, size_t n, float *t) {
    *t = 0.0f;
    double slo[T_MAX_SURV], shi[T_MAX_SURV];
    uint32_t ns = survivors(blocks, n, slo, shi);
    if (!ns)
        return -1;
    size_t sstride = n / T_SAMPLE ? n / T_SAMPLE : 1;
    ingot_q8grid_lut *l = malloc(sizeof(*l));
    if (!l)
        return -1;
    uint8_t s2[2], v32[INGOT_Q8_BLOCK];
    float st[T_MAX_SURV];
    uint32_t sh[T_MAX_SURV], top = 0;
    for (uint32_t k = 0; k < ns; k++) {
        float flo = (float)slo[k], fhi = (float)shi[k];
        uint32_t blo = 0, bhi = 0;
        memcpy(&blo, &flo, 4);
        memcpy(&bhi, &fhi, 4);
        uint32_t step = (bhi - blo) / T_MAX_TEST + 1;
        sh[k] = 0;
        st[k] = flo;
        for (uint32_t bits = blo; bits <= bhi; bits += step) {
            float x = 0.0f;
            memcpy(&x, &bits, 4);
            if (ingot_q8grid_lut_build(l, x))
                continue;
            uint32_t hit = 0, cnt = 0;
            for (size_t b = 0; b < n && cnt < T_SAMPLE; b += sstride, cnt++)
                hit += (uint32_t)ingot_q8grid_fit_block(l, blocks + b * INGOT_Q8_BLOCK_BYTES,
                                                        s2, v32);
            if (hit > sh[k]) {
                sh[k] = hit;
                st[k] = x;
            }
        }
        top = sh[k] > top ? sh[k] : top;
    }
    free(l);
    size_t nsub = n < T_SUB ? n : T_SUB, sub_stride = n / nsub;
    uint8_t *sub = malloc(nsub * INGOT_Q8_BLOCK_BYTES);
    if (!sub)
        return -1;
    for (size_t i = 0; i < nsub; i++)
        memcpy(sub + i * INGOT_Q8_BLOCK_BYTES, blocks + i * sub_stride * INGOT_Q8_BLOCK_BYTES,
               INGOT_Q8_BLOCK_BYTES);
    uint64_t best_ok = 0;
    float best_t = 0.0f;
    for (uint32_t k = 0; k < ns; k++) {
        if (!sh[k] || sh[k] * 10 < top * 9)
            continue;
        float rt = 0.0f;
        uint64_t ok = 0;
        if (refine_t(sub, nsub, st[k], &rt, &ok)) {
            free(sub);
            return -1;
        }
        if (ok > best_ok) {
            best_ok = ok;
            best_t = rt;
        }
    }
    free(sub);
    if (!best_ok)
        return -1;
    uint64_t ok = 0;
    if (refine_t(blocks, n, best_t, t, &ok))
        return -1;
    return 0;
}

typedef struct {
    const uint8_t *blocks;
    uint64_t slab_blocks;
    float *t;
} search_job;

static int search_slab(void *ctx, size_t e) {
    const search_job *j = ctx;
    float t = 0.0f;
    if (ingot_q8grid_find_t(j->blocks + (uint64_t)e * j->slab_blocks * INGOT_Q8_BLOCK_BYTES,
                            (size_t)j->slab_blocks, &t))
        t = 0.0f; /* no T: the slab's nonzero blocks escape */
    j->t[e] = t;
    return 0;
}

int ingot_q8grid_search(const uint8_t *blocks, uint64_t slabs, uint64_t slab_blocks,
                        int threads, float *t) {
    if (!blocks || !t || !slab_blocks)
        return -INGOT_EINVAL;
    search_job job = {blocks, slab_blocks, t};
    return ingot_parallel_for((size_t)slabs, threads, search_slab, &job);
}
