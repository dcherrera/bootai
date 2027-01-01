/*
 * bench_decode.c — ba_ingot_decode's speed as BootAI builds it, on an x86 Linux box: the decoder
 * and model/ingot_decode.c are compiled with BootAI's code flags (-ffreestanding, SSE4.2, no AVX)
 * and linked with efi/ba_mem.c (BootAI's memcpy); this file is plain hosted C. The .ingot is read
 * into memory first and fed in 64 KiB reads, like a download that is ahead of the decoder.
 *   Usage: bench_decode FILE.ingot SIZE SHA256 [REPS [THREADS]]   (SIZE, SHA256: the original
 *          file's; THREADS 2: the file SHA-256 on an output thread)
 *   Out:   per rep: seconds, MB/s of the rebuilt file, MB/s of the .ingot; exit 1 on a mismatch
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "model/ingot_decode.h"

typedef struct {
    const unsigned char *p;
    size_t size, at;
} feed;

static int feed_read(void *ctx, void *buf, size_t n, size_t *got) {
    feed *f = ctx;
    size_t k = f->size - f->at;
    k = k < n ? k : n;
    k = k < 65536 ? k : 65536;
    memcpy(buf, f->p + f->at, k);
    f->at += k;
    *got = k;
    return 0;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static int hex_is(const unsigned char *d, const char *hex) {
    static const char digits[] = "0123456789abcdef";
    if (strlen(hex) != 64) return 0;
    for (int i = 0; i < 32; i++)
        if (hex[2 * i] != digits[d[i] >> 4] || hex[2 * i + 1] != digits[d[i] & 15]) return 0;
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s FILE.ingot SIZE SHA256 [REPS [THREADS]]\n", argv[0]);
        return 2;
    }
    FILE *fp = fopen(argv[1], "rb");
    if (!fp || fseek(fp, 0, SEEK_END)) return 1;
    long n = ftell(fp);
    unsigned char *in = n > 0 ? malloc((size_t)n) : NULL;
    if (!in || fseek(fp, 0, SEEK_SET) || fread(in, 1, (size_t)n, fp) != (size_t)n) return 1;
    fclose(fp);
    unsigned long long size = strtoull(argv[2], NULL, 10);
    unsigned char *out = malloc(size ? size : 1);
    int reps = argc > 4 ? atoi(argv[4]) : 1, threads = argc > 5 ? atoi(argv[5]) : 1;
    if (!out) return 1;
    for (int r = 0; r < reps; r++) {
        feed f = { in, (size_t)n, 0 };
        ba_ingot_result res;
        double t0 = now();
        int rc = ba_ingot_decode(feed_read, &f, NULL, NULL, threads, out, size, &res);
        double t = now() - t0;
        if (rc || !hex_is(res.sha256, argv[3])) {
            fprintf(stderr, "decode %s\n", rc ? ba_ingot_strerror(rc) : "sha256 mismatch");
            return 1;
        }
        printf("%.2f s  %.1f MB/s rebuilt  %.1f MB/s ingot\n", t, (double)size / 1e6 / t,
               (double)n / 1e6 / t);
    }
    return 0;
}
