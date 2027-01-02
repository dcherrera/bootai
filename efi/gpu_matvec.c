/*
 * gpu_matvec.c — BootAI's CPU Q8 matvec against the same matvec on a K80 die (drivers/nvk80)
 *
 *   gpu matvec N ROWS COLS [LAUNCHES]   one shape; LAUNCHES in one kick (default 8) for the timing
 *   gpu matvec N qwen                   Qwen3-0.6B's shapes (q/k/v/o, gate/up/down, lm_head) and the
 *                                       three column tails (cols % 16 = 4, 8, 12)
 *
 * The same weights, scales and x (a fixed xorshift stream) go to ba_matvec_q8 (model/qwen2.c, the
 * path BootAI's Qwen runs) and to nvk80_matvec_q8; every output is compared as bits.
 */

#include "efi.h"
#include "model/model.h"
#include "drivers/nvk80/nvk80.h"

int uefi_snprintf(char *buf, size_t n, const char *fmt, ...);

static uint32_t g_rng;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static void say(const char *fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    char buf[200];
    uefi_snprintf(buf, sizeof buf, fmt, a, b, c, d);
    efi_print_ascii(buf);
}

/* one shape; 0 = every output bit-exact */
static int run(int die, uint32_t rows, uint32_t cols, uint32_t launches) {
    uint64_t nw = (uint64_t)rows * cols;
    int8_t *w = uefi_malloc(nw);
    float *scales = uefi_malloc(rows * 4ull), *x = uefi_malloc(cols * 4ull);
    float *cpu = uefi_malloc(rows * 4ull), *gpu = uefi_malloc(rows * 4ull);
    int rc = -1;
    if (!w || !scales || !x || !cpu || !gpu) {
        efi_print_ascii("  gpu matvec: out of memory\r\n");
        goto out;
    }
    g_rng = 0x9e3779b9u ^ rows ^ (cols << 16);
    for (uint64_t i = 0; i < nw; i++) w[i] = (int8_t)((int)(rnd() % 255u) - 127);
    for (uint32_t i = 0; i < rows; i++) scales[i] = (float)(rnd() % 10000u + 1u) * 1e-6f;
    for (uint32_t i = 0; i < cols; i++) x[i] = ((float)(int32_t)rnd()) * (1.0f / 1073741824.0f);   /* (-2, 2) */
    x[0] = 0.0f;   /* a zero and a negative zero among the activations */
    if (cols > 1) x[1] = -0.0f;
    for (uint32_t i = 0; i < rows; i++) gpu[i] = -1.0f;

    ba_q8_weight q = { w, scales };
    ba_matvec_q8(x, &q, cpu, (int)rows, (int)cols, 0);
    nvk80_time t;
    if (nvk80_matvec_q8(die, w, scales, x, gpu, rows, cols, launches, &t) != 0) goto out;

    uint32_t same = 0, first = 0xffffffffu, cb = 0, gb = 0;
    for (uint32_t i = 0; i < rows; i++) {
        uint32_t a, b;
        __builtin_memcpy(&a, &cpu[i], 4);
        __builtin_memcpy(&b, &gpu[i], 4);
        if (a == b) same++;
        else if (first == 0xffffffffu) { first = i; cb = a; gb = b; }
    }
    say("  matvec %llu x %llu on die %llu: %llu", rows, cols, (uint64_t)die, same);
    say(" of %llu rows bit-exact vs BootAI's matvec_q8", rows, 0, 0, 0);
    if (first != 0xffffffffu) say("; first differs at row %llu: cpu 0x%08llx gpu 0x%08llx", first, cb, gb, 0);
    efi_print_ascii("\r\n");
    say("    %llu launches: launch to launch %llu.%03llu us", launches, t.launch_ns / 1000u, t.launch_ns % 1000u, 0);
    if (t.launch_ns) {
        uint64_t mbs = t.bytes * 1000u / t.launch_ns;   /* MB/s */
        say(", %llu.%02llu GB/s (%llu bytes a launch)", mbs / 1000u, (mbs % 1000u) / 10u, t.bytes, 0);
    }
    say("; kick to the last release %llu us; upload %llu us\r\n", t.kick_ns / 1000u, t.upload_ns / 1000u, 0, 0);
    rc = same == rows ? 0 : -1;
out:
    uefi_free(w);
    uefi_free(scales);
    uefi_free(x);
    uefi_free(cpu);
    uefi_free(gpu);
    return rc;
}

static int num(const char **s, uint64_t *v) {
    const char *p = *s;
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return -1;
    *v = 0;
    while (*p >= '0' && *p <= '9') *v = *v * 10u + (uint64_t)(*p++ - '0');
    *s = p;
    return 0;
}

void ba_gpu_matvec(const char *args) {
    static const uint32_t shapes[][2] = {
        { 2048, 1024 }, { 1024, 1024 }, { 1024, 2048 }, { 3072, 1024 }, { 1024, 3072 },   /* q, k/v, o, gate/up, down */
        { 151936, 1024 },                                                                 /* lm_head */
        { 100, 1028 }, { 77, 1032 }, { 65, 1036 }, { 1, 16 },                             /* tails, one row */
    };
    const char *p = args;
    uint64_t die, rows, cols, launches = 8;
    if (num(&p, &die) != 0) goto usage;
    if (nvk80_ready((int)die) != 0) return;
    while (*p == ' ') p++;
    if (p[0] == 'q' && p[1] == 'w' && p[2] == 'e' && p[3] == 'n' && !p[4]) {
        int bad = 0;
        for (uint32_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++)
            bad += run((int)die, shapes[i][0], shapes[i][1], 8) != 0;
        say("  matvec qwen: %llu of %llu shapes bit-exact\r\n", sizeof shapes / sizeof shapes[0] - (uint64_t)bad,
            sizeof shapes / sizeof shapes[0], 0, 0);
        return;
    }
    if (num(&p, &rows) != 0 || num(&p, &cols) != 0) goto usage;
    if (*p && num(&p, &launches) != 0) goto usage;
    if (!rows || rows > 1000000u || !cols || cols > 100000u || !launches) goto usage;
    run((int)die, (uint32_t)rows, (uint32_t)cols, (uint32_t)launches);
    return;
usage:
    efi_print_ascii("  gpu matvec N ROWS COLS [LAUNCHES] | gpu matvec N qwen\r\n");
}
