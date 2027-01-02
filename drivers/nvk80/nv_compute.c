/*
 * nv_compute.c — nvk80_matvec_q8 (nvk80.h): one Q8 matvec on the die, its data through the compute
 * heap (nv_shim.c) and the copy engine, timed over up to 16 launches in one kick
 *
 * Its buffers are allocated above whatever the heap holds and given back after the call.
 */

#include "nv_internal.h"
#include "nvk80.h"
#include "matvec_q8.h"   /* nvkb_matvec_q8: kepas's NVKB image of kernels/matvec_q8.kas */

#define MV_ROWS_PER_CTA 64u
#define MV_MAX_COLS     3072u   /* the kernel's 12 KB of shared memory */

static nv_kmod  g_mv[NV_MAX_GPUS];
static uint32_t g_pk[NV_MAX_GPUS];         /* debug: an instruction index (sched words not counted) to replace; 0 = none */
static uint32_t g_pw[NV_MAX_GPUS][2];      /* its new word, low then high */

/* `gpu gr N mvpatch K LO HI`: the next matvec loads with instruction K replaced by the word HI:LO (e.g.
 * an exit, 0x18000000 0x001c003c, to find which instruction the die refuses); K = 0 turns it off */
void nv_mv_patch(int die, uint32_t k, uint32_t lo, uint32_t hi) {
    g_pk[die] = k;
    g_pw[die][0] = lo;
    g_pw[die][1] = hi;
    g_mv[die].gen = 0;
}

static int say(const char *s) {
    nv_puts("  gpu: ");
    nv_puts(s);
    nv_puts("\r\n");
    return -1;
}

int nvk80_ready(int die) {
    if (die < 0 || die >= g_nv.ngpu) return say("no such die");
    if (!nv_chip_ok(&g_nv.gpu[die], 0)) return say("BAR0 not reachable");
    if (!nv_grctx_of(&g_nv.gpu[die])->ready) return say("no compute channel: run gpu gr N ctx first");
    return 0;
}

int nvk80_matvec_q8(int die, const int8_t *w, const float *scales, const float *x, float *out,
                    uint32_t rows, uint32_t cols, uint32_t launches, nvk80_time *t) {
    if (nvk80_ready(die) != 0) return -1;
    const nv_gpu *g = &g_nv.gpu[die];
    nv_grctx *r = nv_grctx_of(g);
    nv_kernel *k = nv_kernel_of(g);
    if (!rows || !cols || cols % 4u || cols > MV_MAX_COLS || launches < 1 || launches > NV_KLAUNCH_MAX)
        return say("matvec_q8: rows >= 1, cols a multiple of 4 up to 3072, 1..16 launches");
    nv_pramin_forget(g);
    if (nvk80_gen(die) == 0) return say("no VRAM for the kernel state");
    uint64_t mark = nvk80_heap_mark(die);
    nvk80_ptr pw = nvk80_alloc(die, (uint64_t)rows * cols), ps = nvk80_alloc(die, rows * 4ull);
    nvk80_ptr px = nvk80_alloc(die, cols * 4ull), po = nvk80_alloc(die, rows * 4ull);
    int rc = -1;
    if (!pw || !ps || !px || !po) { say("matvec_q8: larger than the heap"); goto out; }
    if (g_mv[die].gen != k->gen) {
        int lr = nv_kmod_load(g, k, &g_mv[die], nvkb_matvec_q8, sizeof nvkb_matvec_q8);
        if (lr != NV_KBIN_OK) { say(nv_kbin_why(lr)); goto out; }
        if (g_pk[die]) {
            uint32_t i = g_pk[die] - 1u;
            uint64_t at = k->code + g_mv[die].code_at + 64u * (i / 7u) + 8u + 8u * (i % 7u);
            nv_vram_wr32(g, at, g_pw[die][0]);
            nv_vram_wr32(g, at + 4u, g_pw[die][1]);
            say("matvec_q8: debug patch: instruction K replaced");
        }
    }
    uint64_t t0 = nv_ptimer_ns(g);
    if (nvk80_upload(die, pw, w, (uint64_t)rows * cols) || nvk80_upload(die, ps, scales, rows * 4ull) ||
        nvk80_upload(die, px, x, cols * 4ull) ||
        nvk80_upload(die, po, out, rows * 4ull)) {   /* out as the caller filled it: a grid that writes nothing shows */
        say("matvec_q8: upload failed");
        goto out;
    }
    uint64_t t1 = nv_ptimer_ns(g);
    nv_pramin_forget(g);
    nv_klaunch l;
    for (uint32_t i = 0; i < sizeof l; i++) ((uint8_t *)&l)[i] = 0;
    l.grid[0] = (rows + MV_ROWS_PER_CTA - 1u) / MV_ROWS_PER_CTA;
    l.grid[1] = l.grid[2] = 1;
    l.arg[0] = pw;
    l.arg[1] = ps;
    l.arg[2] = px;
    l.arg[3] = po;
    l.arg[4] = 0;      /* add: none */
    l.arg[5] = rows;
    l.arg[6] = cols;
    l.nargs = 7;
    l.launches = launches;
    l.timeout_us = 4000000u;
    if (nv_kmod_launch(g, r, k, &g_mv[die], &l) != 0) {
        if (l.stage != NV_KERNEL_WAIT) { say("matvec_q8: launch refused"); goto out; }
        nv_puts("  gpu: matvec_q8: the grid never finished; GR intr 0x400100 ");
        nv_put_hex(nv_rd32(g, 0x400100), 8);
        nv_puts(" trap 0x400108 ");
        nv_put_hex(nv_rd32(g, 0x400108), 8);
        nv_puts(" GPCs 0x400118 ");
        nv_put_hex(nv_rd32(g, 0x400118), 8);
        nv_puts(" GPC0 TPC0 warp error 0x504648 ");
        nv_put_hex(nv_rd32(g, 0x504648), 8);
        nv_puts("\r\n");
        goto out;
    }
    if (nvk80_download(die, out, po, rows * 4ull)) { say("matvec_q8: readback failed"); goto out; }
    if (t) {
        t->upload_ns = t1 - t0;
        t->kick_ns = l.ns;
        t->launches = launches;
        t->launch_ns = launches > 1 && l.ts[launches - 1] > l.ts[0] ? (l.ts[launches - 1] - l.ts[0]) / (launches - 1u) : 0;
        t->bytes = (uint64_t)rows * cols + rows * 8ull + cols * 4ull;
    }
    rc = 0;
out:
    nvk80_heap_release(die, mark);
    return rc;
}
