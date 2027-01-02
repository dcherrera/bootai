/*
 * test_matvec.c — nvk80_matvec_q8 (nv_compute.c + kernels/matvec_q8.kas) on the fake die, the grid
 * run by the functional SM, against a scalar copy of BootAI's matvec_q8 float order
 *
 * The reference below is model/qwen2.c's matvec_q8 written lane by lane: 16 lanes (4 SSE
 * accumulators of 4), each product rounded then added, the 8-wide cleanup into acc0/acc1, the
 * (acc0 + acc1) + (acc2 + acc3) combine, sse_hsum's (t0 + t2) + (t1 + t3), the scalar tail, the scale.
 * On the die (efi/gpu_matvec.c) the comparison is with matvec_q8 itself.
 *
 *   make test-nvk80
 */

#include "fake_nv.h"
#include "fake_pgraph.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

static void ref_matvec_q8(const float *x, const int8_t *w, const float *scales, float *out, int rows, int cols) {
    for (int i = 0; i < rows; i++) {
        const int8_t *row = &w[(size_t)i * (size_t)cols];
        volatile float acc[16];
        for (int m = 0; m < 16; m++) acc[m] = 0.0f;
        int j = 0;
        for (; j + 15 < cols; j += 16)
            for (int m = 0; m < 16; m++) {
                volatile float p = (float)row[j + m] * x[j + m];
                acc[m] = acc[m] + p;
            }
        for (; j + 7 < cols; j += 8)
            for (int m = 0; m < 8; m++) {
                volatile float p = (float)row[j + m] * x[j + m];
                acc[m] = acc[m] + p;
            }
        volatile float t[4];
        for (int l = 0; l < 4; l++) {
            volatile float a = acc[l] + acc[4 + l], b = acc[8 + l] + acc[12 + l];
            t[l] = a + b;
        }
        volatile float s02 = t[0] + t[2], s13 = t[1] + t[3];
        volatile float sum = s02 + s13;
        for (; j < cols; j++) {
            volatile float p = (float)row[j] * x[j];
            sum = sum + p;
        }
        volatile float o = sum * scales[i];
        out[i] = o;
    }
}

static const nv_gpu *board(void) {
    fake_k80_board();
    fake_fifo_init();
    fake_gr_init(5);
    fake.fifo = 1;
    fake.vram_mb = FAKE_VRAM_MB;
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    fake_set_reg(0, 0x100800, 6);
    nv_scan();
    const nv_gpu *g = &g_nv.gpu[0];
    nv_fifo_of(g)->ready = 0;
    nv_pramin_forget(g);
    nv_pgob_result pr;
    nv_gr_pgob(g, &pr);
    return g;
}

static uint32_t g_rng;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* 0 = every row's bits equal the reference */
static int shape_x(uint32_t rows, uint32_t cols, uint32_t launches, int signs, nvk80_time *t) {
    int8_t *w = malloc((size_t)rows * cols);
    float *s = malloc(rows * 4u), *x = malloc(cols * 4u), *want = malloc(rows * 4u), *got = malloc(rows * 4u);
    g_rng = 0x1234567u ^ rows ^ (cols << 12);
    for (size_t i = 0; i < (size_t)rows * cols; i++) w[i] = (int8_t)((int)(rnd() % 255u) - 127);
    for (uint32_t i = 0; i < rows; i++) s[i] = (float)(rnd() % 10000u + 1u) * 1e-6f;
    for (uint32_t i = 0; i < cols; i++) x[i] = (float)(int32_t)rnd() * (1.0f / 1073741824.0f);
    x[0] = 0.0f;
    if (cols > 1) x[1] = -0.0f;
    if (signs) {   /* every x negative and row 0's weights 0: each product -0.0, so +0.0 + -0.0 must give +0.0 */
        for (uint32_t i = 0; i < cols; i++) x[i] = x[i] > 0.0f ? -x[i] : x[i] == 0.0f ? -0.0f : x[i];
        memset(w, 0, cols);
    }
    ref_matvec_q8(x, w, s, want, (int)rows, (int)cols);
    for (uint32_t i = 0; i < rows; i++) got[i] = -1.0f;
    int rc = nvk80_matvec_q8(0, w, s, x, got, rows, cols, launches, t);
    if (rc == 0 && memcmp(want, got, rows * 4u)) {
        for (uint32_t i = 0; i < rows; i++)
            if (memcmp(&want[i], &got[i], 4)) {
                printf("    %ux%u: row %u want %a got %a\n", rows, cols, i, (double)want[i], (double)got[i]);
                break;
            }
        rc = -2;
    }
    if (rc == -1 && fake_pgraph.launch_err)
        printf("    launch_err %d sm %s at 0x%llx\n", fake_pgraph.launch_err, fake_sm_why(fake_pgraph.sm.err),
               (unsigned long long)fake_pgraph.sm.err_pc);
    free(w);
    free(s);
    free(x);
    free(want);
    free(got);
    return rc;
}

static int shape(uint32_t rows, uint32_t cols, uint32_t launches, nvk80_time *t) {
    return shape_x(rows, cols, launches, 0, t);
}

static void test_matvec(void) {
    nvk80_time t;
    board();
    fake_out_clear();
    CHECK(shape(64, 64, 1, &t) == -1 && fake_out_has("run gpu gr N ctx first"), "before gr ctx: refused");
    nv_cmd("gr 0 ctx");
    CHECK(shape(64, 64, 1, &t) == 0, "64 x 64: bit-exact");
    CHECK(shape(130, 1024, 1, &t) == 0, "130 x 1024 (rows past a CTA's 64, a partial last CTA)");
    CHECK(shape(100, 1028, 1, &t) == 0, "cols % 16 = 4: the tail one by one");
    CHECK(shape(77, 1032, 1, &t) == 0, "cols % 16 = 8: the 8-wide cleanup");
    CHECK(shape(65, 1036, 1, &t) == 0, "cols % 16 = 12: cleanup and tail");
    CHECK(shape(1, 4, 1, &t) == 0, "1 x 4: no 16-column step at all");
    fake_pgraph.no_writes = 1;   /* a grid that stores nothing: the last run's rows must not count */
    CHECK(shape(1, 4, 1, &t) == -2, "a grid that writes nothing fails (out is uploaded first)");
    fake_pgraph.no_writes = 0;
    CHECK(shape_x(8, 1028, 1, 1, &t) == 0, "a zero row and negative x: the signs of zeros as the CPU's");
    CHECK(shape(3, 3072, 1, &t) == 0, "3 x 3072: the widest x (12 KB of shared memory)");
    CHECK(shape(256, 256, 4, &t) == 0 && t.launches == 4 && t.launch_ns > 0, "4 launches: the same result, timed");
    CHECK(t.bytes == 256u * 256u + 256u * 8u + 256u * 4u, "bytes a launch: weights, scales, out, x");
    fake_out_clear();
    CHECK(shape(64, 3076, 1, &t) == -1 && fake_out_has("cols a multiple of 4 up to 3072"), "3076 columns: refused");
    fake_out_clear();
    CHECK(shape(64, 1026, 1, &t) == -1 && fake_out_has("cols a multiple of 4"), "cols % 4 != 0: refused");
    CHECK(shape(64, 64, 17, &t) == -1, "17 launches: refused");
    fake_out_clear();
    CHECK(nvk80_ready(2) == -1 && fake_out_has("no such die"), "a die past the two found: no such die");
    CHECK(nvk80_ready(0) == 0, "die 0 ready");
    /* a new channel: the data region is mapped again and the kernel loaded again */
    nv_cmd("gr 0 ctx");
    CHECK(shape(64, 1024, 1, &t) == 0, "after a new gr ctx: still bit-exact");
}

int main(void) {
    test_matvec();
    printf("nv matvec tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
