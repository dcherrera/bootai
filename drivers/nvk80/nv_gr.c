/*
 * nv_gr.c — a graphics/compute context made by our FECS, and the compute class running on it
 *
 *   gpu gr N ctx        the golden context: PGRAPH reset, GR init (nv_grinit.c), ctxctl (our gk110
 *                       FECS/GPCCS microcode), a channel made current on FECS (HUB_SET_CHAN), grctx
 *                       main written into the engine, then unloaded (a faked context switch with no
 *                       next channel), so FECS saves the engine into our buffer; then a compute
 *                       channel whose context is a copy of it with its own MMIO list
 *   gpu gr N compute    that channel on GR's runlist: KEPLER_COMPUTE_B (0xa1c0) inline-to-memory
 *                       and SET_REPORT_SEMAPHORE write values into VRAM, read back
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
#define FECS_RED_SWITCH 0x409614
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
#define GOLDEN_CHID    3
#define COMPUTE_CHID   4

static nv_grctx g_grctx[NV_MAX_GPUS];

nv_grctx *nv_grctx_of(const nv_gpu *g) { return &g_grctx[g - g_nv.gpu]; }

int nv_gr_reg(uint32_t off) { return nv_grinit_reg(off); }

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

/* gf100_grctx_generate's start: FE power forced on, FECS's units reset (gf100_gr_fecs_reset),
 * FE power back to auto, SCC RAM init */
static int fe_reset(const nv_gpu *g) {
    if (nv_wr32(g, FE_PWR_MODE, 0x12) || nv_poll(g, FE_PWR_MODE, 0x10, 0, 2000000, 0) ||
        nv_wr32(g, FECS_RED_SWITCH, 0x70)) return -1;
    nv_stall_us(10);
    if (nv_wr32(g, FECS_RED_SWITCH, nv_rd32(g, FECS_RED_SWITCH) | 0x700u)) return -1;
    nv_stall_us(10);
    (void)nv_rd32(g, FECS_RED_SWITCH);
    return nv_wr32(g, FE_PWR_MODE, 0x10) || nv_poll(g, FE_PWR_MODE, 0x10, 0, 2000000, 0) ||
           nv_wr32(g, SCC_RAM_INIT, 1) ? -1 : 0;
}

static void set_ctx_ptr(const nv_gpu *g, const nv_chan *c, uint64_t image) {
    uint64_t va = nv_arena_va(image);
    nv_vram_wr32(g, c->inst + 0x210, (uint32_t)va | 4u);
    nv_vram_wr32(g, c->inst + 0x214, (uint32_t)(va >> 32));
}

/* The golden context as nouveau makes it (gf100_gr_init, then gf100_grctx_generate): PGRAPH reset,
 * GR init lists, our microcode, a channel made current on FECS, grctx main written into the
 * engine, then FECS's save into our buffer. r->stage says how far it got. */
int nv_gr_golden(const nv_gpu *g, nv_grctx *r) {
    nv_fifo *f = nv_fifo_of(g);
    for (uint32_t i = 0; i < sizeof(*r); i++) ((uint8_t *)r)[i] = 0;
    r->stage = NV_GRCTX_FIFO;
    if (nv_fifo_init(g) != 0) return -1;
    const nv_topdev *gr = nv_top_find(&f->top, NV_TOP_GR);
    if (!gr || gr->runl < 0) return -1;
    r->stage = NV_GRCTX_TOPO;
    if (nv_gr_reset(g) != 0 || nv_gr_topo(g, &r->topo) != 0) return -1;
    r->stage = NV_GRCTX_INIT;
    if (nv_gr_hw_init(g, r) != 0) return -1;
    r->stage = NV_GRCTX_CTXCTL;
    nv_ctxctl_result cr;
    if (nv_ctxctl_start(g, 10000000u, &cr) != 0 || cr.stage != NV_CTX_OK || !cr.ctx_size ||
        cr.ctx_size > NV_ARENA_SIZE / 4) return -1;
    r->size = cr.ctx_size;

    r->stage = NV_GRCTX_FE;
    if (fe_reset(g) != 0) return -1;

    r->stage = NV_GRCTX_ALLOC;
    r->data = nv_vram_alloc(g, CB_RESERVED + r->size, 0x1000);
    r->pagepool = nv_vram_alloc(g, NV_GR_PAGEPOOL_SIZE, 0x1000);
    r->bundle = nv_vram_alloc(g, NV_GR_BUNDLE_SIZE, 0x1000);
    r->attrib = nv_vram_alloc(g, nv_grctx_attrib_size(&r->topo), 0x1000);
    if (!r->data || !r->pagepool || !r->bundle || !r->attrib ||
        nv_chan_new(g, GOLDEN_CHID, gr->runl, &r->chan) != 0) return -1;
    r->image = r->data + CB_RESERVED;
    set_ctx_ptr(g, r->chan, r->image);
    if (nv_bar_flush(g) != 0) return -1;   /* the image starts zeroed (nv_vram_alloc), as nouveau's */

    r->stage = NV_GRCTX_SET_CHAN;
    if (fecs_cmd(g, 1, 0x80000000u | (uint32_t)(r->chan->inst >> 12)) != 0) return -1;
    r->chan_addr = nv_rd32(g, FECS_CHAN_ADDR);

    r->stage = NV_GRCTX_MAIN;
    if (nv_grctx_main(g, r) != 0) return -1;

    r->stage = NV_GRCTX_SAVE;
    if (nv_wr32(g, FECS_CHAN_NEXT, nv_rd32(g, FECS_CHAN_NEXT) & ~0x80000000u) ||
        nv_wr32(g, FECS_INTR_SET, 0x100)) return -1;
    if (nv_poll(g, FECS_CHAN_ADDR, 0x80000000u, 0, 2000000, &r->chan_after) != 0) return -1;
    for (uint32_t o = 0; o < r->size; o += 4)
        if (nv_vram_rd32(g, r->image + o) != 0) r->written++;
    for (uint32_t i = 0; i < NV_GRCTX_HEAD; i++) r->head[i] = nv_vram_rd32(g, r->image + 0x100 + i * 4u);
    nv_vram_wr32(g, r->chan->inst + 0x210, 0);   /* as nouveau: the golden channel keeps no context */
    nv_vram_wr32(g, r->chan->inst + 0x214, 0);

    /* A channel's own context (gf100_gr_chan_new + _chan_bind): a copy of the golden image whose
     * host header (FECS's save leaves it alone) points at the channel's MMIO list: word 0 = pairs,
     * word 1 = its VA >> 8, applied by FECS on the context's first load. */
    r->stage = NV_GRCTX_CHAN;
    uint32_t pair[NV_GR_PATCH_MAX][2];
    r->npatch = nv_grctx_patch(g, r, pair, NV_GR_PATCH_MAX);
    r->ctx = nv_vram_alloc(g, r->size, 0x1000);
    r->mmio = nv_vram_alloc(g, 0x1000, 0x1000);
    if (r->npatch > NV_GR_PATCH_MAX || !r->ctx || !r->mmio ||
        nv_chan_new(g, COMPUTE_CHID, gr->runl, &r->cchan) != 0) return -1;
    for (uint32_t o = 0; o < r->size; o += 4) {
        uint32_t v = nv_vram_rd32(g, r->image + o);
        if (v) nv_vram_wr32(g, r->ctx + o, v);   /* r->ctx came zeroed */
    }
    for (uint32_t i = 0; i < r->npatch; i++) {
        nv_vram_wr32(g, r->mmio + i * 8u, pair[i][0]);
        nv_vram_wr32(g, r->mmio + i * 8u + 4, pair[i][1]);
    }
    nv_vram_wr32(g, r->ctx + 0x00, r->npatch);
    nv_vram_wr32(g, r->ctx + 0x04, (uint32_t)(nv_arena_va(r->mmio) >> 8));
    set_ctx_ptr(g, r->cchan, r->ctx);
    if (nv_bar_flush(g) != 0) return -1;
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
    if (nv_chan_push(g, r->cchan, w, n) != 0 || nv_chan_kick(g, r->cchan) != 0) return -1;
    return nv_vram_wait(g, dst, value, 1000000, 0);
}

/* KEPLER_COMPUTE_B on the compute channel: a one-word report semaphore. 0 = the value landed. */
int nv_gr_compute_sem(const nv_gpu *g, nv_grctx *r, uint64_t sem, uint32_t value) {
    uint32_t w[12], n = 0;
    uint64_t va = nv_arena_va(sem);
    bind_class(r, w, &n);
    w[n++] = NV_PB_INC(SUBC_COMPUTE, 0x1b00, 4);
    w[n++] = (uint32_t)(va >> 32) & 0xFFu;   /* SET_REPORT_SEMAPHORE_A: upper */
    w[n++] = (uint32_t)va;                   /* B: lower */
    w[n++] = value;                          /* C: payload */
    w[n++] = 0x10000000u;                    /* D: RELEASE, STRUCTURE_SIZE ONE_WORD */
    if (nv_chan_push(g, r->cchan, w, n) != 0 || nv_chan_kick(g, r->cchan) != 0) return -1;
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
    case NV_GRCTX_TOPO: return "PGRAPH reset / GPC, TPC, PPC counts unreadable";
    case NV_GRCTX_INIT: return "GR init (step ";
    case NV_GRCTX_CTXCTL: return "ctxctl (run gpu gr N pgob first)";
    case NV_GRCTX_FE: return "FE power mode / FECS reset / SCC RAM init";
    case NV_GRCTX_ALLOC: return "arena or channel";
    case NV_GRCTX_SET_CHAN: return "HUB_SET_CHAN never done";
    case NV_GRCTX_MAIN: return "grctx main (step ";
    case NV_GRCTX_SAVE: return "the unload (save) never finished";
    case NV_GRCTX_CHAN: return "the compute channel's context";
    default: return "ok";
    }
}

static void put_topo(const nv_grtopo *t) {
    nv_puts("    GPCs ");
    nv_put_dec((uint64_t)t->gpc_nr);
    nv_puts(", TPCs");
    for (int i = 0; i < t->gpc_nr; i++) { nv_puts(i ? "," : " "); nv_put_dec(t->tpc_nr[i]); }
    nv_puts(" = ");
    nv_put_dec((uint64_t)t->tpc_total);
    nv_puts(", ROPs ");
    nv_put_dec((uint64_t)t->rop_nr);
    nv_puts(", PPC TPC masks");
    for (int i = 0; i < t->gpc_nr; i++) {
        nv_puts(" ");
        nv_put_hex(t->ppc_tpc_mask[i][0], 2);
        nv_puts("/");
        nv_put_hex(t->ppc_tpc_mask[i][1], 2);
    }
    nv_puts("\r\n    screen tiles (row offset ");
    nv_put_dec(t->screen_tile_row_offset);
    nv_puts("):");
    for (int i = 0; i < t->tpc_total; i++) { nv_puts(" "); nv_put_dec(t->tile[i]); }
    nv_puts("\r\n");
}

static int cmd_ctx(const nv_gpu *g) {
    nv_grctx *r = nv_grctx_of(g);
    int rc = nv_gr_golden(g, r);
    if (r->stage > NV_GRCTX_TOPO) put_topo(&r->topo);
    if (r->size) {
        hx("    ctxctl ready: context image ", r->size, 5);
        nv_puts(" bytes\r\n");
    }
    if (rc) {
        nv_puts("    GR context FAILED at: ");
        nv_puts(stage_name(r->stage));
        if (r->stage == NV_GRCTX_INIT || r->stage == NV_GRCTX_MAIN) {
            nv_put_dec((uint64_t)(r->stage == NV_GRCTX_INIT ? r->init_step : r->main_step));
            nv_puts(")");
        }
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
    hx("\r\n    compute channel 4 inst ", r->cchan->inst, 10);
    hx(", context (golden copy) at VA ", nv_arena_va(r->ctx), 10);
    nv_puts(", MMIO list ");
    nv_put_dec(r->npatch);
    nv_puts(" pairs");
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
