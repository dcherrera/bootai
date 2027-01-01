/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_q8.h
 * @brief  Q8_0 scale provenance: the fp16 scale ggml stores is fp16(f32(amax / 127)) of a BF16
 *         amax, so a scale is coded as that amax. Exposed for tests; the Q8_0 type coder itself
 *         is ingot_q8_qtype() (ingot_qtype.h).
 *
 * Q8_0 block: fp16 d, int8 codes[32] (34 bytes); ggml quantizes from BF16 with d = amax / 127
 * (f32) and codes = round(w / d).
 *
 * @status Active
 * @issues None
 * @todo   None
 */
#ifndef FOUNDRY_INGOT_Q8_H
#define FOUNDRY_INGOT_Q8_H

#include <stdint.h>

#include "ingot/codec/ingot_fcoder.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { INGOT_Q8_BLOCK = 32, INGOT_Q8_BLOCK_BYTES = 34 };

/**
 * fp16 bits of fp16(f32(amax / 127)) for a non-negative finite BF16 amax, computed in integers
 * (exact under any floating-point flags; both roundings to nearest even).
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
uint16_t ingot_q8_scale_of_amax(uint16_t amax_bf16);

/**
 * A BF16 amax with ingot_q8_scale_of_amax(amax) == d16.
 *
 * @return 0 and *amax, or -1 if d16 has no such amax (not quantized from BF16)
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_q8_amax_of_scale(uint16_t d16, uint16_t *amax);

/**
 * Given-base prediction (mode QUANT_GIVEN): base code qb at base scale db rescaled to scale dt,
 * round(qb * db / dt) half away from zero, clamped to [-127, 127], exactly in integers (fp16
 * scales as m * 2^e). qb if db == dt or either scale is inf / NaN; 0 if dt is zero.
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_q8_given_predict(int qb, uint16_t db, uint16_t dt);

/**
 * Mode 3 Q8_0 fields (scale, then position + sign + codes), shared with the source-grid coder
 * (ingot_q8grid.c), whose escaped blocks are coded exactly as mode 3 codes a block. Contexts, from
 * `first`: 2 scale, 1 fp16 step, 1 position, 8 codes (ingot_q8_fields_model declares them). The
 * refs follow every block whose scale goes through ingot_q8_fields_scale; init sets them to 0.
 */
typedef struct {
    uint32_t ctx_scale, ctx_fp16, ctx_pos, ctx_code;
    int32_t ref_amax; /* BF16 amax of the previous coded block (reachable ones) */
    int32_t ref_fp16; /* ordered fp16 scale of the previous coded block */
} ingot_q8_fields;

/**
 * Context ids from `first`, refs 0; declare the 12 contexts (alphabets as mode 3).
 *
 * Thread-safe: yes (caller-owned state)   Reentrant: yes   Signal-safe: yes
 */
void ingot_q8_fields_init(ingot_q8_fields *f, uint32_t first);
int ingot_q8_fields_model(ingot_fc_model *m);

/**
 * Code a block's fp16 scale d16 (ignored when decoding); returns it. first_in_row selects scale
 * context 0, else 1.
 *
 * Thread-safe: yes (caller-owned state)   Reentrant: yes   Signal-safe: yes
 */
uint16_t ingot_q8_fields_scale(ingot_fcoder *c, ingot_q8_fields *f, int first_in_row,
                               uint16_t d16);

/**
 * Code a block's codes in the code context of d16 against the row median (src_block: the 34
 * bytes when encoding, else NULL; dst_block: written when decoding, else NULL).
 *
 * Thread-safe: yes (caller-owned state)   Reentrant: yes   Signal-safe: yes
 */
void ingot_q8_fields_codes(ingot_fcoder *c, const ingot_q8_fields *f, uint16_t d16,
                           uint16_t median, const uint8_t *src_block, uint8_t *dst_block);

/**
 * The (n/2)-th smallest of n scales (sorted: n scratch entries).
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
uint16_t ingot_q8_row_median(const uint16_t *d16, uint16_t *sorted, uint64_t n);

/**
 * Device image of a Q8_0 row access payload's tables (a device decoder's lookups; the device
 * code that reads it mirrors this layout). Per context c (12, in mode 3 order: 2 scale, fp16
 * step, position, 8 codes): u8 coarse[1024] (the symbol whose interval holds slot 64k), then
 * u32 start[257] (start[s] for s <= the alphabet, 65536 after; freq = start[s+1] - start[s]).
 * Then u16 scale_of[0x7F80] (fp16 scale of each BF16 amax, ingot_q8_scale_of_amax).
 */
enum {
    INGOT_Q8_ROW_CONTEXTS = 12,
    INGOT_Q8_ROW_COARSE = 1024,
    INGOT_Q8_ROW_STARTS = 257,
    INGOT_Q8_ROW_CTX_BYTES = INGOT_Q8_ROW_COARSE + 4 * INGOT_Q8_ROW_STARTS,
    INGOT_Q8_ROW_TABLE_BYTES = INGOT_Q8_ROW_CONTEXTS * INGOT_Q8_ROW_CTX_BYTES,
    INGOT_Q8_ROW_SCALES = 0x7F80,
    INGOT_Q8_ROW_IMAGE_BYTES = INGOT_Q8_ROW_TABLE_BYTES + 2 * INGOT_Q8_ROW_SCALES,
};

struct ingot_qrow_reader;

/**
 * Fill out (INGOT_Q8_ROW_IMAGE_BYTES) from an opened Q8_0 row access payload.
 *
 * @return 0 or -INGOT_EINVAL (not Q8_0 row access: wrong context count)
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_q8_row_image(const struct ingot_qrow_reader *r, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif /* FOUNDRY_INGOT_Q8_H */
