/*
 * nv_gr.c — a graphics/compute context made by our FECS, and the compute class running on it
 *
 *   gpu gr N ctx        ctxctl (our gk110 FECS/GPCCS microcode), then a channel made current on
 *                       FECS (HUB_SET_CHAN) and unloaded (a faked context switch with no next
 *                       channel), so FECS saves the engine's state into the channel's context
 *                       buffer: the image every later GR channel starts from
 *   gpu gr N compute    that context bound to a channel on GR's runlist: KEPLER_COMPUTE_B
 *                       (0xa1c0) SET_REPORT_SEMAPHORE writes a value into VRAM, read back
 *
 * The host side of nouveau's internal-microcode path (engine/gr/ctxgf100.c gf100_grctx_generate,
 * MIT): FE power forced on and back to auto, SCC RAM init, context pointer at instance + 0x210
 * (VA | 4), HUB_SET_CHAN = FECS FIFO command 1 with 0x80000000 | instance >> 12 (done when
 * CC_SCRATCH0 bit 31 comes back), the unload by clearing CHAN_NEXT (0x409b04) bit 31 and raising
 * FECS's CHSW interrupt (0x409000 = 0x100), done when CHAN_ADDR (0x409b00) bit 31 clears.
 * The compute method numbers are NVIDIA's open-gpu-doc cla1c0.h (MIT).
 *
 * That code's notice (Copyright 2010, 2012 Red Hat Inc.):
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include "nv_internal.h"

#define FE_PWR_MODE    0x404170
#define SCC_RAM_INIT   0x40802c
#define FECS_SCRATCH0  0x409800
#define FECS_SCRATCH0_CLR 0x409840
#define FECS_FIFO_DATA 0x409500
#define FECS_FIFO_CMD  0x409504
#define FECS_CHAN_ADDR 0x409b00
#define FECS_CHAN_NEXT 0x409b04
#define FECS_INTR_SET  0x409000
#define CB_RESERVED    0x80000u   /* nouveau's room for the global context buffers before the image */
#define SUBC_COMPUTE   1
#define COMPUTE_CLASS  0xa1c0u

static nv_grctx g_grctx[NV_MAX_GPUS];

nv_grctx *nv_grctx_of(const nv_gpu *g) { return &g_grctx[g - g_nv.gpu]; }

/* the tail of nouveau's gf100_gr_init: PGRAPH enabled, interrupts and exceptions reported */
static const uint32_t GR_ENABLE[][2] = {
    { 0x400500, 0x00010001 }, { 0x400100, 0xffffffff }, { 0x40013c, 0xffffffff }, { 0x400124, 0x00000002 },
    { 0x404000, 0xc0000000 }, { 0x404600, 0xc0000000 }, { 0x408030, 0xc0000000 }, { 0x406018, 0xc0000000 },
    { 0x404490, 0xc0000000 }, { 0x405840, 0xc0000000 }, { 0x405844, 0x00ffffff }, { 0x400108, 0xffffffff },
    { 0x400138, 0xffffffff }, { 0x400118, 0xffffffff }, { 0x400130, 0xffffffff },
};
#define GR_ENABLE_N (sizeof(GR_ENABLE) / sizeof(GR_ENABLE[0]))

/* nouveau gf100_gr_init_gpc_mmu + init_num_active_ltcs: the GPC MMU told what the FB MMU uses */
static int gpc_mmu(const nv_gpu *g, nv_grctx *r) {
    if (!r->mmu_wr) {
        r->mmu_wr = nv_vram_alloc(g, 0x20000, 0x1000);   /* nouveau: 1 << big-page shift each */
        r->mmu_rd = nv_vram_alloc(g, 0x20000, 0x1000);
        if (!r->mmu_wr || !r->mmu_rd) return -1;
    }
    uint32_t ltcs = nv_rd32(g, 0x100800);
    if (nv_pri_err(ltcs)) return -1;
    return nv_wr32(g, 0x418880, nv_rd32(g, NV_MMU_CTRL) & 1u) || nv_wr32(g, 0x4188a4, 0x03000000) ||
           nv_wr32(g, 0x418888, 0) || nv_wr32(g, 0x41888c, 0) || nv_wr32(g, 0x418890, 0) ||
           nv_wr32(g, 0x418894, 0) || nv_wr32(g, 0x4188b4, (uint32_t)(r->mmu_wr >> 8)) ||
           nv_wr32(g, 0x4188b8, (uint32_t)(r->mmu_rd >> 8)) || nv_wr32(g, 0x4188ac, ltcs) ? -1 : 0;
}

int nv_gr_reg(uint32_t off) {
    if (off == FE_PWR_MODE || off == SCC_RAM_INIT) return 1;
    if ((off >= 0x418880 && off <= 0x418894) || (off >= 0x4188a4 && off <= 0x4188b8)) return 1;
    for (uint32_t i = 0; i < GR_ENABLE_N; i++)
        if (GR_ENABLE[i][0] == off) return 1;
    return 0;
}

static int wait_set(const nv_gpu *g, uint32_t off, uint32_t bit, uint32_t us) {
    for (uint32_t t = 0; t < us; t += 10) {
        if (nv_rd32(g, off) & bit) return 0;
        nv_stall_us(10);
    }
    return -1;
}

/* FECS FIFO command (hub.fuc main loop): 0 when it reports done in SCRATCH0 bit 31 */
static int fecs_cmd(const nv_gpu *g, uint32_t cmd, uint32_t data) {
    if (nv_wr32(g, FECS_SCRATCH0_CLR, 0x80000000u) || nv_wr32(g, FECS_FIFO_DATA, data) ||
        nv_wr32(g, FECS_FIFO_CMD, cmd)) return -1;
    return wait_set(g, FECS_SCRATCH0, 0x80000000u, 2000000) ? -2 : 0;
}

/* The context image, saved by FECS from the engine as ctxctl left it. r->stage says how far it got. */
int nv_gr_golden(const nv_gpu *g, nv_grctx *r) {
    nv_fifo *f = nv_fifo_of(g);
    for (uint32_t i = 0; i < sizeof(*r); i++) ((uint8_t *)r)[i] = 0;
    r->stage = NV_GRCTX_FIFO;
    if (nv_fifo_init(g) != 0) return -1;
    const nv_topdev *gr = nv_top_find(&f->top, NV_TOP_GR);
    if (!gr || gr->runl < 0) return -1;
    r->stage = NV_GRCTX_CTXCTL;
    nv_ctxctl_result cr;
    if (nv_ctxctl_run(g, 10000000u, &cr) != 0 || cr.stage != NV_CTX_OK || !cr.ctx_size ||
        cr.ctx_size > NV_ARENA_SIZE / 4) return -1;
    r->size = cr.ctx_size;
    if (gpc_mmu(g, r) != 0) return -1;
    for (uint32_t i = 0; i < GR_ENABLE_N; i++)
        if (nv_wr32(g, GR_ENABLE[i][0], GR_ENABLE[i][1])) return -1;

    r->stage = NV_GRCTX_FE;
    if (nv_wr32(g, FE_PWR_MODE, 0x12) || nv_poll(g, FE_PWR_MODE, 0x10, 0, 2000000, 0) ||
        nv_wr32(g, FE_PWR_MODE, 0x10) || nv_poll(g, FE_PWR_MODE, 0x10, 0, 2000000, 0) ||
        nv_wr32(g, SCC_RAM_INIT, 1)) return -1;

    r->stage = NV_GRCTX_ALLOC;
    r->data = nv_vram_alloc(g, CB_RESERVED + r->size, 0x1000);
    if (!r->data || nv_chan_new(g, 3, gr->runl, &r->chan) != 0) return -1;
    r->image = r->data + CB_RESERVED;
    uint64_t va = nv_arena_va(r->image);
    nv_vram_wr32(g, r->chan->inst + 0x210, (uint32_t)va | 4u);
    nv_vram_wr32(g, r->chan->inst + 0x214, (uint32_t)(va >> 32));
    if (nv_bar_flush(g) != 0) return -1;   /* the image starts zeroed (nv_vram_alloc), as nouveau's */

    r->stage = NV_GRCTX_SET_CHAN;
    if (fecs_cmd(g, 1, 0x80000000u | (uint32_t)(r->chan->inst >> 12)) != 0) return -1;
    r->chan_addr = nv_rd32(g, FECS_CHAN_ADDR);

    r->stage = NV_GRCTX_SAVE;
    if (nv_wr32(g, FECS_CHAN_NEXT, nv_rd32(g, FECS_CHAN_NEXT) & ~0x80000000u) ||
        nv_wr32(g, FECS_INTR_SET, 0x100)) return -1;
    if (nv_poll(g, FECS_CHAN_ADDR, 0x80000000u, 0, 2000000, &r->chan_after) != 0) return -1;
    for (uint32_t o = 0; o < r->size; o += 4)
        if (nv_vram_rd32(g, r->image + o) != 0) r->written++;
    for (uint32_t i = 0; i < NV_GRCTX_HEAD; i++) r->head[i] = nv_vram_rd32(g, r->image + 0x100 + i * 4u);
    /* the header is the host's (gf100_gr_chan_bind; FECS's save leaves it alone): word 0 = per-channel
     * MMIO list pairs, word 1 = its VA >> 8, applied on the context's first load. Zero (the image
     * came zeroed): no list yet. */
    r->stage = NV_GRCTX_OK;
    r->ready = 1;
    return 0;
}

static void bind_class(nv_grctx *r, uint32_t *w, uint32_t *n) {
    if (r->bound_class) return;
    w[(*n)++] = NV_PB_INC(SUBC_COMPUTE, 0x000, 1);
    w[(*n)++] = COMPUTE_CLASS;
    r->bound_class = 1;
}

/* KEPLER_COMPUTE_B inline to memory: one word from the push buffer to dst (pitch layout).
 * 0 = the value landed. */
int nv_gr_compute_i2m(const nv_gpu *g, nv_grctx *r, uint64_t dst, uint32_t value) {
    uint32_t w[16], n = 0;
    uint64_t va = nv_arena_va(dst);
    bind_class(r, w, &n);
    w[n++] = NV_PB_INC(SUBC_COMPUTE, 0x180, 5);
    w[n++] = 4;                              /* LINE_LENGTH_IN: bytes */
    w[n++] = 1;                              /* LINE_COUNT */
    w[n++] = (uint32_t)(va >> 32) & 0xFFu;   /* OFFSET_OUT_UPPER */
    w[n++] = (uint32_t)va;                   /* OFFSET_OUT */
    w[n++] = 4;                              /* PITCH_OUT */
    w[n++] = NV_PB_INC(SUBC_COMPUTE, 0x1b0, 2);
    w[n++] = 0x00001001u;                    /* LAUNCH_DMA: PITCH, one-word struct (as Mesa nve4 uploads) */
    w[n++] = value;                          /* LOAD_INLINE_DATA */
    if (nv_chan_push(g, r->chan, w, n) != 0 || nv_chan_kick(g, r->chan) != 0) return -1;
    return nv_vram_wait(g, dst, value, 1000000, 0);
}

/* KEPLER_COMPUTE_B on the context's channel: a one-word report semaphore. 0 = the value landed. */
int nv_gr_compute_sem(const nv_gpu *g, nv_grctx *r, uint64_t sem, uint32_t value) {
    uint32_t w[12], n = 0;
    uint64_t va = nv_arena_va(sem);
    bind_class(r, w, &n);
    w[n++] = NV_PB_INC(SUBC_COMPUTE, 0x1b00, 4);
    w[n++] = (uint32_t)(va >> 32) & 0xFFu;   /* SET_REPORT_SEMAPHORE_A: upper */
    w[n++] = (uint32_t)va;                   /* B: lower */
    w[n++] = value;                          /* C: payload */
    w[n++] = 0x10000000u;                    /* D: RELEASE, STRUCTURE_SIZE ONE_WORD */
    if (nv_chan_push(g, r->chan, w, n) != 0 || nv_chan_kick(g, r->chan) != 0) return -1;
    return nv_vram_wait(g, sem, value, 1000000, 0);
}

/* ---- the commands ---- */

static void hx(const char *k, uint64_t v, int digits) {
    nv_puts(k);
    nv_puts("0x");
    nv_put_hex(v, digits);
}

static void put_gr_state(const nv_gpu *g) {
    hx("    FECS CHAN_ADDR ", nv_rd32(g, FECS_CHAN_ADDR), 8);
    hx(" CHAN_NEXT ", nv_rd32(g, FECS_CHAN_NEXT), 8);
    hx(" SCRATCH0 ", nv_rd32(g, FECS_SCRATCH0), 8);
    hx(" trace ", nv_rd32(g, 0x40981c), 8);
    hx(" SCRATCH6 ", nv_rd32(g, 0x409818), 8);
    hx("\r\n    GR status 0x400700 ", nv_rd32(g, 0x400700), 8);
    hx(" intr 0x400100 ", nv_rd32(g, 0x400100), 8);
    hx(" trapped 0x400704 ", nv_rd32(g, 0x400704), 8);
    hx(" 0x400708 ", nv_rd32(g, 0x400708), 8);
    hx(" engine0 0x2640 ", nv_rd32(g, 0x002640), 8);
    hx("\r\n    0x400500 ", nv_rd32(g, 0x400500), 8);
    hx(" FE 0x404000 ", nv_rd32(g, 0x404000), 8);
    hx(" 0x400108 ", nv_rd32(g, 0x400108), 8);
    hx(" obj0 0x404200 ", nv_rd32(g, 0x404200), 8);
    hx(" obj1 ", nv_rd32(g, 0x404204), 8);
    hx("\r\n    GPC MMU 0x418880 ", nv_rd32(g, 0x418880), 8);
    hx(" LTCs 0x4188ac ", nv_rd32(g, 0x4188ac), 8);
    hx(" code 0x400110 ", nv_rd32(g, 0x400110), 8);
    nv_puts("\r\n");
}

static const char *stage_name(int s) {
    switch (s) {
    case NV_GRCTX_FIFO: return "PFIFO init / no GR in PTOP";
    case NV_GRCTX_CTXCTL: return "ctxctl (run gpu gr N pgob first)";
    case NV_GRCTX_FE: return "FE power mode / SCC RAM init";
    case NV_GRCTX_ALLOC: return "arena or channel";
    case NV_GRCTX_SET_CHAN: return "HUB_SET_CHAN never done";
    case NV_GRCTX_SAVE: return "the unload (save) never finished";
    default: return "ok";
    }
}

static int cmd_ctx(const nv_gpu *g) {
    nv_grctx *r = nv_grctx_of(g);
    int rc = nv_gr_golden(g, r);
    if (r->size) {
        hx("    ctxctl ready: context image ", r->size, 5);
        nv_puts(" bytes\r\n");
    }
    if (rc) {
        nv_puts("    GR context FAILED at: ");
        nv_puts(stage_name(r->stage));
        nv_puts("\r\n");
        put_gr_state(g);
        return -1;
    }
    hx("    channel 3 inst ", r->chan->inst, 10);
    hx(", context at VA ", nv_arena_va(r->image), 10);
    hx("; HUB_SET_CHAN: CHAN_ADDR ", r->chan_addr, 8);
    hx(", after the unload ", r->chan_after, 8);
    nv_puts("\r\n    image: ");
    nv_put_dec(r->written);
    nv_puts(" of ");
    nv_put_dec(r->size / 4u);
    nv_puts(" words written by FECS; at +0x100:");
    for (int i = 0; i < NV_GRCTX_HEAD; i++) {
        nv_puts(i % 8 ? " " : "\r\n     ");
        nv_put_hex(r->head[i], 8);
    }
    nv_puts(r->written ? "\r\n    GR context OK: FECS saved the engine into our buffer\r\n"
                       : "\r\n    GR context FAILED: FECS wrote nothing\r\n");
    return r->written ? 0 : -1;
}

static void cmd_compute(const nv_gpu *g) {
    nv_grctx *r = nv_grctx_of(g);
    if (!r->ready && cmd_ctx(g) != 0) return;
    uint64_t sem = nv_vram_alloc(g, 0x1000, 0x1000);
    if (!sem) { nv_puts("    arena full\r\n"); return; }
    nv_vram_wr32(g, sem, 0xdeaddeadu);
    nv_vram_wr32(g, sem + 0x100, 0xdeaddeadu);
    int i2m = nv_gr_compute_i2m(g, r, sem + 0x100, 0x12345678u);
    hx("    KEPLER_COMPUTE_B inline to memory: ", nv_vram_rd32(g, sem + 0x100), 8);
    nv_puts(i2m ? " (wanted 0x12345678)\r\n" : " = expected\r\n");
    int bad = 0;
    for (uint32_t i = 0; i < 2 && !bad; i++) {
        uint32_t v = 0xc0de0000u + i;
        bad = nv_gr_compute_sem(g, r, sem, v);
        hx("    KEPLER_COMPUTE_B report semaphore: ", nv_vram_rd32(g, sem), 8);
        nv_puts(bad ? " (wanted " : " = expected\r\n");
        if (bad) { nv_put_hex(v, 8); nv_puts(")\r\n"); }
    }
    put_gr_state(g);
    nv_puts(i2m ? "    COMPUTE FAILED: inline to memory did not land\r\n" :
            bad ? "    COMPUTE PARTIAL: inline to memory landed; the report semaphore did not\r\n"
                : "    COMPUTE OK: the graphics engine ran our compute-class methods on our context\r\n");
}

void nv_cmd_grctx(int die, int compute) {
    const nv_gpu *g = &g_nv.gpu[die];
    nv_chipinfo ci;
    if (!nv_chip_ok(g, 0)) { nv_puts("  gpu: BAR0 not reachable\r\n"); return; }
    nv_pramin_forget(g);
    nv_chip_read(g, &ci);
    if (!ci.posted) { nv_puts("  gpu: not POSTed: run gpu devinit N run first\r\n"); return; }
    if (compute) cmd_compute(g);
    else cmd_ctx(g);
}
