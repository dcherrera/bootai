/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_qtensor.c
 * @brief  Quantized-tensor payload driver (see header).
 *
 * @status Active
 * @issues None
 * @todo   None
 */
#include "ingot_qtensor.h"

#include <stdlib.h>
#include <string.h>

#include "ingot/codec/ingot_q8.h"
#include "ingot/codec/ingot_q8grid.h"
#include "ingot/codec/ingot_qtype.h"
#include "ingot/core/ingot_error.h"
#include "ingot/core/ingot_ggml.h"
#include "ingot/core/ingot_parallel.h"

enum {
    HEADER_BYTES = 48,
    TARGET_WEIGHTS = 1 << INGOT_BLOCK_LOG2,
    FLAG_BASE = 1,
    FLAG_ROW_ACCESS = 2,
    UNIT_WEIGHTS = 32, /* block delta: flag units of at least this many weights */
    GRID_HEADER_BYTES = 24, /* mode QUANT_GRID: u32 form, u32 0, u64 slab_rows, u64 slabs */
};

/* Everything both sides derive from (mode, dtype, cols, group rows). */
typedef struct {
    const ingot_qtype *type;
    uint32_t ggml_type;
    uint32_t block_weights; /* coder unit geometry */
    uint32_t block_bytes;
    int with_base;
    uint32_t group_rows;    /* row access: rows per one-lane group, else 0 */
    uint64_t rows;
    uint64_t cols;
    uint64_t row_bytes;
    uint64_t rows_per_block;
    size_t block_count;
    ingot_qgrid_params grid; /* mode QUANT_GRID (grid.t owned by the plan or decoder) */
    ingot_fc_model model;
} qtensor_shape;

static const ingot_qtype *quant_type(uint32_t ggml_type) {
    if (ggml_type == INGOT_GGML_Q8_0)
        return ingot_q8_qtype();
    return ingot_kquant_qtype(ggml_type);
}

int ingot_qtensor_supports(ingot_dtype dtype) {
    uint32_t type = 0;
    return ingot_dtype_ggml_type(dtype, &type) == 0 && quant_type(type) != NULL;
}

/* Coder unit: the ggml block, or for block delta a run of small blocks of >= 32 weights. */
static int shape_unit(ingot_mode mode, uint32_t type, uint64_t cols, qtensor_shape *s) {
    uint32_t bw = 0, bb = 0;
    if (ingot_ggml_geometry(type, &bw, &bb) || !cols || cols % bw)
        return -INGOT_EINVAL;
    s->block_weights = bw;
    s->block_bytes = bb;
    if (mode == INGOT_MODE_BLOCK_DELTA) {
        s->type = ingot_blockdelta_qtype();
        if (bw < UNIT_WEIGHTS && UNIT_WEIGHTS % bw == 0 && cols % UNIT_WEIGHTS == 0) {
            s->block_bytes = bb * (UNIT_WEIGHTS / bw);
            s->block_weights = UNIT_WEIGHTS;
        }
        return 0;
    }
    if (mode == INGOT_MODE_QUANT_GIVEN) {
        s->type = type == INGOT_GGML_Q8_0 ? ingot_q8_given_qtype() : NULL;
        return s->type ? 0 : -INGOT_EINVAL;
    }
    if (mode == INGOT_MODE_QUANT_GRID) {
        s->type = type == INGOT_GGML_Q8_0 ? ingot_q8grid_qtype(s->grid.form) : NULL;
        return s->type ? 0 : -INGOT_EINVAL;
    }
    if (mode != INGOT_MODE_QUANT && mode != INGOT_MODE_QUANT_DELTA)
        return -INGOT_EINVAL;
    s->type = quant_type(type);
    return s->type ? 0 : -INGOT_EINVAL;
}

/* grid: mode QUANT_GRID's parameters (slabs * slab_rows = rows), else NULL. */
static int shape_init(ingot_mode mode, ingot_dtype dtype, uint64_t rows, uint64_t cols,
                      uint32_t group_rows, const ingot_qgrid_params *grid, qtensor_shape *s) {
    *s = (qtensor_shape){0};
    if (ingot_dtype_ggml_type(dtype, &s->ggml_type) || !rows)
        return -INGOT_EINVAL;
    if ((mode == INGOT_MODE_QUANT_GRID) != (grid != NULL))
        return -INGOT_EINVAL;
    if (grid && (!grid->slab_rows || rows % grid->slab_rows || rows / grid->slab_rows != grid->slabs))
        return -INGOT_EINVAL;
    s->grid = grid ? *grid : (ingot_qgrid_params){0};
    int rc = shape_unit(mode, s->ggml_type, cols, s);
    if (rc)
        return rc;
    s->with_base = mode != INGOT_MODE_QUANT && mode != INGOT_MODE_QUANT_GRID;
    s->rows = rows;
    s->cols = cols;
    s->row_bytes = cols / s->block_weights * s->block_bytes;
    s->rows_per_block = cols >= TARGET_WEIGHTS ? 1 : TARGET_WEIGHTS / cols;
    s->block_count = (size_t)((rows + s->rows_per_block - 1) / s->rows_per_block);
    s->group_rows = group_rows;
    if (group_rows && (mode != INGOT_MODE_QUANT || group_rows > INGOT_QTENSOR_MAX_GROUP_ROWS ||
                       s->rows_per_block % group_rows))
        return -INGOT_EINVAL;
    return s->type->model(&s->model, s->with_base);
}

int ingot_qtensor_fits(ingot_mode mode, ingot_dtype dtype, uint64_t cols) {
    qtensor_shape s;
    const ingot_qgrid_params one = {INGOT_Q8GRID_FORM_MX, 1, 1, NULL};
    return shape_init(mode, dtype, 1, cols, 0, mode == INGOT_MODE_QUANT_GRID ? &one : NULL,
                      &s) == 0;
}

int ingot_qtensor_row_fits(ingot_dtype dtype, uint64_t cols, uint32_t group_rows) {
    qtensor_shape s;
    return group_rows && shape_init(INGOT_MODE_QUANT, dtype, 1, cols, group_rows, NULL, &s) == 0;
}

static void block_rows(const qtensor_shape *s, size_t b, uint64_t *r0, uint64_t *r1) {
    *r0 = (uint64_t)b * s->rows_per_block;
    *r1 = *r0 + s->rows_per_block < s->rows ? *r0 + s->rows_per_block : s->rows;
}

static ingot_qrows rows_of(const qtensor_shape *s, size_t b, void *scratch) {
    uint64_t r0 = 0, r1 = 0;
    block_rows(s, b, &r0, &r1);
    return (ingot_qrows){.rows = r1 - r0, .cols = s->cols, .block_weights = s->block_weights,
                         .block_bytes = s->block_bytes, .scratch = scratch, .row0 = r0,
                         .grid = s->grid.form ? &s->grid : NULL};
}

/* Row access: the groups of a block, and group g's rows as a qrows (src/dst unset). */
static size_t block_groups(const qtensor_shape *s, size_t b) {
    uint64_t r0 = 0, r1 = 0;
    block_rows(s, b, &r0, &r1);
    return (size_t)((r1 - r0 + s->group_rows - 1) / s->group_rows);
}

static ingot_qrows group_of(const qtensor_shape *s, size_t b, size_t g, void *scratch) {
    ingot_qrows q = rows_of(s, b, scratch);
    uint64_t first = (uint64_t)g * s->group_rows;
    q.rows = q.rows - first < s->group_rows ? q.rows - first : s->group_rows;
    q.row0 += first;
    return q;
}

/* Count rows [0, rows) of data (row0: the first one's index in the tensor), starting at a coded
 * block (or, row access, a group). */
static int count_rows(const qtensor_shape *s, const uint8_t *data, const uint8_t *base,
                      uint64_t row0, uint64_t rows, uint64_t *counts, uint64_t *raw_bits) {
    void *scratch = malloc(s->type->scratch_bytes(s->cols));
    if (!scratch)
        return -INGOT_ENOMEM;
    ingot_fcoder c;
    if (s->group_rows)
        ingot_fc_begin_count_row(&c, &s->model, counts);
    else
        ingot_fc_begin_count(&c, &s->model, counts);
    uint64_t step = s->group_rows ? s->group_rows : s->rows_per_block;
    for (uint64_t r = 0; r < rows && !c.err; r += step) {
        ingot_qrows q = {.rows = rows - r < step ? rows - r : step, .cols = s->cols,
                         .block_weights = s->block_weights, .block_bytes = s->block_bytes,
                         .scratch = scratch, .src = data + r * s->row_bytes,
                         .base = base ? base + r * s->row_bytes : NULL, .row0 = row0 + r,
                         .grid = s->grid.form ? &s->grid : NULL};
        s->type->code(&c, &q);
    }
    free(scratch);
    *raw_bits += c.raw_bits;
    return c.err;
}

struct ingot_qtensor_plan {
    qtensor_shape shape;
    const uint8_t *data;
    const uint8_t *base;
    ingot_fc_tables *tables;
    double coded_bits;
    uint64_t raw_bits;
    /* encode from an input: the rows of the current batch of blocks */
    ingot_input *in;
    ingot_hash64_state *hash;
    uint8_t *window;
    size_t window_bytes;
    size_t window_first;
};

typedef struct {
    const ingot_qtensor_plan *plan;
    size_t chunks;
    uint64_t *counts;   /* chunks x cells */
    uint64_t *raw_bits; /* per chunk */
} count_job;

static int count_chunk(void *ctx, size_t k) {
    count_job *job = ctx;
    const qtensor_shape *s = &job->plan->shape;
    size_t first = k * s->block_count / job->chunks, end = (k + 1) * s->block_count / job->chunks;
    if (first >= end)
        return 0;
    uint64_t r0 = (uint64_t)first * s->rows_per_block, r1 = 0, unused = 0;
    block_rows(s, end - 1, &unused, &r1);
    uint64_t at = r0 * s->row_bytes;
    return count_rows(s, job->plan->data + at, job->plan->base ? job->plan->base + at : NULL,
                      r0, r1 - r0, job->counts + k * s->model.cell[s->model.contexts],
                      &job->raw_bits[k]);
}

static int plan_count(ingot_qtensor_plan *p, int threads) {
    const qtensor_shape *s = &p->shape;
    size_t cells = s->model.cell[s->model.contexts];
    size_t chunks = (size_t)(threads > 1 ? threads : 1);
    chunks = chunks < s->block_count ? chunks : s->block_count;
    count_job job = {p, chunks, calloc(chunks * cells, sizeof(uint64_t)),
                     calloc(chunks, sizeof(uint64_t))};
    int rc = (job.counts && job.raw_bits) ? 0 : -INGOT_ENOMEM;
    if (!rc)
        rc = ingot_parallel_for(chunks, threads, count_chunk, &job);
    for (size_t k = 1; !rc && k < chunks; k++)
        for (size_t i = 0; i < cells; i++)
            job.counts[i] += job.counts[k * cells + i];
    for (size_t k = 0; !rc && k < chunks; k++)
        p->raw_bits += job.raw_bits[k];
    if (!rc)
        rc = ingot_fc_tables_build(&s->model, job.counts, &p->tables, &p->coded_bits);
    free(job.counts);
    free(job.raw_bits);
    return rc;
}

int ingot_qtensor_plan_create(ingot_mode mode, ingot_dtype dtype, const uint8_t *data,
                              const uint8_t *base, uint64_t rows, uint64_t cols, int threads,
                              ingot_qtensor_plan **out) {
    if (!data || !out || (mode != INGOT_MODE_QUANT && !base) || mode == INGOT_MODE_QUANT_GRID)
        return -INGOT_EINVAL;
    ingot_qtensor_plan *p = calloc(1, sizeof(*p));
    if (!p)
        return -INGOT_ENOMEM;
    p->data = data;
    p->base = mode == INGOT_MODE_QUANT ? NULL : base;
    int rc = shape_init(mode, dtype, rows, cols, 0, NULL, &p->shape);
    if (!rc)
        rc = plan_count(p, threads);
    if (rc) {
        ingot_qtensor_plan_free(p);
        return rc;
    }
    *out = p;
    return 0;
}

int ingot_qtensor_plan_create_grid(ingot_dtype dtype, const uint8_t *data, uint64_t slabs,
                                   uint64_t slab_rows, uint64_t cols, uint32_t form, int threads,
                                   ingot_qtensor_plan **out) {
    if (!data || !out || !slabs || !slab_rows)
        return -INGOT_EINVAL;
    ingot_qgrid_params g = {form, slab_rows, slabs, NULL};
    float *t = NULL;
    if (form == INGOT_Q8GRID_FORM_NVFP4 && !(t = malloc((size_t)slabs * sizeof(*t))))
        return -INGOT_ENOMEM;
    ingot_qtensor_plan *p = calloc(1, sizeof(*p));
    int rc = p ? 0 : -INGOT_ENOMEM;
    if (!rc)
        rc = shape_init(INGOT_MODE_QUANT_GRID, dtype, slabs * slab_rows, cols, 0, &g, &p->shape);
    if (!rc) {
        p->data = data;
        p->shape.grid.t = t; /* owned by the plan */
        t = NULL;
    }
    if (!rc && form == INGOT_Q8GRID_FORM_NVFP4)
        rc = ingot_q8grid_search(data, slabs, slab_rows * (cols / INGOT_Q8_BLOCK), threads,
                                 (float *)(void *)p->shape.grid.t);
    if (!rc)
        rc = plan_count(p, threads);
    free(t);
    if (rc) {
        ingot_qtensor_plan_free(p);
        return rc;
    }
    *out = p;
    return 0;
}

int ingot_qtensor_row_cells(ingot_dtype dtype, uint64_t cols, uint32_t group_rows,
                            size_t *cells) {
    qtensor_shape s;
    int rc = cells && group_rows
                 ? shape_init(INGOT_MODE_QUANT, dtype, 1, cols, group_rows, NULL, &s)
                 : -INGOT_EINVAL;
    if (!rc)
        *cells = s.model.cell[s.model.contexts];
    return rc;
}

int ingot_qtensor_row_count(ingot_dtype dtype, const uint8_t *data, uint64_t rows, uint64_t cols,
                            uint32_t group_rows, uint64_t *counts) {
    qtensor_shape s;
    uint64_t raw = 0;
    int rc = data && counts && group_rows
                 ? shape_init(INGOT_MODE_QUANT, dtype, rows, cols, group_rows, NULL, &s)
                 : -INGOT_EINVAL;
    return rc ? rc : count_rows(&s, data, NULL, 0, rows, counts, &raw);
}

int ingot_qtensor_plan_create_rows(ingot_dtype dtype, const uint8_t *data, uint64_t rows,
                                   uint64_t cols, uint32_t group_rows, const uint64_t *counts,
                                   int threads, ingot_qtensor_plan **out) {
    if (!out || !group_rows || (!data && !counts))
        return -INGOT_EINVAL;
    ingot_qtensor_plan *p = calloc(1, sizeof(*p));
    if (!p)
        return -INGOT_ENOMEM;
    p->data = data;
    int rc = shape_init(INGOT_MODE_QUANT, dtype, rows, cols, group_rows, NULL, &p->shape);
    if (!rc && counts)
        rc = ingot_fc_tables_build(&p->shape.model, counts, &p->tables, &p->coded_bits);
    else if (!rc)
        rc = plan_count(p, threads);
    if (rc) {
        ingot_qtensor_plan_free(p);
        return rc;
    }
    *out = p;
    return 0;
}

/* Mode QUANT_GRID's parameter block after the header (form, slabs, the T of each), padded to 8;
 * 0 for other modes. */
static uint64_t grid_bytes(const qtensor_shape *s) {
    if (!s->grid.form)
        return 0;
    uint64_t t = s->grid.form == INGOT_Q8GRID_FORM_NVFP4 ? 4 * s->grid.slabs : 0;
    return (GRID_HEADER_BYTES + t + 7) & ~(uint64_t)7;
}

uint64_t ingot_qtensor_plan_prefix_bytes(const ingot_qtensor_plan *p) {
    return (HEADER_BYTES + grid_bytes(&p->shape) + ingot_fc_tables_size(p->tables) + 7) &
           ~(uint64_t)7;
}

size_t ingot_qtensor_plan_blocks(const ingot_qtensor_plan *p) { return p->shape.block_count; }

uint64_t ingot_qtensor_plan_bytes(const ingot_qtensor_plan *p) {
    const qtensor_shape *s = &p->shape;
    uint64_t framing = (uint64_t)s->block_count * (INGOT_BLOCK_HEADER_BYTES + 8 + 8) + 8;
    if (s->group_rows) /* per group: a u32 offset and the two state words */
        framing += (s->rows + s->group_rows - 1) / s->group_rows * 8;
    return ingot_qtensor_plan_prefix_bytes(p) + framing + (p->raw_bits + 7) / 8 +
           (uint64_t)(p->coded_bits / 8.0);
}

/* Block b of the plan's tensor: in memory, or the batch window (encode from an input). */
static const uint8_t *block_src(const ingot_qtensor_plan *p, size_t b) {
    const qtensor_shape *s = &p->shape;
    if (p->in)
        return p->window + (uint64_t)(b - p->window_first) * s->rows_per_block * s->row_bytes;
    return p->data + (uint64_t)b * s->rows_per_block * s->row_bytes;
}

/* Row access: every group a one-lane stream; raw = the groups' word offsets (u32). */
static int encode_block_rows(const ingot_qtensor_plan *p, size_t b, ingot_block_buf *out) {
    const qtensor_shape *s = &p->shape;
    size_t groups = block_groups(s, b), total = 0;
    uint16_t **gw = calloc(groups, sizeof(*gw)), *words = NULL;
    size_t *gn = calloc(groups, sizeof(*gn));
    uint8_t *raw = malloc(4 * groups);
    void *scratch = malloc(s->type->scratch_bytes(s->cols));
    int rc = gw && gn && raw && scratch ? 0 : -INGOT_ENOMEM;
    const uint8_t *src = block_src(p, b);
    for (size_t g = 0; !rc && g < groups; g++) {
        ingot_qrows q = group_of(s, b, g, scratch);
        q.src = src + (uint64_t)g * s->group_rows * s->row_bytes;
        ingot_fcoder c;
        ingot_fc_begin_encode_row(&c, p->tables);
        s->type->code(&c, &q);
        rc = ingot_fc_finish_encode_row(&c, &gw[g], &gn[g]);
        if (!rc && total + gn[g] > UINT32_MAX)
            rc = -INGOT_EINVAL;
        if (!rc)
            ingot_store_u32(raw + 4 * g, (uint32_t)total);
        total += rc ? 0 : gn[g];
    }
    if (!rc && !(words = malloc((total ? total : 1) * sizeof(*words))))
        rc = -INGOT_ENOMEM;
    for (size_t g = 0, at = 0; !rc && g < groups; at += gn[g], g++)
        memcpy(words + at, gw[g], gn[g] * sizeof(*words));
    uint32_t states[INGOT_RANS_LANES];
    for (int l = 0; l < INGOT_RANS_LANES; l++)
        states[l] = INGOT_RANS_LOW;
    if (!rc)
        rc = ingot_block_serialize(states, raw, 4 * groups, words, total, out);
    for (size_t g = 0; gw && g < groups; g++)
        free(gw[g]);
    free(gw);
    free(gn);
    free(raw);
    free(words);
    free(scratch);
    return rc;
}

static int encode_block(void *ctx, size_t b, ingot_block_buf *out) {
    const ingot_qtensor_plan *p = ctx;
    const qtensor_shape *s = &p->shape;
    if (s->group_rows)
        return encode_block_rows(p, b, out);
    void *scratch = malloc(s->type->scratch_bytes(s->cols));
    if (!scratch)
        return -INGOT_ENOMEM;
    ingot_qrows q = rows_of(s, b, scratch);
    uint64_t at = (uint64_t)b * s->rows_per_block * s->row_bytes;
    q.src = block_src(p, b);
    q.base = p->base ? p->base + at : NULL;
    ingot_fcoder c;
    ingot_fc_begin_encode(&c, p->tables);
    s->type->code(&c, &q);
    free(scratch);
    return ingot_fc_finish_encode(&c, out);
}

static int write_prefix(const ingot_qtensor_plan *p, ingot_sink *sink) {
    const qtensor_shape *s = &p->shape;
    uint64_t prefix = ingot_qtensor_plan_prefix_bytes(p);
    uint8_t *buf = calloc(1, (size_t)prefix);
    if (!buf)
        return -INGOT_ENOMEM;
    ingot_store_u32(buf, s->ggml_type);
    ingot_store_u32(buf + 4,
                    (s->with_base ? FLAG_BASE : 0) | (s->group_rows ? FLAG_ROW_ACCESS : 0));
    ingot_store_u64(buf + 8, s->rows);
    ingot_store_u64(buf + 16, s->cols);
    ingot_store_u64(buf + 24, s->rows_per_block);
    ingot_store_u64(buf + 32, s->block_count);
    ingot_store_u32(buf + 40, s->model.contexts);
    ingot_store_u32(buf + 44, s->group_rows);
    if (s->grid.form) {
        uint8_t *g = buf + HEADER_BYTES;
        ingot_store_u32(g, s->grid.form);
        ingot_store_u64(g + 8, s->grid.slab_rows);
        ingot_store_u64(g + 16, s->grid.slabs);
        for (uint64_t e = 0; s->grid.t && e < s->grid.slabs; e++) {
            uint32_t bits = 0;
            memcpy(&bits, &s->grid.t[e], 4);
            ingot_store_u32(g + GRID_HEADER_BYTES + 4 * e, bits);
        }
    }
    ingot_fc_tables_write(p->tables, buf + HEADER_BYTES + grid_bytes(s));
    int rc = ingot_sink_write(sink, buf, (size_t)prefix);
    free(buf);
    return rc;
}

int ingot_qtensor_encode(const ingot_qtensor_plan *p, int threads, ingot_sink *sink) {
    if (!p || !p->data || !sink || sink->pos % 8)
        return -INGOT_EINVAL;
    int rc = write_prefix(p, sink);
    if (!rc)
        rc = ingot_block_area_write(sink, p->shape.block_count, threads, encode_block, (void *)p);
    return rc;
}

/* Read blocks [first, first + count) of the tensor from the plan's input into the window. */
static int feed_window(void *ctx, size_t first, size_t count) {
    ingot_qtensor_plan *p = ctx;
    const qtensor_shape *s = &p->shape;
    uint64_t r0 = (uint64_t)first * s->rows_per_block, r1 = 0, unused = 0;
    block_rows(s, first + count - 1, &unused, &r1);
    size_t bytes = (size_t)((r1 - r0) * s->row_bytes);
    if (bytes > p->window_bytes) {
        uint8_t *w = realloc(p->window, bytes);
        if (!w)
            return -INGOT_ENOMEM;
        p->window = w;
        p->window_bytes = bytes;
    }
    p->window_first = first;
    int rc = ingot_input_read(p->in, p->window, bytes);
    if (!rc && p->hash)
        ingot_hash64_update(p->hash, p->window, bytes);
    return rc;
}

int ingot_qtensor_encode_input(ingot_qtensor_plan *p, int threads, ingot_input *in,
                               ingot_hash64_state *hash, ingot_sink *sink) {
    if (!p || !in || !sink || sink->pos % 8)
        return -INGOT_EINVAL;
    p->in = in;
    p->hash = hash;
    int rc = write_prefix(p, sink);
    if (!rc)
        rc = ingot_block_area_write_fed(sink, p->shape.block_count, threads, feed_window,
                                        encode_block, p);
    free(p->window);
    p->window = NULL;
    p->window_bytes = 0;
    p->in = NULL;
    p->hash = NULL;
    return rc;
}

void ingot_qtensor_plan_free(ingot_qtensor_plan *p) {
    if (!p)
        return;
    free((void *)p->shape.grid.t);
    ingot_fc_tables_free(p->tables);
    free(p->window);
    free(p);
}

struct ingot_qtensor_decoder {
    qtensor_shape shape;
    ingot_fc_tables *tables;
};

/* Mode QUANT_GRID's parameter block (after the 48-byte header): a known form, slabs that tile
 * the rows, and (form NVFP4) a T per slab that builds a finite table. */
static int read_grid(const uint8_t *prefix, uint64_t avail, uint64_t rows,
                     ingot_qgrid_params *g, float **t_out) {
    *t_out = NULL;
    if (avail < HEADER_BYTES + GRID_HEADER_BYTES)
        return -INGOT_EFORMAT;
    const uint8_t *p = prefix + HEADER_BYTES;
    g->form = ingot_load_u32(p);
    g->slab_rows = ingot_load_u64(p + 8);
    g->slabs = ingot_load_u64(p + 16);
    if ((g->form != INGOT_Q8GRID_FORM_NVFP4 && g->form != INGOT_Q8GRID_FORM_MX) ||
        ingot_load_u32(p + 4) || !g->slab_rows || g->slab_rows > rows || rows % g->slab_rows ||
        rows / g->slab_rows != g->slabs)
        return -INGOT_EFORMAT;
    if (g->form != INGOT_Q8GRID_FORM_NVFP4)
        return 0;
    if (g->slabs > (avail - HEADER_BYTES - GRID_HEADER_BYTES) / 4)
        return -INGOT_EFORMAT;
    float *t = malloc((size_t)g->slabs * sizeof(*t));
    ingot_q8grid_lut *l = malloc(sizeof(*l));
    int rc = t && l ? 0 : -INGOT_ENOMEM;
    for (uint64_t e = 0; !rc && e < g->slabs; e++) {
        uint32_t bits = ingot_load_u32(p + GRID_HEADER_BYTES + 4 * e);
        memcpy(&t[e], &bits, 4);
        rc = ingot_q8grid_lut_build(l, t[e]) ? -INGOT_EFORMAT : 0;
    }
    free(l);
    if (rc) {
        free(t);
        return rc;
    }
    g->t = t;
    *t_out = t;
    return 0;
}

int ingot_qtensor_decoder_open(ingot_mode mode, ingot_dtype dtype, uint64_t rows, uint64_t cols,
                               const uint8_t *prefix, uint64_t avail,
                               ingot_qtensor_decoder **out, uint64_t *prefix_bytes) {
    if (!prefix || !out || !prefix_bytes || avail < HEADER_BYTES)
        return -INGOT_EFORMAT;
    ingot_qtensor_decoder *d = calloc(1, sizeof(*d));
    if (!d)
        return -INGOT_ENOMEM;
    qtensor_shape *s = &d->shape;
    uint32_t flags = ingot_load_u32(prefix + 4);
    uint32_t group_rows = flags & FLAG_ROW_ACCESS ? ingot_load_u32(prefix + 44) : 0;
    int rc = (flags & FLAG_ROW_ACCESS) && !group_rows ? -INGOT_EFORMAT : 0;
    ingot_qgrid_params grid = {0};
    float *grid_t = NULL;
    if (!rc && mode == INGOT_MODE_QUANT_GRID)
        rc = read_grid(prefix, avail, rows, &grid, &grid_t);
    if (!rc && shape_init(mode, dtype, rows, cols, group_rows,
                          mode == INGOT_MODE_QUANT_GRID ? &grid : NULL, s))
        rc = -INGOT_EFORMAT;
    if (!rc) {
        s->grid.t = grid_t; /* owned by the decoder from here */
    } else {
        free(grid_t);
        s->grid.t = NULL; /* shape_init may have copied it before failing */
    }
    uint32_t want = (s->with_base ? (uint32_t)FLAG_BASE : 0u) |
                    (group_rows ? (uint32_t)FLAG_ROW_ACCESS : 0u);
    if (!rc && (ingot_load_u32(prefix) != s->ggml_type || flags != want ||
                ingot_load_u64(prefix + 8) != rows || ingot_load_u64(prefix + 16) != cols ||
                ingot_load_u64(prefix + 24) != s->rows_per_block ||
                ingot_load_u64(prefix + 32) != s->block_count ||
                ingot_load_u32(prefix + 40) != s->model.contexts ||
                ingot_load_u32(prefix + 44) != group_rows))
        rc = -INGOT_EFORMAT;
    uint64_t used = 0, tables_at = HEADER_BYTES + grid_bytes(s);
    if (!rc && tables_at > avail)
        rc = -INGOT_EFORMAT;
    if (!rc)
        rc = ingot_fc_tables_read(&s->model, prefix + tables_at, avail - tables_at, &d->tables,
                                  &used);
    uint64_t at = (tables_at + used + 7) & ~(uint64_t)7;
    if (!rc && at > avail)
        rc = -INGOT_EFORMAT;
    if (rc) {
        ingot_qtensor_decoder_close(d);
        return rc;
    }
    *prefix_bytes = at;
    *out = d;
    return 0;
}

size_t ingot_qtensor_decoder_blocks(const ingot_qtensor_decoder *d) {
    return d->shape.block_count;
}

void ingot_qtensor_decoder_range(const ingot_qtensor_decoder *d, size_t b, uint64_t *lo,
                                 uint64_t *hi) {
    uint64_t r0 = 0, r1 = 0;
    block_rows(&d->shape, b, &r0, &r1);
    *lo = r0 * d->shape.row_bytes;
    *hi = r1 * d->shape.row_bytes;
}

/* Row access: words [*lo, *hi) of group g of a block view (offsets ascending from 0, the
 * last group ending at the block's last word, every lane state 2^16). */
static int group_words(const qtensor_shape *s, size_t b, const ingot_block_view *v, size_t g,
                       size_t *lo, size_t *hi) {
    size_t groups = block_groups(s, b);
    if (v->raw_bytes != 4 * groups || g >= groups || ingot_load_u32(v->raw) != 0)
        return -INGOT_ECORRUPT;
    for (int l = 0; l < INGOT_RANS_LANES; l++)
        if (v->states[l] != INGOT_RANS_LOW)
            return -INGOT_ECORRUPT;
    *lo = ingot_load_u32(v->raw + 4 * g);
    *hi = g + 1 < groups ? ingot_load_u32(v->raw + 4 * (g + 1)) : v->word_count;
    return *lo <= *hi && *hi <= v->word_count ? 0 : -INGOT_ECORRUPT;
}

/* Decode group g of block b into dst (its rows). */
static int decode_group(const qtensor_shape *s, const ingot_fc_tables *t, size_t b,
                        const ingot_block_view *v, size_t g, void *scratch, uint8_t *dst) {
    size_t lo = 0, hi = 0;
    int rc = group_words(s, b, v, g, &lo, &hi);
    if (rc)
        return rc;
    ingot_qrows q = group_of(s, b, g, scratch);
    q.dst = dst;
    ingot_fcoder c;
    ingot_fc_begin_decode_row(&c, t, v->words + lo, hi - lo);
    s->type->code(&c, &q);
    return ingot_fc_finish_decode_row(&c);
}

int ingot_qtensor_decoder_block(const ingot_qtensor_decoder *d, size_t b,
                                const ingot_block_view *v, const uint8_t *base, uint8_t *out) {
    const qtensor_shape *s = &d->shape;
    if (s->with_base && !base)
        return -INGOT_EBASE;
    void *scratch = malloc(s->type->scratch_bytes(s->cols));
    if (!scratch)
        return -INGOT_ENOMEM;
    int rc = 0;
    if (s->group_rows) {
        size_t groups = block_groups(s, b);
        for (size_t g = 0; !rc && g < groups; g++)
            rc = decode_group(s, d->tables, b, v, g, scratch,
                              out + (uint64_t)g * s->group_rows * s->row_bytes);
        free(scratch);
        return rc;
    }
    ingot_qrows q = rows_of(s, b, scratch);
    q.dst = out;
    q.base = s->with_base ? base : NULL;
    ingot_fcoder c;
    ingot_fc_begin_decode(&c, d->tables, v);
    s->type->code(&c, &q);
    free(scratch);
    return ingot_fc_finish_decode(&c);
}

void ingot_qtensor_decoder_close(ingot_qtensor_decoder *d) {
    if (!d)
        return;
    free((void *)d->shape.grid.t);
    ingot_fc_tables_free(d->tables);
    free(d);
}

struct ingot_qrow_reader {
    ingot_qtensor_decoder *dec;
    ingot_block_area area;
    uint64_t area_offset;
};

int ingot_qrow_reader_open(ingot_dtype dtype, uint64_t rows, uint64_t cols,
                           const uint8_t *payload, uint64_t size, ingot_qrow_reader **out) {
    if (!payload || !out)
        return -INGOT_EINVAL;
    ingot_qrow_reader *r = calloc(1, sizeof(*r));
    if (!r)
        return -INGOT_ENOMEM;
    int rc = ingot_qtensor_decoder_open(INGOT_MODE_QUANT, dtype, rows, cols, payload, size,
                                        &r->dec, &r->area_offset);
    if (!rc && !r->dec->shape.group_rows)
        rc = -INGOT_EFORMAT;
    if (!rc)
        rc = ingot_block_area_open(payload + r->area_offset, size - r->area_offset,
                                   r->dec->shape.block_count, &r->area);
    if (rc) {
        ingot_qrow_reader_close(r);
        return rc;
    }
    *out = r;
    return 0;
}

uint32_t ingot_qrow_reader_group_rows(const ingot_qrow_reader *r) {
    return r->dec->shape.group_rows;
}

uint64_t ingot_qrow_reader_rows_per_block(const ingot_qrow_reader *r) {
    return r->dec->shape.rows_per_block;
}

uint64_t ingot_qrow_reader_area_offset(const ingot_qrow_reader *r) { return r->area_offset; }

const uint8_t *ingot_qrow_reader_area(const ingot_qrow_reader *r, uint64_t *blocks) {
    if (blocks)
        *blocks = r->area.block_count;
    return r->area.offsets;
}

uint32_t ingot_qrow_reader_contexts(const ingot_qrow_reader *r) {
    return r->dec->shape.model.contexts;
}

const ingot_rans_table *ingot_qrow_reader_table(const ingot_qrow_reader *r, uint32_t ctx) {
    return ingot_fc_tables_get(r->dec->tables, ctx);
}

int ingot_qrow_reader_row(const ingot_qrow_reader *r, uint64_t row, uint8_t *out) {
    const qtensor_shape *s = &r->dec->shape;
    if (!out || row >= s->rows)
        return -INGOT_EINVAL;
    size_t b = (size_t)(row / s->rows_per_block);
    size_t g = (size_t)(row % s->rows_per_block / s->group_rows);
    ingot_block_view v;
    void *scratch = malloc(s->type->scratch_bytes(s->cols));
    uint8_t *rows = malloc((size_t)(s->group_rows * s->row_bytes));
    int rc = scratch && rows ? ingot_block_view_get(&r->area, b, &v) : -INGOT_ENOMEM;
    if (!rc)
        rc = decode_group(s, r->dec->tables, b, &v, g, scratch, rows);
    if (!rc)
        memcpy(out, rows + row % s->group_rows * s->row_bytes, (size_t)s->row_bytes);
    free(scratch);
    free(rows);
    return rc == -INGOT_EFORMAT ? -INGOT_ECORRUPT : rc;
}

void ingot_qrow_reader_close(ingot_qrow_reader *r) {
    if (!r)
        return;
    ingot_qtensor_decoder_close(r->dec);
    free(r);
}
