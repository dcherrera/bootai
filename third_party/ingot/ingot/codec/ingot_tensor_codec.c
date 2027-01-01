/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_tensor_codec.c
 * @brief  Block decoder dispatch over the coded modes (see header).
 *
 * @status Active
 * @issues None
 * @todo   None
 */
#include "ingot_tensor_codec.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "ingot/codec/ingot_delta.h"
#include "ingot/codec/ingot_match.h"
#include "ingot/codec/ingot_plain.h"
#include "ingot/codec/ingot_predict.h"
#include "ingot/codec/ingot_qtensor.h"
#include "ingot/core/ingot_error.h"
#include "ingot/core/ingot_parallel.h"

struct ingot_tensor_decoder {
    ingot_mode mode;
    ingot_plain_decoder *plain;
    ingot_delta_decoder *delta;
    ingot_qtensor_decoder *quant;
    ingot_predict_decoder *predict;
    ingot_match_decoder *match;
};

void ingot_entry_rows_cols(const ingot_entry *e, uint64_t *rows, uint64_t *cols) {
    uint64_t n = 1;
    for (int d = 0; d < e->ndim; d++)
        n *= e->shape[d];
    *cols = e->ndim ? e->shape[e->ndim - 1] : 1;
    *rows = *cols ? n / *cols : 0;
}

/* A predict payload: 2-D BF16, naming the same partners as its directory field. */
static int open_predict(const ingot_entry *e, const uint8_t *prefix, uint64_t avail,
                        ingot_predict_decoder **out, uint64_t *prefix_bytes) {
    uint32_t listed[INGOT_PREDICT_MAX_PARTNERS] = {0};
    uint32_t n = ingot_partner_list(e->base_hash, listed);
    if (e->ndim != 2 || e->dtype != INGOT_DTYPE_BF16 || !n)
        return -INGOT_EFORMAT;
    int rc = ingot_predict_decoder_open(e->shape[0], e->shape[1], prefix, avail, out,
                                        prefix_bytes);
    if (rc)
        return rc;
    const ingot_predict_geometry *g = ingot_predict_decoder_geometry(*out);
    rc = g->partner_count == n ? 0 : -INGOT_EFORMAT;
    for (uint32_t j = 0; !rc && j < n; j++)
        rc = g->partner[j].entry == listed[j] ? 0 : -INGOT_EFORMAT;
    if (rc) {
        ingot_predict_decoder_close(*out);
        *out = NULL;
    }
    return rc;
}

/* A match payload: 2-D BF16, or 3-D [E, R, C] as the matrix [E * R, C] (row units only); naming
 * the same sources as its directory list (by hash). */
static int open_match(const ingot_entry *e, const uint8_t *prefix, uint64_t avail,
                      ingot_match_decoder **out, uint64_t *prefix_bytes) {
    if ((e->ndim != 2 && e->ndim != 3) || e->dtype != INGOT_DTYPE_BF16)
        return -INGOT_EFORMAT;
    uint64_t rows, cols;
    ingot_entry_rows_cols(e, &rows, &cols);
    int rc = ingot_match_decoder_open(rows, cols, prefix, avail, out, prefix_bytes);
    if (rc)
        return rc;
    const ingot_match_params *p = ingot_match_decoder_params(*out);
    if (e->ndim == 3 && p->axis != INGOT_PREDICT_ROWS) {
        ingot_match_decoder_close(*out);
        *out = NULL;
        return -INGOT_EFORMAT;
    }
    uint32_t refs[INGOT_MATCH_MAX_SOURCES];
    for (uint32_t s = 0; s < p->source_count; s++)
        refs[s] = p->source[s].ref;
    if (ingot_match_ref_hash(refs, p->source_count) != e->base_hash) {
        ingot_match_decoder_close(*out);
        *out = NULL;
        return -INGOT_EFORMAT;
    }
    return 0;
}

int ingot_tensor_decoder_open(const ingot_entry *e, const uint8_t *prefix, uint64_t avail,
                              ingot_tensor_decoder **out, uint64_t *prefix_bytes) {
    if (!e || !prefix || !out || !prefix_bytes)
        return -INGOT_EINVAL;
    ingot_tensor_decoder *d = calloc(1, sizeof(*d));
    if (!d)
        return -INGOT_ENOMEM;
    d->mode = e->mode;
    uint64_t rows = 0, cols = 0;
    ingot_entry_rows_cols(e, &rows, &cols);
    int rc = -INGOT_EFORMAT;
    if (e->mode == INGOT_MODE_PLAIN)
        rc = ingot_plain_decoder_open(prefix, avail, e->source_size / 2, &d->plain, prefix_bytes);
    else if (e->mode == INGOT_MODE_DELTA)
        rc = ingot_delta_decoder_open(prefix, avail, e->source_size / 2, &d->delta, prefix_bytes);
    else if (e->mode == INGOT_MODE_PREDICT)
        rc = open_predict(e, prefix, avail, &d->predict, prefix_bytes);
    else if (e->mode == INGOT_MODE_MATCH)
        rc = open_match(e, prefix, avail, &d->match, prefix_bytes);
    else if (e->mode != INGOT_MODE_RAW && e->mode < INGOT_MODE_COUNT)
        rc = ingot_qtensor_decoder_open(e->mode, e->dtype, rows, cols, prefix, avail, &d->quant,
                                        prefix_bytes);
    if (rc) {
        ingot_tensor_decoder_close(d);
        return rc;
    }
    *out = d;
    return 0;
}

size_t ingot_tensor_decoder_blocks(const ingot_tensor_decoder *d) {
    if (d->plain)
        return ingot_plain_decoder_blocks(d->plain);
    if (d->delta)
        return ingot_delta_decoder_blocks(d->delta);
    if (d->predict)
        return ingot_predict_decoder_blocks(d->predict);
    if (d->match)
        return ingot_match_decoder_blocks(d->match);
    return ingot_qtensor_decoder_blocks(d->quant);
}

void ingot_tensor_decoder_range(const ingot_tensor_decoder *d, size_t b, uint64_t *lo,
                                uint64_t *hi) {
    if (d->quant) {
        ingot_qtensor_decoder_range(d->quant, b, lo, hi);
        return;
    }
    if (d->plain)
        ingot_plain_decoder_range(d->plain, b, lo, hi);
    else if (d->predict)
        ingot_predict_decoder_range(d->predict, b, lo, hi);
    else if (d->match)
        ingot_match_decoder_range(d->match, b, lo, hi);
    else
        ingot_delta_decoder_range(d->delta, b, lo, hi);
    *lo *= 2; /* weights -> bytes */
    *hi *= 2;
}

int ingot_tensor_decoder_serial(const ingot_tensor_decoder *d) {
    return d->match ? ingot_match_decoder_serial(d->match) : 0;
}

int ingot_tensor_decoder_needs_base(const ingot_tensor_decoder *d) {
    return ingot_mode_uses_base(d->mode);
}

uint32_t ingot_tensor_decoder_partners(const ingot_tensor_decoder *d, uint32_t *entries) {
    if (d->match) {
        const ingot_match_params *p = ingot_match_decoder_params(d->match);
        for (uint32_t s = 0; entries && s < p->source_count; s++)
            entries[s] = p->source[s].ref;
        return p->source_count;
    }
    if (!d->predict)
        return 0;
    const ingot_predict_geometry *g = ingot_predict_decoder_geometry(d->predict);
    for (uint32_t j = 0; entries && j < g->partner_count; j++)
        entries[j] = g->partner[j].entry;
    return g->partner_count;
}

int ingot_tensor_decoder_bind(ingot_tensor_decoder *d, uint32_t j, const ingot_entry *pe,
                              const uint8_t *data) {
    if (d->match) {
        const ingot_match_params *p = ingot_match_decoder_params(d->match);
        if (j < p->source_count && p->source[j].self)
            return 0; /* blocks read the tensor being decoded */
        uint64_t rows = 0, cols = 0;
        if (pe)
            ingot_entry_rows_cols(pe, &rows, &cols);
        if (!pe || !data || pe->dtype != INGOT_DTYPE_BF16 || (pe->ndim != 2 && pe->ndim != 3) ||
            rows * cols * 2 != pe->source_size ||
            (pe->ndim == 3 && j < p->source_count && p->source[j].axis != INGOT_PREDICT_ROWS))
            return -INGOT_EFORMAT;
        return ingot_match_decoder_bind(d->match, j, rows, cols,
                                        (const uint16_t *)(const void *)data);
    }
    if (!d->predict || !pe || !data || pe->dtype != INGOT_DTYPE_BF16 || pe->ndim != 2 ||
        pe->shape[0] * pe->shape[1] * 2 != pe->source_size)
        return -INGOT_EFORMAT;
    return ingot_predict_decoder_bind(d->predict, j, pe->shape[0], pe->shape[1],
                                      (const uint16_t *)(const void *)data);
}

int ingot_tensor_decoder_block(const ingot_tensor_decoder *d, size_t b,
                               const ingot_block_view *v, const uint8_t *base, uint8_t *out) {
    if (ingot_tensor_decoder_needs_base(d) && !base)
        return -INGOT_EBASE;
    if (d->plain)
        return ingot_plain_decoder_block(d->plain, b, v, (uint16_t *)(void *)out);
    if (d->predict)
        return ingot_predict_decoder_block(d->predict, b, v, (uint16_t *)(void *)out);
    if (d->match)
        return ingot_match_decoder_block(d->match, b, v, (uint16_t *)(void *)out);
    if (d->delta)
        return ingot_delta_decoder_block(d->delta, b, v, (const uint16_t *)(const void *)base,
                                         (uint16_t *)(void *)out);
    return ingot_qtensor_decoder_block(d->quant, b, v, base, out);
}

void ingot_tensor_decoder_close(ingot_tensor_decoder *d) {
    if (!d)
        return;
    ingot_plain_decoder_close(d->plain);
    ingot_delta_decoder_close(d->delta);
    ingot_qtensor_decoder_close(d->quant);
    ingot_predict_decoder_close(d->predict);
    ingot_match_decoder_close(d->match);
    free(d);
}

/* An opened job: its decoder, block area and result (set by any of its items). */
typedef struct {
    ingot_payload_job *job;
    ingot_tensor_decoder *dec;
    ingot_block_area area;
    int serial; /* decoded whole, in block order, by one worker */
    atomic_int rc;
} open_job;

/* A unit of work: block `block` of a job, or (SERIAL_ALL) every block of a serial job in order. */
#define SERIAL_ALL SIZE_MAX
typedef struct {
    open_job *job;
    size_t block;
} work_item;

typedef struct {
    open_job *jobs;
    work_item *items;
} payloads_ctx;

/* Bind every partner a predict or match payload names. */
static int bind_partners(ingot_tensor_decoder *d, const ingot_partner_data *partners) {
    uint32_t n = ingot_tensor_decoder_partners(d, NULL);
    if (n && !partners)
        return -INGOT_EINVAL;
    int rc = 0;
    for (uint32_t j = 0; !rc && j < n; j++)
        rc = ingot_tensor_decoder_bind(d, j, partners[j].entry, partners[j].data);
    return rc;
}

static int open_payload(void *ctx, size_t i) {
    open_job *o = &((payloads_ctx *)ctx)->jobs[i];
    ingot_payload_job *j = o->job;
    uint64_t frame_prefix = 0, frame_blocks = 0, skip = 0, at = 0;
    int rc = j->entry && j->payload && j->out ? 0 : -INGOT_EINVAL;
    if (!rc && j->framed) {
        rc = j->size < INGOT_PAYLOAD_FRAME_BYTES ? -INGOT_EFORMAT : 0;
        frame_prefix = rc ? 0 : ingot_load_u64(j->payload);
        frame_blocks = rc ? 0 : ingot_load_u64(j->payload + 8);
        skip = INGOT_PAYLOAD_FRAME_BYTES;
    }
    if (!rc)
        rc = ingot_tensor_decoder_open(j->entry, j->payload + skip, j->size - skip, &o->dec, &at);
    if (!rc && j->framed && (frame_prefix != skip + at ||
                             frame_blocks != ingot_tensor_decoder_blocks(o->dec)))
        rc = -INGOT_EFORMAT;
    if (!rc)
        rc = bind_partners(o->dec, j->partners);
    if (!rc)
        rc = ingot_block_area_open(j->payload + skip + at, j->size - skip - at,
                                   ingot_tensor_decoder_blocks(o->dec), &o->area);
    if (!rc)
        o->serial = ingot_tensor_decoder_serial(o->dec);
    j->rc = rc;
    return 0;
}

static int decode_block(const open_job *o, size_t b) {
    ingot_block_view v;
    uint64_t lo = 0, hi = 0;
    int rc = ingot_block_view_get(&o->area, b, &v);
    ingot_tensor_decoder_range(o->dec, b, &lo, &hi);
    return rc ? rc
              : ingot_tensor_decoder_block(o->dec, b, &v, o->job->base ? o->job->base + lo : NULL,
                                           o->job->out + lo);
}

/* A failed block marks its job only, so the other jobs still finish. */
static int run_item(void *ctx, size_t i) {
    const work_item *w = &((payloads_ctx *)ctx)->items[i];
    size_t first = w->block == SERIAL_ALL ? 0 : w->block;
    size_t last = w->block == SERIAL_ALL ? ingot_tensor_decoder_blocks(w->job->dec) : first + 1;
    int rc = 0;
    for (size_t b = first; !rc && b < last; b++)
        rc = decode_block(w->job, b);
    if (rc) /* any failure is enough */
        atomic_store(&w->job->rc, rc);
    return 0;
}

int ingot_tensor_decode_payloads(ingot_payload_job *jobs, size_t n, int threads) {
    if (!jobs && n)
        return -INGOT_EINVAL;
    payloads_ctx ctx = {calloc(n ? n : 1, sizeof(open_job)), NULL};
    int rc = ctx.jobs ? 0 : -INGOT_ENOMEM;
    for (size_t i = 0; !rc && i < n; i++) {
        ctx.jobs[i].job = &jobs[i];
        atomic_init(&ctx.jobs[i].rc, 0);
    }
    if (!rc)
        rc = ingot_parallel_for(n, threads, open_payload, &ctx);
    /* Serial jobs first, largest first: the longest single items start before the blocks. */
    size_t items = 0, serial = 0;
    for (size_t i = 0; !rc && i < n; i++)
        if (!jobs[i].rc) {
            items += ctx.jobs[i].serial ? 1 : ingot_tensor_decoder_blocks(ctx.jobs[i].dec);
            serial += ctx.jobs[i].serial ? 1 : 0;
        }
    if (!rc && !(ctx.items = malloc((items ? items : 1) * sizeof(*ctx.items))))
        rc = -INGOT_ENOMEM;
    size_t k = 0, s = 0;
    for (size_t i = 0; !rc && i < n; i++) {
        open_job *o = &ctx.jobs[i];
        if (jobs[i].rc)
            continue;
        if (o->serial) {
            size_t at = s++;
            while (at && ctx.items[at - 1].job->job->entry->source_size < jobs[i].entry->source_size) {
                ctx.items[at] = ctx.items[at - 1];
                at--;
            }
            ctx.items[at] = (work_item){o, SERIAL_ALL};
            continue;
        }
        for (size_t b = 0; b < ingot_tensor_decoder_blocks(o->dec); b++)
            ctx.items[serial + k++] = (work_item){o, b};
    }
    if (!rc)
        rc = ingot_parallel_for(items, threads, run_item, &ctx);
    for (size_t i = 0; ctx.jobs && i < n; i++) {
        ingot_tensor_decoder_close(ctx.jobs[i].dec);
        if (!jobs[i].rc)
            jobs[i].rc = atomic_load(&ctx.jobs[i].rc);
    }
    for (size_t i = 0; !rc && i < n; i++)
        rc = jobs[i].rc;
    free(ctx.items);
    free(ctx.jobs);
    return rc;
}

int ingot_tensor_decode_payload(const ingot_entry *e, const uint8_t *payload, uint64_t size,
                                int framed, const uint8_t *base,
                                const ingot_partner_data *partners, int threads, uint8_t *out) {
    if (!e || !payload || !out)
        return -INGOT_EINVAL;
    ingot_payload_job job = {e, payload, size, framed, base, partners, out, 0};
    return ingot_tensor_decode_payloads(&job, 1, threads);
}
