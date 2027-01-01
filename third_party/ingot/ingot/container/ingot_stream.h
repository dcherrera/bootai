/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_stream.h
 * @brief  Streaming decoder: reads a version 2 or 3 .ingot file once, in order (a download pipe
 *         works), and writes the exact source file in order through a write callback. Checks
 *         every tensor hash, every base-tensor hash, the file size and the SHA-256 of the
 *         rebuilt file against the header.
 *
 * @status Active
 * @issues None
 * @todo   None
 *
 * Memory: a small multiple of the 2^18-weight block size per thread, the directory, and each
 * tensor's decode tables (largest: a BF16 MoE tensor with per-expert tables, 128 KB per expert).
 * It does not grow with model or tensor size. Version 3 adds, whole: each tensor decoded ahead of
 * its place in the output (payloads in decode order) and each predict partner until its last
 * dependent is decoded; for a Qwen3.8 layer about gate + up (0.36 GB) at most. Match sources
 * (version 4, 5) are held the same way, and file order is name order (layers.1, layers.10 ..
 * layers.19, layers.2), so many layers stay resident (Qwen3-0.6B: 409 MB). With `read_back`
 * (ingot_stream_decode_to_file sets it) a tensor is written as soon as it is in order and its
 * dependents read it back from the output, checked against its hash. Payloads come in
 * dependency order, not output order (layers.10's matched tensors wait for layers.9), so tensors
 * are also decoded ahead of their place; with `write_at` as well they are written at their offset
 * at once and read back only to be hashed when the output reaches them. Held memory is then the
 * sources of one tensor at a time.
 *
 * Threads (threads > 1): a run of consecutive tensors that are serial (a match self source) or
 * small (at most 2 MiB a thread), with no source inside the run, is read whole and decoded side
 * by side (ingot_tensor_decode_payloads); larger tensors stream block batches as above. A run's
 * payloads, outputs and read-back sources stay within ahead_bytes (default threads x 64 MiB;
 * result.ahead_peak). The file SHA-256, the write callback and progress run on an output thread:
 * still one call at a time, in order, but beside write_at and read_back calls from the decoding
 * thread. It reads bytes the decoder reuses from an 8 MiB copy ring and a held tensor's buffer in
 * place, freed once passed (at most ahead_bytes pending). Output and errors equal threads = 1.
 */
#ifndef FOUNDRY_INGOT_STREAM_H
#define FOUNDRY_INGOT_STREAM_H

#include <stddef.h>
#include <stdint.h>

#include "ingot/container/ingot_base.h"
#include "ingot/container/ingot_format.h"
#include "ingot/container/ingot_header.h"
#include "ingot/container/ingot_writer.h"
#include "ingot/core/ingot_input.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Output callback: write all n bytes in order. @return 0 or a negated ingot_error */
typedef int (*ingot_write_fn)(void *ctx, const void *buf, size_t n);

/** Read-back callback: n output bytes at offset (all already written). @return 0 or a negated
 *  ingot_error */
typedef int (*ingot_read_back_fn)(void *ctx, uint64_t offset, void *buf, size_t n);

/** Positional write: n bytes at offset of the output. @return 0 or a negated ingot_error */
typedef int (*ingot_write_at_fn)(void *ctx, uint64_t offset, const void *buf, size_t n);

/** Output already written, in place: a pointer to bytes [offset, offset + n) that stays valid and
 *  unchanged until the decode returns, or NULL (then read_back is used). */
typedef const void *(*ingot_read_view_fn)(void *ctx, uint64_t offset, size_t n);

typedef struct {
    int threads;
    ingot_base_set *base;        /* required when the file has delta tensors */
    int check_base_sha256;       /* also hash the base file and compare it to the header
                                    (always done for a forward-only base) */
    ingot_base_set *refs;        /* required when the file has external refs (version 4): the
                                    earlier files of the model, e.g. the shards already rebuilt */
    ingot_progress_fn progress;  /* optional: output bytes so far, source size */
    void *progress_ctx;
    ingot_read_back_fn read_back; /* optional: read written output back; then sources are not
                                     held once written (see Memory above) */
    void *read_back_ctx;
    ingot_write_at_fn write_at;   /* optional, needs read_back: every byte is placed with it,
                                     tensors decoded ahead of their place go straight to their
                                     offset, and the write callback only observes the rebuilt
                                     file in order (it must not store) */
    void *write_at_ctx;
    uint64_t ahead_bytes;         /* threads > 1: memory for runs decoded side by side (payloads,
                                     outputs, sources read back; see Threads); 0 = threads x
                                     64 MiB */
    ingot_read_view_fn read_view; /* optional, with write_at (output in memory): sources and
                                     bytes placed ahead are used in place instead of copied
                                     back. A source lent this way is not hashed again: the
                                     caller vouches the bytes are the ones written (checked when
                                     decoded; the file SHA-256 covers every byte as written) */
    void *read_view_ctx;
} ingot_stream_options;

/** What was rebuilt. */
typedef struct {
    ingot_source_kind kind;
    uint64_t source_bytes;
    uint8_t sha256[32];          /* of the rebuilt file (= the header's) */
    uint64_t coded_bytes;        /* source bytes of coded (non-raw) tensors */
    uint64_t held_peak;          /* most decoded tensor bytes held in memory at once */
    uint64_t ahead_peak;         /* most bytes of a run decoded ahead at once (threads > 1:
                                    payloads and outputs, not in held_peak) */
} ingot_stream_result;

/**
 * Decode `in` (at position 0) into the write callback.
 *
 * @param in         .ingot input
 * @param write      Output callback
 * @param write_ctx  Passed to write
 * @param opt        Options (NULL: 1 thread, no base)
 * @param result     Out (may be NULL)
 * @return           0, -INGOT_EFORMAT, -INGOT_EUNSUPPORTED (version 1 or unknown version: use
 *                   the random-access reader for version 1), -INGOT_ETRUNCATED (input ended
 *                   early), -INGOT_ECORRUPT (a check failed), -INGOT_EBASE (base missing or
 *                   wrong), -INGOT_EIO, -INGOT_ENOMEM, or the write callback's error
 *
 * Thread-safe: yes, with distinct inputs and base sets   Reentrant: yes   Signal-safe: no
 */
int ingot_stream_decode(ingot_input *in, ingot_write_fn write, void *write_ctx,
                        const ingot_stream_options *opt, ingot_stream_result *result);

/**
 * ingot_stream_decode into a file (created or truncated; removed on any failure). Writes by
 * offset and reads its own output back (opt->write_at and read_back), unless the caller set
 * read_back.
 *
 * Thread-safe: yes, with distinct inputs and base sets   Reentrant: yes   Signal-safe: no
 */
int ingot_stream_decode_to_file(ingot_input *in, const char *dst_path,
                                const ingot_stream_options *opt, ingot_stream_result *result);

#ifdef __cplusplus
}
#endif

#endif /* FOUNDRY_INGOT_STREAM_H */
