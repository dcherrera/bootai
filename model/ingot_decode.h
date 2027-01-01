/*
 * ingot_decode.h — rebuild the exact source file of a .ingot into a memory buffer with the
 * vendored Ingot stream decoder (third_party/ingot). The .ingot comes from a read callback
 * (a download in progress works: it is read once, in order); every tensor hash and the
 * rebuilt file's SHA-256 are checked by Ingot. Pure C (no UEFI calls): the host tests build
 * it as is. threads = 2 gives Ingot an output thread (the file SHA-256 beside the decode).
 */

#ifndef BOOTAI_INGOT_DECODE_H
#define BOOTAI_INGOT_DECODE_H

#include <stddef.h>
#include <stdint.h>

/* Fill up to n bytes of buf, set *got (0 = end of input). Returns 0 or a negative error. */
typedef int (*ba_ingot_read_fn)(void *ctx, void *buf, size_t n, size_t *got);

/* Called as output is written (about every block batch), on the decoding core: done of total
 * bytes. May be NULL. */
typedef void (*ba_ingot_progress_fn)(void *ctx, uint64_t done, uint64_t total);

typedef struct {
    uint64_t size;          /* bytes rebuilt */
    uint8_t  sha256[32];    /* of the rebuilt file (Ingot checked it against its header) */
    uint64_t held_peak;     /* most decoded bytes Ingot held apart from out */
} ba_ingot_result;

/*
 * Decode into out[0..cap). The source must be exactly cap bytes (the size the manifest gives
 * for the original file). Returns 0, or a negative Ingot error (ba_ingot_strerror).
 */
int ba_ingot_decode(ba_ingot_read_fn read, void *read_ctx, ba_ingot_progress_fn progress,
                    void *progress_ctx, int threads, uint8_t *out, uint64_t cap,
                    ba_ingot_result *res);

const char *ba_ingot_strerror(int rc);

#endif /* BOOTAI_INGOT_DECODE_H */
