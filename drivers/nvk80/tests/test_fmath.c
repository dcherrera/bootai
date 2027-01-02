/*
 * test_fmath.c — the shim (nv_shim.c: heap, copies, kernels by name, graphs) and the fmath kernel
 * (kernels/fmath.kas: fdiv, fsqrt, fexp, fsilu) on the fake die, the grid run by the functional SM
 *
 * fdiv and fsqrt are compared with the host's own division and sqrtf (test_fmath_ref.c proves the
 * algorithm on every square root); fexp and fsilu with fmath_ref.h's transcription of BootAI's
 * expf and fast_silu. On the die, `gpu qwen N math` compares with BootAI's own divss, sqrtss, expf.
 *
 *   make test-nvk80
 */

#include "fake_nv.h"
#include "fake_pgraph.h"
#include "fmath_ref.h"
#include "../nvk80.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

static void board(void) {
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
}

static uint64_t g_rng = 0x2545f4914f6cdd1dull;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

/* a finite float: random bits, denormals, small and large exponents, short mantissas */
static uint32_t rfloat(void) {
    uint32_t v = rnd(), k = rnd() % 8u;
    if (k == 0) v &= 0x807fffffu;
    else if (k == 1) v = (v & 0x807fffffu) | ((rnd() % 4u) << 23);
    else if (k == 2) v = (v & 0x807fffffu) | ((250u + rnd() % 5u) << 23);
    else if (k == 3) v &= 0xbf800000u | (rnd() & 0x7fu);
    else if (k == 4) v = (v & 0x807fffffu) | ((118u + rnd() % 16u) << 23);   /* |x| in [2^-9, 2^7): exp, silu */
    return ((v >> 23) & 0xffu) == 0xffu ? v & 0xbfffffffu : v;
}

static uint32_t want_of(int op, uint32_t a, uint32_t b) {
    volatile float x = fref_float(a), y = fref_float(b), r;
    switch (op) {
    case 0: r = x / y; return fref_bits(r);
    case 1: return (a >> 31 && (a & 0x7fffffffu)) ? 0xffc00000u : fref_bits(sqrtf(x));
    case 2: return fref_bits(fref_expf(x));
    default: return fref_bits(fref_silu(x));
    }
}

/* n inputs through op on the die; 0 = every output's bits as the host's */
static int run_op(int op, uint32_t n, int *bad) {
    uint32_t *a = malloc(n * 4u), *b = malloc(n * 4u), *out = malloc(n * 4u);
    static const uint32_t edge[] = { 0, 0x80000000u, 1, 0x80000001u, 0x7fffffu, 0x800000u, 0x3f800000u, 0x7f7fffffu,
                                     0xc2aea8f6u, 0xc2aea8f7u, 0x42b170a4u, 0x42b170a3u, 0x41200000u, 0xc1200000u,
                                     0x41200001u, 0xc1200001u, 0x358637bdu, 0x3f7fffffu, 0x00400000u };
    int rc = -1;
    for (uint32_t i = 0; i < n; i++) {
        a[i] = i < sizeof edge / 4u ? edge[i] : rfloat();
        b[i] = rfloat();
        if (!(b[i] & 0x7fffffffu)) b[i] |= 1u;
        if (op == 1 && (rnd() & 1u)) a[i] &= 0x7fffffffu;
        out[i] = 0xdeadbeefu;
    }
    nvk80_ptr pa = nvk80_alloc(0, n * 4u), pb = nvk80_alloc(0, n * 4u), po = nvk80_alloc(0, n * 4u);
    int k = nvk80_kernel(0, "fmath");
    if (!pa || !pb || !po || k < 0 || nvk80_upload(0, pa, a, n * 4u) || nvk80_upload(0, pb, b, n * 4u) ||
        nvk80_upload(0, po, out, n * 4u))
        goto out;
    uint32_t grid[3] = { (n + 255u) / 256u, 1, 1 };
    uint64_t args[5] = { pa, pb, po, n, (uint64_t)op };
    if (nvk80_launch(0, k, grid, args, 5, 0) || nvk80_download(0, out, po, n * 4u)) {
        if (fake_pgraph.launch_err)
            printf("    launch_err %d sm %s at 0x%llx\n", fake_pgraph.launch_err, fake_sm_why(fake_pgraph.sm.err),
                   (unsigned long long)fake_pgraph.sm.err_pc);
        goto out;
    }
    *bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = want_of(op, a[i], b[i]);
        if (out[i] != w) {
            if (*bad < 4) printf("    op %d: %08x, %08x: want %08x got %08x\n", op, a[i], b[i], w, out[i]);
            (*bad)++;
        }
    }
    rc = *bad ? -2 : 0;
out:
    free(a);
    free(b);
    free(out);
    return rc;
}

static void test_math(void) {
    int bad = 0;
    nvk80_heap_reset(0);
    CHECK(run_op(0, 20000, &bad) == 0, "fdiv: as the host's division");
    CHECK(run_op(1, 20000, &bad) == 0, "fsqrt: as sqrtf");
    CHECK(run_op(2, 20000, &bad) == 0, "fexp: as BootAI's expf");
    CHECK(run_op(3, 20000, &bad) == 0, "fsilu: as BootAI's fast_silu");
}

static void test_shim(void) {
    board();
    fake_out_clear();
    CHECK(nvk80_gen(0) == 0 && nvk80_alloc(0, 4096) == 0, "before gr ctx: no heap");
    CHECK(nvk80_kernel(0, "fmath") == -1 && fake_out_has("run gpu gr N ctx first"), "before gr ctx: no kernels");
    nv_cmd("gr 0 ctx");
    uint32_t gen = nvk80_gen(0);
    CHECK(gen != 0, "a compute state");
    nvk80_ptr p1 = nvk80_alloc(0, 100), p2 = nvk80_alloc(0, 5000);
    /* the first after the QMD pool: 4 graphs x 512 QMDs x 256 bytes */
    CHECK(p1 == 0x30080000u && p2 == p1 + 0x1000u && nvk80_heap_used(0) == 0x3000u, "4 KB-aligned, one after another");
    uint32_t w[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, r[8] = { 0 };
    CHECK(nvk80_poke(0, p2 + 8u, w, 8) == 0 && nvk80_peek(0, p2 + 8u, r, 8) == 0 && !memcmp(w, r, sizeof w), "poke, peek");
    CHECK(nvk80_poke(0, p2 + 0x2000u - 4u, w, 2) == -1, "poke past the heap: refused");
    uint8_t up[5000], down[5000];
    for (int i = 0; i < 5000; i++) up[i] = (uint8_t)(i * 7 + 1);
    CHECK(nvk80_upload(0, p2, up, 5000) == 0 && nvk80_download(0, down, p2, 5000) == 0 && !memcmp(up, down, 5000),
          "upload, download: the same bytes");
    fake_out_clear();
    CHECK(nvk80_upload(0, p2 + 4u, up, 16) == -1 && fake_out_has("not in the heap"), "upload off a page: refused");
    CHECK(nvk80_upload(0, p2, up, 0x3000) == -1, "upload past the heap's top: refused");
    fake_out_clear();
    CHECK(nvk80_kernel(0, "nothing") == -1 && fake_out_has("no such kernel"), "an unknown kernel");
    int k = nvk80_kernel(0, "fmath");
    CHECK(k >= 0 && nvk80_kernel(0, "fmath") == k, "a kernel by name, loaded once");

    /* a graph of 3 nodes, in order: exp, then sqrt of that, then a division of the two */
    enum { N = 300 };
    float x[N], got[N];
    for (int i = 0; i < N; i++) x[i] = (float)(i - 150) * 0.37f;
    nvk80_ptr px = nvk80_alloc(0, N * 4u), pe = nvk80_alloc(0, N * 4u), ps = nvk80_alloc(0, N * 4u), pq = nvk80_alloc(0, N * 4u);
    CHECK(nvk80_upload(0, px, x, sizeof x) == 0, "graph input");
    int gi = nvk80_graph_new(0, 4);
    uint32_t grid[3] = { 2, 1, 1 };
    uint64_t a0[5] = { px, px, pe, N, 2 }, a1[5] = { pe, pe, ps, N, 1 }, a2[5] = { pe, ps, pq, N, 0 }, bad[4] = { px, px, pe, N };
    CHECK(gi >= 0 && nvk80_graph_add(0, gi, k, grid, a0, 5) == 0 && nvk80_graph_add(0, gi, k, grid, a1, 5) == 1 &&
          nvk80_graph_add(0, gi, k, grid, a2, 5) == 2, "three nodes");
    CHECK(nvk80_graph_add(0, gi, k, grid, bad, 4) == -1, "a node with too few arguments: refused");
    uint32_t launches0 = (uint32_t)fake_pgraph.launches;
    nvk80_time t;
    CHECK(nvk80_graph_run(0, gi, 0, &t) == 0 && t.launches == 3 && fake_pgraph.launches == (int)launches0 + 3,
          "the graph runs: three launches in one kick");
    int ok = nvk80_download(0, got, pq, sizeof got) == 0;
    for (int i = 0; i < N && ok; i++) {
        float e = fref_expf(x[i]);
        volatile float s = sqrtf(e), q = e / s;
        ok = fref_bits(got[i]) == fref_bits(q);
    }
    CHECK(ok, "each node saw the one before's output");
    CHECK(nvk80_graph_node_ns(0, gi, 1) > 0 && nvk80_graph_node_ns(0, gi, 2) > 0, "per-node times from the releases");
    /* a replay with new input, written by poke (what a token changes) */
    x[0] = 2.0f;
    CHECK(nvk80_poke(0, px, (const uint32_t *)(const void *)x, 1) == 0 && nvk80_graph_run(0, gi, 0, &t) == 0 &&
          fake_pgraph.launches == (int)launches0 + 6, "a second run: the same three launches");
    float g0;
    CHECK(nvk80_download(0, got, pq, sizeof got) == 0 && (g0 = fref_expf(2.0f), 1) &&
          fref_bits(got[0]) == fref_bits((volatile float){ g0 / sqrtf(g0) }), "the replay used the new input");
    fake_pgraph.hang = 1;   /* a grid that never finishes: the last release left from the run before must not count */
    fake_out_clear();
    CHECK(nvk80_graph_run(0, gi, 1000, &t) == -1 && fake_out_has("never finished"), "a hung replay is seen, not the old release");
    fake_pgraph.hang = 0;
    int ids[NVK80_GRAPHS], used = 0;
    for (int i = 0; i < NVK80_GRAPHS; i++) used += (ids[i] = nvk80_graph_new(0, 1)) >= 0;
    CHECK(used == NVK80_GRAPHS - 1, "four graphs a die");
    for (int i = 0; i < NVK80_GRAPHS; i++) if (ids[i] >= 0) nvk80_graph_free(0, ids[i]);
    test_math();
    /* a new compute state: the heap is empty, kernels and graphs are gone */
    nv_cmd("gr 0 ctx");
    CHECK(nvk80_gen(0) != gen && nvk80_heap_used(0) == 0, "a new gr ctx empties the heap");
    CHECK(nvk80_graph_run(0, gi, 0, &t) == -1, "an old graph is refused");
    int bad2 = 0;
    CHECK(run_op(0, 512, &bad2) == 0, "and the kernels load again");
}

int main(void) {
    test_shim();
    printf("nv fmath tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
