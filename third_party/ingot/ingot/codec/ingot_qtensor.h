/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_qtensor.h
 * @brief  Quantized-tensor payloads (modes QUANT, QUANT_DELTA, BLOCK_DELTA, QUANT_GIVEN,
 *         QUANT_GRID): a GGUF tensor of ggml blocks coded by its type coder (ingot_qtype.h),
 *         optionally against the same tensor of a base model. Plan + encode on the writer side; a block decoder on the reader
 *         side (random access and streaming).
 *
 * @status Active
 * @issues None
 * @todo   None
 *
 * A tensor is rows x cols weights (cols = the contiguous dimension, a multiple of the ggml block
 * size). Coded blocks hold whole rows, about 2^18 weights each (at least one row), and are
 * independent. Payload prefix (after the version 2 frame, little-endian):
 *   u32 ggml_type, u32 flags (bit 0: base, bit 1: row access), u64 rows, u64 cols,
 *   u64 rows_per_block, u64 block_count, u32 context_count, u32 group_rows (0 without row
 *   access), [mode QUANT_GRID: u32 form, u32 0, u64 slab_rows, u64 slabs, form NVFP4: f32 T per
 *   slab, pad to 8], context_count rANS tables, pad to 8.
 *
 * Row access (mode QUANT): a coded block's rows are coded in groups of group_rows, each group its
 * own one-lane stream with raw bits inline (ingot_fc_begin_encode_row), so one row decodes from
 * its group alone. The block keeps the standard framing: lane states all 2^16, raw = the groups'
 * word offsets (u32), words = the groups' streams in order (FORMAT.md, mode 3).
 */
#ifndef FOUNDRY_INGOT_QTENSOR_H
#define FOUNDRY_INGOT_QTENSOR_H

#include <stddef.h>
#include <stdint.h>

#include "ingot/codec/ingot_block.h"
#include "ingot/container/ingot_format.h"
#include "ingot/core/ingot_hash.h"
#include "ingot/core/ingot_input.h"
#include "ingot/core/ingot_rans.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { INGOT_QTENSOR_MAX_GROUP_ROWS = 256 };

/**
 * 1 if modes QUANT / QUANT_DELTA have a coder for this dtype (Q8_0, Q3_K..Q6_K), else 0.
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_qtensor_supports(ingot_dtype dtype);

/**
 * 1 if mode `mode` can code a tensor of this dtype and row length, else 0.
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_qtensor_fits(ingot_mode mode, ingot_dtype dtype, uint64_t cols);

/** Histograms and tables for one tensor. Opaque. */
typedef struct ingot_qtensor_plan ingot_qtensor_plan;

/**
 * Count every field and build the tables.
 *
 * @param mode     INGOT_MODE_QUANT, _QUANT_DELTA or _BLOCK_DELTA
 * @param dtype    Tensor dtype
 * @param data     rows x row bytes of the tensor; must outlive the plan
 * @param base     Same layout, the base tensor (delta modes), else NULL; must outlive the plan
 * @param rows     Row count
 * @param cols     Weights per row
 * @param threads  Worker threads
 * @param out      Out: plan, freed with ingot_qtensor_plan_free
 * @return         0, -INGOT_EINVAL (mode does not fit), -INGOT_ENOMEM
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_plan_create(ingot_mode mode, ingot_dtype dtype, const uint8_t *data,
                              const uint8_t *base, uint64_t rows, uint64_t cols, int threads,
                              ingot_qtensor_plan **out);

/**
 * Plan mode QUANT_GRID (Q8_0 from a low-bit source, ingot_q8grid.h) of form INGOT_Q8GRID_FORM_*:
 * the tensor is `slabs` slabs of slab_rows rows (a 3-D tensor's leading dimension); form NVFP4
 * searches each slab's scale T first (ingot_q8grid_search, slabs in parallel). Blocks the form
 * does not rebuild are escaped (mode 3 fields), so any Q8_0 tensor codes exactly; whether it is
 * smaller than mode QUANT is for the caller to compare.
 *
 * @return 0, -INGOT_EINVAL (not Q8_0, or the shape does not fit), -INGOT_ENOMEM
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_plan_create_grid(ingot_dtype dtype, const uint8_t *data, uint64_t slabs,
                                   uint64_t slab_rows, uint64_t cols, uint32_t form, int threads,
                                   ingot_qtensor_plan **out);

/**
 * Payload size (after the frame) within a few bytes per block; bytes before the block area;
 * block count.
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
uint64_t ingot_qtensor_plan_bytes(const ingot_qtensor_plan *plan);
uint64_t ingot_qtensor_plan_prefix_bytes(const ingot_qtensor_plan *plan);
size_t ingot_qtensor_plan_blocks(const ingot_qtensor_plan *plan);

/**
 * Write the payload (prefix + block area) to the sink (8-aligned position).
 * @return 0 or the first error
 *
 * Thread-safe: no (one sink)   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_encode(const ingot_qtensor_plan *plan, int threads, ingot_sink *sink);

/**
 * Free (NULL is a no-op).
 *
 * Thread-safe: no   Reentrant: yes   Signal-safe: no
 */
void ingot_qtensor_plan_free(ingot_qtensor_plan *plan);

/**
 * 1 if mode QUANT with row access in groups of group_rows can code this dtype and row length
 * (group_rows 1..INGOT_QTENSOR_MAX_GROUP_ROWS dividing the rows per coded block), else 0.
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
int ingot_qtensor_row_fits(ingot_dtype dtype, uint64_t cols, uint32_t group_rows);

/**
 * Row access histograms, for a count pass over a stream: the cell count, and counting rows
 * [0, rows) of data into counts (accumulates; data starts at a group).
 *
 * @return 0 or -INGOT_EINVAL / -INGOT_ENOMEM
 *
 * Thread-safe: yes (caller-owned counts)   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_row_cells(ingot_dtype dtype, uint64_t cols, uint32_t group_rows,
                            size_t *cells);
int ingot_qtensor_row_count(ingot_dtype dtype, const uint8_t *data, uint64_t rows, uint64_t cols,
                            uint32_t group_rows, uint64_t *counts);

/**
 * Plan a row access payload (mode QUANT). Tables from counts (a full count of the tensor, e.g.
 * from ingot_qtensor_row_count; data may then be NULL), else counted from data.
 *
 * @return 0, -INGOT_EINVAL (shape does not fit), -INGOT_ENOMEM
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_plan_create_rows(ingot_dtype dtype, const uint8_t *data, uint64_t rows,
                                   uint64_t cols, uint32_t group_rows, const uint64_t *counts,
                                   int threads, ingot_qtensor_plan **out);

/**
 * ingot_qtensor_encode with the tensor's bytes read from `in` in order, a batch of coded blocks
 * at a time (memory: one batch); hash (optional) is fed every byte read.
 *
 * @return 0 or the first error
 *
 * Thread-safe: no (one sink, one input)   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_encode_input(ingot_qtensor_plan *plan, int threads, ingot_input *in,
                               ingot_hash64_state *hash, ingot_sink *sink);

/** Block decoder for one payload. Opaque. */
typedef struct ingot_qtensor_decoder ingot_qtensor_decoder;

/**
 * Parse the prefix and check it against the directory's mode, dtype and shape.
 *
 * @param prefix_bytes  Out: where the block area starts, relative to prefix
 * @return              0, -INGOT_EFORMAT or -INGOT_ENOMEM
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_decoder_open(ingot_mode mode, ingot_dtype dtype, uint64_t rows, uint64_t cols,
                               const uint8_t *prefix, uint64_t avail,
                               ingot_qtensor_decoder **out, uint64_t *prefix_bytes);

/**
 * Block count, and the byte range [lo, hi) of block b within the tensor.
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
size_t ingot_qtensor_decoder_blocks(const ingot_qtensor_decoder *d);
void ingot_qtensor_decoder_range(const ingot_qtensor_decoder *d, size_t b, uint64_t *lo,
                                 uint64_t *hi);

/**
 * Decode block b; base (delta modes) and out cover the block's byte range.
 *
 * @return 0, -INGOT_ECORRUPT or -INGOT_ENOMEM
 *
 * Thread-safe: yes (distinct out buffers)   Reentrant: yes   Signal-safe: no
 */
int ingot_qtensor_decoder_block(const ingot_qtensor_decoder *d, size_t b,
                                const ingot_block_view *v, const uint8_t *base, uint8_t *out);

/**
 * Close (NULL is a no-op).
 *
 * Thread-safe: no   Reentrant: yes   Signal-safe: no
 */
void ingot_qtensor_decoder_close(ingot_qtensor_decoder *d);

/** Random access to the rows of a row access payload. Opaque. */
typedef struct ingot_qrow_reader ingot_qrow_reader;

/**
 * Open a row access payload (mode QUANT): `payload` is the prefix and block area (after the
 * version 2 frame), `size` bytes, checked against dtype and shape.
 *
 * @return 0, -INGOT_EFORMAT (not row access, or malformed) or -INGOT_ENOMEM
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: no
 */
int ingot_qrow_reader_open(ingot_dtype dtype, uint64_t rows, uint64_t cols,
                           const uint8_t *payload, uint64_t size, ingot_qrow_reader **out);

/**
 * Layout for a device decoder: rows per group and per coded block, where the block area starts
 * (relative to payload; ingot_qrow_reader_area: its address and block count), the context count
 * and each context's table.
 *
 * Thread-safe: yes   Reentrant: yes   Signal-safe: yes
 */
uint32_t ingot_qrow_reader_group_rows(const ingot_qrow_reader *r);
uint64_t ingot_qrow_reader_rows_per_block(const ingot_qrow_reader *r);
uint64_t ingot_qrow_reader_area_offset(const ingot_qrow_reader *r);
const uint8_t *ingot_qrow_reader_area(const ingot_qrow_reader *r, uint64_t *blocks);
uint32_t ingot_qrow_reader_contexts(const ingot_qrow_reader *r);
const ingot_rans_table *ingot_qrow_reader_table(const ingot_qrow_reader *r, uint32_t ctx);

/**
 * Decode row `row` (its group) into out (the row's ggml bytes).
 *
 * @return 0, -INGOT_EINVAL, -INGOT_ECORRUPT or -INGOT_ENOMEM
 *
 * Thread-safe: yes (distinct out buffers)   Reentrant: yes   Signal-safe: no
 */
int ingot_qrow_reader_row(const ingot_qrow_reader *r, uint64_t row, uint8_t *out);

/**
 * Close (NULL is a no-op).
 *
 * Thread-safe: no   Reentrant: yes   Signal-safe: no
 */
void ingot_qrow_reader_close(ingot_qrow_reader *r);

#ifdef __cplusplus
}
#endif

#endif /* FOUNDRY_INGOT_QTENSOR_H */
