/*
 * ingot_decode.c — ba_ingot_decode: Ingot's stream decoder into one memory buffer. Tensors are
 * placed at their offset as soon as they are decoded (write_at) and read back from the buffer
 * when a later tensor needs them (lent in place: read_view), so Ingot holds little beyond the
 * buffer itself. Progress is reported from write_at, which runs on the decoding core even when
 * Ingot's output thread (SHA-256) runs on another.
 */

#include <string.h>

#include "ingot_decode.h"
#include "ingot/container/ingot_stream.h"
#include "ingot/core/ingot_error.h"

typedef struct {
    uint8_t *out;
    uint64_t cap;
    uint64_t written;
    ba_ingot_progress_fn progress;
    void *progress_ctx;
} dec_ctx;

static int in_range(const dec_ctx *d, uint64_t at, size_t n) {
    return at <= d->cap && n <= d->cap - at;
}

static int write_at(void *ctx, uint64_t at, const void *buf, size_t n) {
    dec_ctx *d = ctx;
    if (!in_range(d, at, n)) return -INGOT_EFORMAT;
    memcpy(d->out + at, buf, n);
    d->written += n;
    if (d->progress) d->progress(d->progress_ctx, d->written, d->cap);
    return 0;
}

static int read_back(void *ctx, uint64_t at, void *buf, size_t n) {
    dec_ctx *d = ctx;
    if (!in_range(d, at, n)) return -INGOT_EFORMAT;
    memcpy(buf, d->out + at, n);
    return 0;
}

/* Output already written, lent in place: sources and bytes placed ahead are not copied back (the
 * buffer is ours and nothing else writes it) */
static const void *read_view(void *ctx, uint64_t at, size_t n) {
    dec_ctx *d = ctx;
    return in_range(d, at, n) ? d->out + at : 0;
}

/* With write_at set, the write callback only observes the output in order */
static int observe(void *ctx, const void *buf, size_t n) {
    (void)ctx;
    (void)buf;
    (void)n;
    return 0;
}

int ba_ingot_decode(ba_ingot_read_fn read, void *read_ctx, ba_ingot_progress_fn prog,
                    void *progress_ctx, int threads, uint8_t *out, uint64_t cap,
                    ba_ingot_result *res) {
    ingot_input *in = 0;
    int rc = ingot_input_open_callback(read, read_ctx, &in);
    if (rc) return rc;
    dec_ctx d = { out, cap, 0, prog, progress_ctx };
    ingot_stream_options opt = { 0 };
    opt.threads = threads > 1 ? threads : 1;
    opt.read_back = read_back;
    opt.read_back_ctx = &d;
    opt.write_at = write_at;
    opt.write_at_ctx = &d;
    opt.read_view = read_view;
    opt.read_view_ctx = &d;
    ingot_stream_result r;
    memset(&r, 0, sizeof(r));
    rc = ingot_stream_decode(in, observe, &d, &opt, &r);
    ingot_input_close(in);
    if (!rc && r.source_bytes != cap) rc = -INGOT_EFORMAT;
    if (!rc && res) {
        res->size = r.source_bytes;
        memcpy(res->sha256, r.sha256, 32);
        res->held_peak = r.held_peak;
    }
    return rc;
}

const char *ba_ingot_strerror(int rc) {
    return ingot_error_name(rc < 0 ? -rc : rc);
}
