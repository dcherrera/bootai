/*
 * nv_fifo.c — PFIFO on GK110-class dies: the engine table (PTOP), PBDMA init, the BAR1 VM that
 * holds USERD, GPFIFO channels (instance block, RAMFC, USERD), runlists, submission
 *
 * Sequences as nouveau's nvkm/engine/fifo/gk104.c, gk110.c and gf100.c (MIT, see NOTICE) and
 * nvkm/subdev/top/gk104.c, nvkm/subdev/bar/gf100.c use them; RAMFC word meanings from NVIDIA's
 * nvgpu hw_ram_gk20a.h (MIT). Everything the GPU reads is in VRAM (nv_mem.c's arena), written
 * through PRAMIN: no host memory, so bus mastering stays off. PCI BAR1 is not placed: its VM is
 * set up inside the GPU only, because PFIFO wants USERD reachable through BAR1 (gk104_fifo_init
 * 0x2254; a bind without it is SNOOP_WITHOUT_BAR1).
 *
 * Submission without BAR1 CPU writes (nv_chan_kick; found on the die): a GP_PUT written
 * to USERD through PRAMIN is not seen by a bound channel (only BAR1 writes are snooped), and a
 * preempt plus runlist commit does not make it pending either. Binding does: at bind PFIFO reads
 * USERD's GP_PUT and marks the channel pending. So each kick is disable, preempt, unbind, USERD
 * GP_PUT, bind, enable; the runlist is committed once, at the first kick.
 *
 * That code's notice (Copyright 2012, 2016 Red Hat Inc.):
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

#define RUNL_BASE   0x002270
#define RUNL_SUBMIT 0x002274
#define RUNL_PEND(r) (0x002284u + (uint32_t)(r) * 8u)
#define PREEMPT     0x002634
#define BAR1_INST   0x001704
#define BAR1_USERD  0x002254
#define FIFO_INTR   0x002100
#define FIFO_INTREN 0x002140
#define PBDMA_EN    0x000204
#define FB_TIMEOUT  0x002a04
#define CCSR(c)     (0x800000u + (uint32_t)(c) * 8u)
#define PBDMA(i, o) (0x040000u + (uint32_t)(i) * 0x2000u + (o))

static nv_fifo g_fifo[NV_MAX_GPUS];

nv_fifo *nv_fifo_of(const nv_gpu *g) { return &g_fifo[g - g_nv.gpu]; }

int nv_fifo_reg(uint32_t off) {
    if (off == RUNL_BASE || off == RUNL_SUBMIT || off == PREEMPT || off == BAR1_INST ||
        off == BAR1_USERD || off == FIFO_INTR || off == FIFO_INTREN || off == PBDMA_EN ||
        off == FB_TIMEOUT || off == NV_FIFO_FAULT_ID || off == NV_BAR_FLUSH) return 1;
    if (off >= CCSR(0) && off < CCSR(NV_MAX_CHAN)) return 1;
    for (uint32_t i = 0; i < NV_MAX_PBDMA; i++)
        if (off == PBDMA(i, 0x108) || off == PBDMA(i, 0x10c) || off == PBDMA(i, 0x13c) ||
            off == PBDMA(i, 0x148) || off == PBDMA(i, 0x14c)) return 1;
    return nv_mmu_reg(off) || nv_ce_reg(off) || nv_gr_reg(off);
}

/* PTOP's device table (nouveau gk104_top_parse): which engine runs on which runlist */
void nv_top_read(const nv_gpu *g, nv_top *t) {
    for (uint32_t i = 0; i < sizeof(*t); i++) ((uint8_t *)t)[i] = 0;
    int runl = -1, engine = -1, type = -1, reset = -1;
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t d = nv_rd32(g, 0x022700 + i * 4u);
        if (nv_pri_err(d)) break;
        switch (d & 3u) {
        case 0: continue;
        case 2:
            if (d & 0x20u) engine = (int)((d >> 26) & 0xFu);
            if (d & 0x10u) runl = (int)((d >> 21) & 0xFu);
            if (d & 0x04u) reset = (int)((d >> 9) & 0x1Fu);
            break;
        case 3: type = (int)((d >> 2) & 0x1FFFFFFFu); break;
        default: break;
        }
        if (d & 0x80000000u) continue;
        if (t->n < NV_TOP_MAX) {
            t->dev[t->n].type = type;
            t->dev[t->n].engine = engine;
            t->dev[t->n].runl = runl;
            t->dev[t->n].reset = reset;
            t->n++;
        }
        runl = engine = type = reset = -1;
    }
}

const nv_topdev *nv_top_find(const nv_top *t, int type) {
    for (int i = 0; i < t->n; i++)
        if (t->dev[i].type == type) return &t->dev[i];
    return 0;
}

/* Take an engine out of reset: its PMC_ENABLE bit (PTOP's reset field). 0 ok. */
int nv_engine_on(const nv_gpu *g, const nv_topdev *e) {
    if (!e || e->reset < 0) return -1;
    uint32_t pmc = nv_rd32(g, NV_PMC_ENABLE), bit = 1u << e->reset;
    if (nv_pri_err(pmc)) return -1;
    if (pmc & bit) return 0;
    if (nv_wr32(g, NV_PMC_ENABLE, pmc | bit)) return -1;
    return (nv_rd32(g, NV_PMC_ENABLE) & bit) ? 0 : -1;
}

static int poll_clear(const nv_gpu *g, uint32_t off, uint32_t mask) {
    return nv_poll(g, off, mask, 0, 2000000, 0);
}

/* PBDMAs, the BAR1 VM with USERD, interrupts reporting, the channel VM over the arena.
 * 0 ok; -1 a write refused or no PFIFO; -2 a wait timed out; -3 the arena is full. */
int nv_fifo_init(const nv_gpu *g) {
    nv_fifo *f = nv_fifo_of(g);
    f->ready = 0;
    uint32_t pmc = nv_rd32(g, NV_PMC_ENABLE);
    if (nv_pri_err(pmc) || !(pmc & NV_PMC_ENABLE_FIFO)) return -1;
    if (nv_mmu_init(g) != 0) return -1;
    nv_top_read(g, &f->top);

    /* PBDMAs (gk104_fifo_init_pbdmas + gf100/gk104_runq_init), as many as 0x204 reports */
    uint32_t mask = nv_rd32(g, PBDMA_EN) & ((1u << NV_MAX_PBDMA) - 1u);
    f->pbdma_mask = mask;
    int bad = nv_wr32(g, PBDMA_EN, mask);
    bad |= nv_wr32(g, FB_TIMEOUT, nv_rd32(g, FB_TIMEOUT) | 0xbfffffffu);
    for (uint32_t i = 0; i < NV_MAX_PBDMA; i++) {
        if (!(mask & (1u << i))) continue;
        bad |= nv_wr32(g, PBDMA(i, 0x13c), nv_rd32(g, PBDMA(i, 0x13c)) & ~0x10000100u);
        bad |= nv_wr32(g, PBDMA(i, 0x108), 0xffffffffu);
        bad |= nv_wr32(g, PBDMA(i, 0x10c), 0xfffffeffu);
        bad |= nv_wr32(g, PBDMA(i, 0x148), 0xffffffffu);
        bad |= nv_wr32(g, PBDMA(i, 0x14c), 0xffffffffu);
    }
    if (bad) return -1;

    /* what an earlier run left: our channel ids unbound, the engines' runlists empty */
    for (int c = 0; c < NV_MAX_CHAN; c++) {
        if (!(nv_rd32(g, CCSR(c)) & 0x80000000u)) continue;
        if (nv_wr32(g, CCSR(c) + 4, nv_rd32(g, CCSR(c) + 4) | 0x800u) ||
            nv_wr32(g, PREEMPT, (uint32_t)c)) return -1;
        (void)poll_clear(g, PREEMPT, 0x00100000u);
        if (nv_wr32(g, CCSR(c), 0)) return -1;
    }
    for (int i = 0; i < f->top.n; i++) {
        if (f->top.dev[i].runl < 0) continue;
        if (nv_wr32(g, RUNL_BASE, 0) || nv_wr32(g, RUNL_SUBMIT, (uint32_t)f->top.dev[i].runl << 20))
            return -1;
        if (poll_clear(g, RUNL_PEND(f->top.dev[i].runl), 0x00100000u)) return -2;
    }

    nv_arena_reset(g);
    /* BAR1's VM (gf100_bar_oneinit_bar, bar1_init): only USERD is in it */
    f->userd = nv_vram_alloc(g, NV_MAX_CHAN * NV_USERD_SIZE, 0x1000);
    f->bar1_inst = nv_vram_alloc(g, 0x1000, 0x1000);
    if (!f->userd || !f->bar1_inst || nv_vm_new(g, &f->bar1, NV_BAR1_VA_LIMIT) != 0 ||
        nv_vm_map(g, &f->bar1, NV_BAR1_USERD_VA, f->userd, NV_MAX_CHAN * NV_USERD_SIZE, 0) != 0)
        return -3;
    nv_vm_join(g, &f->bar1, f->bar1_inst);
    if (nv_vm_flush(g, &f->bar1, 1) != 0) return -2;
    if (nv_wr32(g, BAR1_INST, 0x80000000u | (uint32_t)(f->bar1_inst >> 12))) return -1;
    if (nv_wr32(g, BAR1_USERD, 0x10000000u | (uint32_t)(NV_BAR1_USERD_VA >> 12))) return -1;
    if (nv_wr32(g, FIFO_INTR, 0xffffffffu) || nv_wr32(g, FIFO_INTREN, 0x7fffffffu)) return -1;

    /* the channels' VM: the whole arena at NV_VA_ARENA, so VA = PA - NV_ARENA_BASE + NV_VA_ARENA */
    if (nv_vm_new(g, &f->vm, NV_VM_LIMIT) != 0 ||
        nv_vm_map(g, &f->vm, NV_VA_ARENA, NV_ARENA_BASE, NV_ARENA_SIZE, 0) != 0) return -3;
    if (nv_vm_flush(g, &f->vm, 0) != 0) return -2;
    for (int c = 0; c < NV_MAX_CHAN; c++) f->ch[c].used = 0;
    f->ready = 1;
    return 0;
}

uint64_t nv_arena_va(uint64_t pa) { return pa - NV_ARENA_BASE + NV_VA_ARENA; }

static void ramfc(const nv_gpu *g, nv_chan *c) {
    uint64_t in = c->inst;
    nv_vram_wr32(g, in + 0x08, (uint32_t)c->userd);          /* target 0 = VRAM */
    nv_vram_wr32(g, in + 0x0c, (uint32_t)(c->userd >> 32));
    nv_vram_wr32(g, in + 0x10, 0x0000face);
    nv_vram_wr32(g, in + 0x30, 0xfffff902);
    nv_vram_wr32(g, in + 0x48, (uint32_t)c->gp_va);
    nv_vram_wr32(g, in + 0x4c, (uint32_t)(c->gp_va >> 32) | (NV_GP_LOG2 << 16));
    nv_vram_wr32(g, in + 0x84, 0x20400000);
    nv_vram_wr32(g, in + 0x94, 0x30000000u | 0xfffu);
    nv_vram_wr32(g, in + 0x9c, 0x00000100);
    nv_vram_wr32(g, in + 0xac, 0x0000001f);
    nv_vram_wr32(g, in + 0xe4, 0x00000020);                  /* priv */
    nv_vram_wr32(g, in + 0xe8, (uint32_t)c->chid);
    nv_vram_wr32(g, in + 0xb8, 0xf8000000);
    nv_vram_wr32(g, in + 0xf8, 0x10003080);
    nv_vram_wr32(g, in + 0xfc, 0x10000010);
}

static int runlist_commit(const nv_gpu *g, nv_chan *c) {
    nv_vram_wr32(g, c->runlist, (uint32_t)c->chid);
    nv_vram_wr32(g, c->runlist + 4, 0);
    if (nv_bar_flush(g) != 0) return -2;
    if (nv_wr32(g, RUNL_BASE, (uint32_t)(c->runlist >> 12)) ||
        nv_wr32(g, RUNL_SUBMIT, ((uint32_t)c->runl << 20) | 1u)) return -1;
    return poll_clear(g, RUNL_PEND(c->runl), 0x00100000u) ? -2 : 0;
}

/* A GPFIFO channel on runlist runl, not bound yet (nv_chan_kick binds it).
 * 0 ok, -3 arena full / bad id, -4 nv_fifo_init not done. */
int nv_chan_new(const nv_gpu *g, int chid, int runl, nv_chan **out) {
    nv_fifo *f = nv_fifo_of(g);
    if (!f->ready) return -4;
    if (chid < 0 || chid >= NV_MAX_CHAN || runl < 0 || runl > 15) return -3;
    nv_chan *c = &f->ch[chid];
    for (uint32_t i = 0; i < sizeof(*c); i++) ((uint8_t *)c)[i] = 0;
    c->chid = chid;
    c->runl = runl;
    c->inst = nv_vram_alloc(g, 0x1000, 0x1000);
    c->gpfifo = nv_vram_alloc(g, (1u << NV_GP_LOG2) * 8u, 0x1000);
    c->pb = nv_vram_alloc(g, NV_PB_BYTES, 0x1000);
    c->runlist = nv_vram_alloc(g, 0x1000, 0x1000);
    if (!c->inst || !c->gpfifo || !c->pb || !c->runlist) return -3;
    c->userd = f->userd + (uint64_t)chid * NV_USERD_SIZE;
    c->gp_va = nv_arena_va(c->gpfifo);
    c->pb_va = nv_arena_va(c->pb);
    nv_vm_join(g, &f->vm, c->inst);
    ramfc(g, c);
    for (uint32_t o = 0x40; o <= 0x8c; o += 4) nv_vram_wr32(g, c->userd + o, 0);  /* gf100_chan_userd_clear */
    c->used = 1;   /* the kick's BAR flush covers all of it */
    *out = c;
    return 0;
}

/* Append n method words to the push buffer as one GPFIFO entry (not yet kicked). Both are rings:
 * the push buffer restarts at 0 and the GPFIFO index wraps at its size, so the caller must have
 * waited for what it pushed before (every user here waits after each kick). 0 ok, -3 too long. */
int nv_chan_push(const nv_gpu *g, nv_chan *c, const uint32_t *w, uint32_t n) {
    if (!n || n * 4u > NV_PB_BYTES) return -3;
    if (c->pb_put + n * 4u > NV_PB_BYTES) c->pb_put = 0;
    uint64_t va = c->pb_va + c->pb_put;
    for (uint32_t i = 0; i < n; i++) nv_vram_wr32(g, c->pb + c->pb_put + i * 4u, w[i]);
    nv_vram_wr32(g, c->gpfifo + c->gp_put * 8u, (uint32_t)va);                 /* GET [31:2] */
    nv_vram_wr32(g, c->gpfifo + c->gp_put * 8u + 4, (uint32_t)(va >> 32) | (n << 10));
    c->pb_put += n * 4u;
    c->gp_put = (c->gp_put + 1u) & ((1u << NV_GP_LOG2) - 1u);
    return 0;
}

/* A GPFIFO entry for n method words already in VRAM at va (a push segment written once and run many
 * times: nv_shim.c's graphs). Not yet kicked; the GPFIFO ring wraps as for nv_chan_push. 0 ok. */
int nv_chan_push_ref(const nv_gpu *g, nv_chan *c, uint64_t va, uint32_t n) {
    if (!n || n >= (1u << 21) || (va & 3u)) return -3;
    nv_vram_wr32(g, c->gpfifo + c->gp_put * 8u, (uint32_t)va);
    nv_vram_wr32(g, c->gpfifo + c->gp_put * 8u + 4, (uint32_t)(va >> 32) | (n << 10));
    c->gp_put = (c->gp_put + 1u) & ((1u << NV_GP_LOG2) - 1u);
    return 0;
}

/* Make the GPU fetch what was pushed (the file header says how). 0 ok, -1 a write refused,
 * -2 a wait timed out. */
int nv_chan_kick(const nv_gpu *g, nv_chan *c) {
    if (c->bound) {
        if (nv_wr32(g, CCSR(c->chid) + 4, nv_rd32(g, CCSR(c->chid) + 4) | 0x800u) ||   /* disable */
            nv_wr32(g, PREEMPT, (uint32_t)c->chid)) return -1;
        if (poll_clear(g, PREEMPT, 0x00100000u)) return -2;
        if (nv_wr32(g, CCSR(c->chid), 0)) return -1;                                  /* unbind */
        c->bound = 0;
    }
    nv_vram_wr32(g, c->userd + 0x8c, c->gp_put);
    if (nv_bar_flush(g) != 0) return -2;
    uint32_t cs = nv_rd32(g, CCSR(c->chid) + 4);
    if (nv_wr32(g, CCSR(c->chid) + 4, (cs & ~0x000f0c00u) | ((uint32_t)c->runl << 16)) ||
        nv_wr32(g, CCSR(c->chid), 0x80000000u | (uint32_t)(c->inst >> 12)) ||       /* bind: reads USERD */
        nv_wr32(g, CCSR(c->chid) + 4, (nv_rd32(g, CCSR(c->chid) + 4) & 0x000f0000u) | 0x400u))  /* enable */
        return -1;
    c->bound = 1;
    if (c->on_runlist) return 0;
    int rc = runlist_commit(g, c);
    if (rc == 0) c->on_runlist = 1;
    return rc;
}

/* Host methods (class-independent, any subchannel): a 4-byte semaphore release of value at va */
uint32_t nv_push_sem_release(uint32_t *w, uint64_t va, uint32_t value) {
    w[0] = NV_PB_INC(0, 0x0010, 4);
    w[1] = (uint32_t)(va >> 32) & 0xffu;   /* SEMAPHOREA: offset upper */
    w[2] = (uint32_t)va & ~3u;             /* SEMAPHOREB: offset lower */
    w[3] = value;                          /* SEMAPHOREC: payload */
    w[4] = 0x01000002u;                    /* SEMAPHORED: RELEASE, 4-byte, WFI */
    return 5;
}

/* Poll a VRAM word for want (through PRAMIN). 0 = seen, -2 = not within us. */
int nv_vram_wait(const nv_gpu *g, uint64_t pa, uint32_t want, uint32_t us, uint32_t *last) {
    uint32_t v = 0;
    for (uint32_t t = 0;; t += 100) {
        v = nv_vram_rd32(g, pa);
        if (v == want || t >= us) break;
        nv_stall_us(100);
    }
    if (last) *last = v;
    return v == want ? 0 : -2;
}

void nv_fifo_state(const nv_gpu *g, int pbdma, nv_fifo_diag *d) {
    d->intr = nv_rd32(g, FIFO_INTR);
    d->bind_err = nv_rd32(g, 0x00252c);
    d->chsw_err = nv_rd32(g, 0x00256c);
    d->fault_id = nv_rd32(g, NV_FIFO_FAULT_ID);
    d->fault_unit = -1;
    for (int u = 0; u < 32; u++)
        if (!nv_pri_err(d->fault_id) && (d->fault_id & (1u << u))) {
            d->fault_unit = u;
            for (uint32_t k = 0; k < 4; k++) d->fault[k] = nv_rd32(g, 0x002800u + (uint32_t)u * 0x10u + k * 4u);
            break;
        }
    static const uint16_t regs[NV_PBDMA_DIAG] = { 0x000, 0x014, 0x048, 0x04c, 0x008, 0x010, 0x018,
                                                  0x05c, 0x100, 0x120, 0x108, 0x148, 0x0c0, 0x0c4 };
    for (int i = 0; i < NV_PBDMA_DIAG; i++) d->pbdma[i] = nv_rd32(g, PBDMA(pbdma, regs[i]));
    d->engine0 = nv_rd32(g, 0x002640);
}
