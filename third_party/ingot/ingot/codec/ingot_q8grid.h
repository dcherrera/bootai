/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_q8grid.h
 * @brief  Q8_0 from a low-bit source (mode QUANT_GRID, format version 7): a Q8_0 tensor that
 *         llama.cpp's converter made from a model released in NVFP4 or MXFP8 is a function of
 *         the release's low-bit values, so each block is coded as those values (exact).
 *
 * Form NVFP4 (blocks of 16 e2m1 values with an e4m3 group scale, one f32 scale T per slab, e.g.
 * per expert): a Q8_0 block is two 16-weight groups, each an e4m3 code S (0..126; 0 = an all-zero
 * group) and 16 values v = sign << 3 | e2m1 index (magnitudes 0, .5, 1, 1.5, 2, 3, 4, 6). The block
 * is rebuilt by the converter's chain in IEEE binary32, round to nearest even at each step:
 *   w = bf16(f32(e2m1(v) * e4m3(S)) * T), then ggml's reference Q8_0: amax = max |w|,
 *   d = amax / 127, id = d ? 1 / d : 0, code = roundf(w * id); the stored fp16 scale is
 *   fp16(d) (ingot_q8_scale_of_amax), so it is not coded.
 * Form MX (values e4m3 x 2^k per 32 weights): a block's BF16 amax has 3 mantissa bits, and its
 * codes depend only on the e4m3 values. Coded: the amax exponent E, its mantissa M, then the 32
 * codes under one table per M.
 *
 * The decoder depends on binary32 arithmetic evaluated in binary32 (FLT_EVAL_METHOD 0, no fast
 * math); every step is a single correctly rounded operation, so any IEEE 754 machine agrees.
 *
 * @status Active
 * @issues None
 * @todo   None
 */
#ifndef FOUNDRY_INGOT_Q8GRID_H
#define FOUNDRY_INGOT_Q8GRID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    INGOT_Q8GRID_FORM_NVFP4 = 1,
    INGOT_Q8GRID_FORM_MX = 2,
    INGOT_Q8GRID_SCALES = 127, /* e4m3 codes 0..126 (127 = NaN is never a scale) */
    INGOT_Q8GRID_VALUES = 16,  /* sign << 3 | e2m1 magnitude index */
    INGOT_Q8GRID_GROUP = 16,
};

/** bf16 magnitude of f32(e2m1[m] * e4m3[s]) * T for every scale code s and magnitude m. */
typedef struct {
    float t;
    uint16_t w[INGOT_Q8GRID_SCALES][8];
} ingot_q8grid_lut;

/**
 * e4m3fn value of code s (0..126); e2m1 magnitude of index m (0..7).
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
float ingot_q8grid_e4m3(uint32_t s);
float ingot_q8grid_e2m1(uint32_t m);

/**
 * Build the table for T.
 *
 * @return 0, or -1 if T is negative, not finite, or makes a table entry overflow BF16 (a decoder
 *         refuses such a T)
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_q8grid_lut_build(ingot_q8grid_lut *l, float t);

/**
 * Rebuild one 34-byte Q8_0 block from s[2] and v[32] by the chain above.
 *
 * @return 0, or -1 if the chain has no defined result (a nonzero amax whose 1 / d overflows)
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_q8grid_rebuild(const ingot_q8grid_lut *l, const uint8_t *s, const uint8_t *v,
                         uint8_t *blk);

/**
 * Find (S, v) for one block so that ingot_q8grid_rebuild gives it back byte for byte. An all-zero
 * group takes S = 0; otherwise the group's largest |code| is matched by magnitude 6, 4, 3, 2, 1.5,
 * 1, .5 in that order, S ascending, and each weight takes the smallest matching magnitude.
 *
 * @return 1 and s, v; 0 if the block is not on this grid (escaped)
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_q8grid_fit_block(const ingot_q8grid_lut *l, const uint8_t *blk, uint8_t *s,
                           uint8_t *v);

/**
 * Form MX: the BF16 amax of a block whose scale is one with 3 mantissa bits (low 4 bits zero),
 * below the BF16 infinities.
 *
 * @return 1 and *amax, else 0
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_q8grid_mx_amax(const uint8_t *blk, uint16_t *amax);

/**
 * Forms worth trying on a Q8_0 tensor (bit 1 << form), from a sample of up to 4096 blocks: NVFP4
 * when at least half of the sampled nonzero 16-weight groups use at most 8 distinct |code| values;
 * MX when at least half of the sampled blocks have a 3-mantissa-bit amax. A plain Q8_0 tensor
 * passes neither (16 Gaussian codes almost never fall on 8 magnitudes).
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
uint32_t ingot_q8grid_detect(const uint8_t *blocks, uint64_t n);

/**
 * Search T for one slab of n blocks (encoder only; T is stored, so the search is not part of the
 * format). Block amaxes give candidate T intervals; the survivors are scored on a sample, refined
 * on a sub-slab, and the best is refined on the whole slab.
 *
 * @return 0 and *t, or -1 if no T rebuilds any sampled block (or out of memory)
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_q8grid_find_t(const uint8_t *blocks, size_t n, float *t);

/**
 * T of every slab (slabs x slab_blocks blocks), slabs in parallel; a slab with no T gets 0 (its
 * nonzero blocks are escaped).
 *
 * @return 0 or -INGOT_ENOMEM
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_q8grid_search(const uint8_t *blocks, uint64_t slabs, uint64_t slab_blocks,
                        int threads, float *t);

#ifdef __cplusplus
}
#endif

#endif /* FOUNDRY_INGOT_Q8GRID_H */
