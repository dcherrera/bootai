/*
 * nv_compute.c — the driver's compute calls for its host (nvk80.h): data in and out through the copy
 * engine, our kernels launched on the die
 *
 * Data lives in a VRAM region after the arena (NV_DATA_PA, NV_DATA_BYTES), mapped into the channels'
 * VM at NV_DATA_VA once per kernel state (after each `gpu gr N ctx` the arena and the VM are new).
 * Host arrays go through one DMA staging buffer per die (NV_STAGE_BYTES) and the copy engine: the
 * CE copies whole 4 KB pages (1 MB lines above 1 MB), so each buffer in the region is rounded up to
 * a page and a copy to the page past its end. Every call lays its buffers out from the region's start.
 */

#include "nv_internal.h"
#include "matvec_q8.h"   /* nvkb_matvec_q8: kepas's NVKB image of kernels/matvec_q8.kas */

#define NV_STAGE_BYTES 0x00400000u
#define MV_ROWS_PER_CTA 64u
#define MV_MAX_COLS     3072u   /* the kernel's 12 KB of shared memory */

static uint8_t *g_stage[NV_MAX_GPUS];
static uint64_t g_stage_pa[NV_MAX_GPUS];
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

static uint64_t page_up(uint64_t n) { return (n + 0xfffu) & ~(uint64_t)0xfffu; }

/* the data region in the channels' VM, once per kernel state */
static int data_ready(const nv_gpu *g, nv_kernel *k) {
    if (nv_kernel_ready(g, k) != 0) return -1;
    if (k->data_gen == k->gen) return 0;
    if (nv_vm_map(g, &nv_fifo_of(g)->vm, NV_DATA_VA, NV_DATA_PA, NV_DATA_BYTES, 0) != 0 ||
        nv_vm_flush(g, &nv_fifo_of(g)->vm, 0) != 0)
        return -1;
    k->data_gen = k->gen;
    return 0;
}

/* host <-> region offset, bytes, through the staging buffer; dir 1 = to the die. 0 ok */
static int copy(const nv_gpu *g, nv_ce *ce, uint64_t off, void *host, uint64_t bytes, int dir) {
    int die = (int)(g - g_nv.gpu);
    uint8_t *h = host;
    for (uint64_t done = 0; done < bytes;) {
        uint64_t len = bytes - done > NV_STAGE_BYTES ? NV_STAGE_BYTES : bytes - done, pad = page_up(len);
        uint64_t mb = len >= 0x100000u ? (len & ~(uint64_t)0xfffffu) : 0;
        if (dir) {
            for (uint64_t i = 0; i < len; i++) g_stage[die][i] = h[done + i];
            for (uint64_t i = len; i < pad; i++) g_stage[die][i] = 0;
        }
        uint64_t va = NV_DATA_PA + off + done, pa = g_stage_pa[die];
        if (mb && nv_ce_copy(g, ce, dir ? va : pa, dir ? NV_CE_VRAM : NV_CE_HOST, dir ? pa : va,
                             dir ? NV_CE_HOST : NV_CE_VRAM, mb, 2000000u) != 0)
            return -1;
        if (pad > mb && nv_ce_copy(g, ce, dir ? va + mb : pa + mb, dir ? NV_CE_VRAM : NV_CE_HOST,
                                   dir ? pa + mb : va + mb, dir ? NV_CE_HOST : NV_CE_VRAM, pad - mb, 2000000u) != 0)
            return -1;
        if (!dir)
            for (uint64_t i = 0; i < len; i++) h[done + i] = g_stage[die][i];
        done += len;
    }
    return 0;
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
    uint64_t wb = page_up((uint64_t)rows * cols), sb = page_up(rows * 4ull), xb = page_up(cols * 4ull);
    if (wb + 2 * sb + xb > NV_DATA_BYTES) return say("matvec_q8: larger than the data region");
    nv_pramin_forget(g);
    if (data_ready(g, k) != 0) return say("no VRAM for the kernel state or the data region");
    if (g_mv[die].gen != k->gen) {
        int rc = nv_kmod_load(g, k, &g_mv[die], nvkb_matvec_q8, sizeof nvkb_matvec_q8);
        if (rc != NV_KBIN_OK) return say(nv_kbin_why(rc));
        if (g_pk[die]) {
            uint32_t i = g_pk[die] - 1u;
            uint64_t at = k->code + g_mv[die].code_at + 64u * (i / 7u) + 8u + 8u * (i % 7u);
            nv_vram_wr32(g, at, g_pw[die][0]);
            nv_vram_wr32(g, at + 4u, g_pw[die][1]);
            say("matvec_q8: debug patch: instruction K replaced");
        }
    }
    if (!g_stage[die] && !(g_stage[die] = nv_dma_alloc(NV_STAGE_BYTES, &g_stage_pa[die]))) return say("no DMA memory");
    nv_ce *ce = nv_ce_up(g);
    if (!ce) return say("the copy engine did not come up");
    uint64_t ow = 0, os = wb, ox = os + sb, oo = ox + xb;
    uint64_t t0 = nv_ptimer_ns(g);
    if (copy(g, ce, ow, (void *)(uintptr_t)w, (uint64_t)rows * cols, 1) || copy(g, ce, os, (void *)(uintptr_t)scales, rows * 4ull, 1) ||
        copy(g, ce, ox, (void *)(uintptr_t)x, cols * 4ull, 1) ||
        copy(g, ce, oo, out, rows * 4ull, 1))   /* out as the caller filled it: a grid that writes nothing shows */
        return say("matvec_q8: upload failed");
    uint64_t t1 = nv_ptimer_ns(g);
    nv_pramin_forget(g);
    nv_klaunch l;
    for (uint32_t i = 0; i < sizeof l; i++) ((uint8_t *)&l)[i] = 0;
    l.grid[0] = (rows + MV_ROWS_PER_CTA - 1u) / MV_ROWS_PER_CTA;
    l.grid[1] = l.grid[2] = 1;
    l.arg[0] = NV_DATA_VA + ow;
    l.arg[1] = NV_DATA_VA + os;
    l.arg[2] = NV_DATA_VA + ox;
    l.arg[3] = NV_DATA_VA + oo;
    l.arg[4] = rows;
    l.arg[5] = cols;
    l.nargs = 6;
    l.launches = launches;
    l.timeout_us = 4000000u;
    if (nv_kmod_launch(g, r, k, &g_mv[die], &l) != 0) {
        if (l.stage != NV_KERNEL_WAIT) return say("matvec_q8: launch refused");
        nv_puts("  gpu: matvec_q8: the grid never finished; GR intr 0x400100 ");
        nv_put_hex(nv_rd32(g, 0x400100), 8);
        nv_puts(" trap 0x400108 ");
        nv_put_hex(nv_rd32(g, 0x400108), 8);
        nv_puts(" GPCs 0x400118 ");
        nv_put_hex(nv_rd32(g, 0x400118), 8);
        nv_puts(" GPC0 TPC0 warp error 0x504648 ");
        nv_put_hex(nv_rd32(g, 0x504648), 8);
        nv_puts("\r\n");
        return -1;
    }
    if (copy(g, ce, oo, out, rows * 4ull, 0)) return say("matvec_q8: readback failed");
    if (t) {
        t->upload_ns = t1 - t0;
        t->kick_ns = l.ns;
        t->launches = launches;
        t->launch_ns = launches > 1 && l.ts[launches - 1] > l.ts[0] ? (l.ts[launches - 1] - l.ts[0]) / (launches - 1u) : 0;
        t->bytes = (uint64_t)rows * cols + rows * 8ull + cols * 4ull;
    }
    return 0;
}
