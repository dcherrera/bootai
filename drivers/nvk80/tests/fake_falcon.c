/*
 * fake_falcon.c — see fake_falcon.h.
 */

#include "fake_falcon.h"
#include "fake_fifo.h"
#include "fake_pgraph.h"
#include "../nv_internal.h"

#include <string.h>

fake_gr_t fake_gr;

static void fal_empty(fake_falcon *f, uint32_t imem, uint32_t dmem) {
    memset(f, 0, sizeof(*f));
    for (int i = 0; i < FAKE_IMEM_MAX; i++) f->imem[i] = 0xA5A5A5A5u;   /* not zero after reset */
    f->imem_bytes = imem;
    f->dmem_bytes = dmem;
    f->cpuctl = NV_FAL_CPUCTL_HALTED;   /* out of reset: not running */
}

static void gr_reset(void) {
    fal_empty(&fake_gr.fecs, 0x4000, 0x1000);
    for (int i = 0; i < FAKE_GPC; i++)
        fal_empty(&fake_gr.gpccs[i], 0x2000, 0x800);
    fake_pgraph_reset();
}

void fake_gr_init(int ngpc) {
    memset(&fake_gr, 0, sizeof(fake_gr));
    fake_gr.ngpc = ngpc;
    fake_gr.corrupt_word = -1;
    fake_gr.unk260 = 1;
    fake_gr.ring_up = 1;
    fake_pgraph_init(ngpc);
    gr_reset();
}

static int holds(const fake_falcon *f, const nv_fw *fw) {
    if (fw->ncode > FAKE_IMEM_MAX || fw->ndata > FAKE_DMEM_MAX) return 0;
    for (uint32_t b = 0; b < (fw->ncode + 63) / 64; b++)
        if (!f->tagged[b] || f->tag[b] != b) return 0;
    return memcmp(f->imem, fw->code, fw->ncode * 4) == 0;
}

/* The host's register lists (gf100_gr_init_csdata): appended at the list's old end, the tail
 * pointer (DMEM word tail_word; the words before it are list pointers too) moved past them, the rest
 * of the data as uploaded. Without them the real init never finishes (mmctx_size walks all DMEM). */
static int lists_loaded(const fake_falcon *f, const nv_fw *fw, uint32_t tail_word) {
    uint32_t old_tail = fw->data[tail_word];
    if (f->dmem[tail_word] <= old_tail) return 0;
    for (uint32_t i = tail_word + 1; i < fw->ndata && i * 4 < old_tail; i++)
        if (f->dmem[i] != fw->data[i]) return 0;
    return 1;
}

/* CPUCTL start: act out the contract of what is loaded */
static void fal_start(fake_falcon *f, int is_fecs) {
    nv_fw probe, hub, gpc;
    nv_fw_probe(&probe);
    nv_fw_fecs(&hub);
    nv_fw_gpccs(&gpc);
    f->starts++;
    f->cpuctl &= ~NV_FAL_CPUCTL_HALTED;
    if (fake_gr.behaviour == FAKE_FAL_SILENT) return;
    if (holds(f, &probe) && f->bootvec == 0) {
        f->mbox1 = f->mbox0 ^ f->dmem[0];
        f->mbox0 = 0x600dc0deu;
        f->cpuctl |= NV_FAL_CPUCTL_HALTED;
        return;
    }
    if (!is_fecs || !holds(f, &hub) || !lists_loaded(f, &hub, 1)) return;
    if (!fake_gr.powered) { f->scratch[7] = 0x9; return; }   /* strand init waits, as on the die */
    f->scratch[7] = 0x4;                /* trace: a T_ bit, as the hub sets while it works */
    if (fake_gr.behaviour == FAKE_FAL_HANG_INIT) return;
    for (int i = 0; i < fake_gr.ngpc; i++)
        if (!holds(&fake_gr.gpccs[i], &gpc) ||
            !lists_loaded(&fake_gr.gpccs[i], &gpc, 3))
            return;
    f->scratch[1] = 0x2a000;            /* context size */
    f->scratch[0] |= 0x80000000u;
    f->scratch[7] = 0;
    f->ctx_ready = 1;
    fake_pgraph_fecs_start();
}

/* hub.fuc's context save: the engine state into the image at the context pointer of the channel in
 * CHAN_ADDR (instance + 0x210, VA | 4), through that channel's VM. This fake writes 64 words. */
static void fecs_save(fake_falcon *f) {
    uint64_t inst = (uint64_t)(f->chan_addr & 0x0FFFFFFFu) << 12, pa;
    uint32_t lo = fake_vram_rd(inst + 0x210), hi = fake_vram_rd(inst + 0x214);
    if (!(lo & 4u) || fake_translate(inst, (((uint64_t)hi << 32) | lo) & ~(uint64_t)0xFFFu, &pa) != 0) return;
    for (uint32_t i = 0; i < 64; i++) fake_vram_wr(pa + 0x100 + i * 4u, 0x0b000000u | i);
    fake_pgraph_save(inst, pa);
    f->saves++;
}

static void fecs_cmd(fake_falcon *f, uint32_t cmd) {
    if (!f->ctx_ready) return;
    /* bit 31 still set from before: a host polling it sees "done" before FECS has even begun, so in
     * this fake the command is simply lost (the race the clear at 0x840 prevents) */
    if (f->scratch[0] & 0x80000000u) return;
    if (cmd == 1 && (f->fifo_data & 0x80000000u)) { f->chan_addr = f->fifo_data; f->set_chans++; }
    else return;
    f->scratch[0] |= 0x80000000u;      /* main_done */
}

static uint32_t mem_rd(fake_falcon *f, int imem) {
    uint32_t *c = imem ? &f->imemc : &f->dmemc;
    uint32_t a = *c & 0xFFFCu, lim = imem ? f->imem_bytes : f->dmem_bytes;
    uint32_t v = a < lim ? (imem ? f->imem : f->dmem)[a / 4] : 0xDEADDEADu;
    if (*c & NV_FAL_MEMC_AINCR) *c = (*c & ~0xFFFCu) | ((a + 4) & 0xFFFCu);
    return v;
}

static void mem_wr(fake_falcon *f, int imem, uint32_t v, int gpc) {
    uint32_t *c = imem ? &f->imemc : &f->dmemc;
    uint32_t a = *c & 0xFFFCu, lim = imem ? f->imem_bytes : f->dmem_bytes;
    if (imem && gpc == fake_gr.corrupt_gpc && (int)(a / 4) == fake_gr.corrupt_word) v ^= 1;
    if (a < lim) (imem ? f->imem : f->dmem)[a / 4] = v;
    if (*c & NV_FAL_MEMC_AINCW) *c = (*c & ~0xFFFCu) | ((a + 4) & 0xFFFCu);
}

static int fal_rd(fake_falcon *f, uint32_t r, uint32_t *v) {
    switch (r) {
    case NV_FAL_MAILBOX0: *v = f->mbox0; return 1;
    case NV_FAL_MAILBOX1: *v = f->mbox1; return 1;
    case NV_FAL_CPUCTL:   *v = f->cpuctl; return 1;
    case NV_FAL_BOOTVEC:  *v = f->bootvec; return 1;
    case NV_FAL_HWCFG:    *v = (f->imem_bytes >> 8) | ((f->dmem_bytes >> 8) << 9); return 1;
    case NV_FAL_DMACTL:   *v = f->dmactl; return 1;
    case NV_FAL_IMEMC:    *v = f->imemc; return 1;
    case NV_FAL_IMEMD:    *v = mem_rd(f, 1); return 1;
    case NV_FAL_DMEMC:    *v = f->dmemc; return 1;
    case NV_FAL_DMEMD:    *v = mem_rd(f, 0); return 1;
    case NV_FAL_IMEMT:    *v = 0; return 1;
    }
    if (r >= NV_FAL_SCRATCH0 && r < NV_FAL_SCRATCH0 + 32) {
        *v = f->scratch[(r - NV_FAL_SCRATCH0) / 4];
        return 1;
    }
    if (r == 0xb00) { *v = f->chan_addr; return 1; }
    if (r == 0xb04) { *v = f->chan_next; return 1; }
    *v = 0;
    return 1;
}

static void fal_wr(fake_falcon *f, uint32_t r, uint32_t v, int is_fecs, int gpc) {
    switch (r) {
    case NV_FAL_MAILBOX0: f->mbox0 = v; return;
    case NV_FAL_MAILBOX1: f->mbox1 = v; return;
    case NV_FAL_CPUCTL:   if (v & NV_FAL_CPUCTL_START) fal_start(f, is_fecs); return;
    case NV_FAL_BOOTVEC:  f->bootvec = v; return;
    case NV_FAL_DMACTL:   f->dmactl = v; return;
    case NV_FAL_IMEMC:    f->imemc = v; return;
    case NV_FAL_IMEMD:    mem_wr(f, 1, v, gpc); return;
    case NV_FAL_IMEMT: {
        uint32_t b = (f->imemc & 0xFFFCu) >> 8;
        if (b < FAKE_IMEM_MAX / 64) {
            f->tag[b] = v;
            f->tagged[b] = 1;
        }
        return;
    }
    case NV_FAL_DMEMC:    f->dmemc = v; return;
    case NV_FAL_DMEMD:    mem_wr(f, 0, v, gpc); return;
    }
    if (!is_fecs) return;
    switch (r) {
    case 0x840: f->scratch[0] &= ~v; return;            /* CC_SCRATCH_CLR(0) */
    case 0x500: f->fifo_data = v; return;
    case 0x504: fecs_cmd(f, v); return;
    case 0xb04: f->chan_next = v; return;
    case 0x000:                                          /* INTR_SET: CHSW with no next channel = unload */
        if ((v & 0x100u) && f->ctx_ready && (f->chan_addr & 0x80000000u) && !(f->chan_next & 0x80000000u)) {
            fecs_save(f);
            f->chan_addr &= ~0x80000000u;
        }
        return;
    }
}

static int ring_rd(uint32_t off, uint32_t *v) {
    switch (off) {
    case NV_RING_COMMAND:
        if (fake_gr.ring_busy > 0 && !fake_gr.ring_stuck) fake_gr.ring_busy--;
        *v = (fake_gr.ring_busy > 0 || fake_gr.ring_stuck) ? fake_gr.ring_cmd : 0;
        return 1;
    case NV_RING_COMMAND_DATA: *v = fake_gr.ring_data; return 1;
    case NV_RING_START_RESULTS: *v = (uint32_t)fake_gr.ring_up; return 1;
    case NV_RING_ENUM_GPC: *v = fake_gr.ring_up ? (uint32_t)fake_gr.ngpc : 0; return 1;
    case NV_RING_ENUM_FBP: *v = fake_gr.ring_up ? 6 : 0; return 1;
    case NV_RING_SYS_DECODE: *v = fake_gr.ring_decode; return 1;
    case NV_RING_0x120060: *v = fake_gr.ring_60; return 1;
    case NV_RING_INTR_STATUS0: *v = 0; return 1;
    }
    return 0;
}

/* The VBIOS order: decode 1, 0x120060 0, command 3 (wait), data, command 1, decode 2 */
static int ring_wr(uint32_t off, uint32_t v) {
    switch (off) {
    case NV_RING_COMMAND:
        fake_gr.ring_cmd = v;
        if (v == 3 && fake_gr.ring_decode == 1 && fake_gr.ring_60 == 0) fake_gr.ring_busy = 3;
        if (v == 1 && fake_gr.ring_data == 0x503B4B49u && !fake_gr.ring_busy && !fake_gr.ring_stuck)
            fake_gr.ring_up = 1;
        return 1;
    case NV_RING_COMMAND_DATA: fake_gr.ring_data = v; return 1;
    case NV_RING_SYS_DECODE: fake_gr.ring_decode = v; return 1;
    case NV_RING_0x120060: fake_gr.ring_60 = v; return 1;
    }
    return 0;
}

/* nouveau's gk110_pmu_pgob steps, as the fake expects them */
static const uint32_t PGOB_WANT[16][2] = {
    { 0x020520, 0xfffffffc }, { 0x020524, 0xfffffffe }, { 0x020524, 0xfffffffc },
    { 0x020524, 0xfffffff8 }, { 0x020524, 0xffffffe0 }, { 0x020530, 0xfffffffe },
    { 0x02052c, 0xfffffffa }, { 0x02052c, 0xfffffff0 }, { 0x02052c, 0xffffffc0 },
    { 0x02052c, 0xffffff00 }, { 0x02052c, 0xfffffc00 }, { 0x02052c, 0xfffcfc00 },
    { 0x02052c, 0xfff0fc00 }, { 0x02052c, 0xff80fc00 }, { 0x020528, 0xfffffffe },
    { 0x020528, 0xfffffffc },
};

static int pgob_wr(uint32_t off, uint32_t v) {
    if (off < 0x020520 || off > 0x020530) return 0;
    fake_gr.pgob_reg[(off - 0x020520) / 4] = v;
    int i = fake_gr.pgob_step;
    if (fake_gr.pgob_hold && !fake_gr.on && i < 16 && PGOB_WANT[i][0] == off && PGOB_WANT[i][1] == v) {
        if (++fake_gr.pgob_step == 16) fake_gr.powered = 1;
    } else {
        fake_gr.pgob_step = 0;
    }
    return 1;
}

int fake_gr_rd(uint32_t off, uint32_t *v) {
    if (off >= 0x020520 && off <= 0x020530) {   /* the switch acknowledges at once: bit 31 clear */
        *v = fake_gr.pgob_reg[(off - 0x020520) / 4] & 0x7FFFFFFFu;
        return 1;
    }
    if (off >= 0x400000 && off < 0x406000 && !fake_gr.powered) { *v = 0xBADF1002u; return 1; }
    if (off == 0x404170) { *v = fake_pgraph_reg(off) & ~0x10u; return 1; }   /* FE power mode: switches at once */
    if (ring_rd(off, v)) return 1;
    if (off == NV_PMC_UNK260) { *v = fake_gr.unk260; return 1; }
    if (off >= NV_FECS && off < NV_FECS + 0x1000u) {
        if (!fake_gr.on) { *v = 0xBADF1200u; return 1; }
        if (off == NV_GR_UNITS) { *v = fake_gr.ring_up ? (2u << 16) | (uint32_t)fake_gr.ngpc : 0; return 1; }
        return fal_rd(&fake_gr.fecs, off - NV_FECS, v);
    }
    if (off >= NV_GPCCS(0) && off < NV_GPCCS(NV_MAX_GPC) && (off & 0x7000u) == 0x2000u) {
        int i = (int)((off - NV_GPCCS(0)) / 0x8000u);
        if (!fake_gr.on || !fake_gr.ring_up || i >= fake_gr.ngpc) { *v = 0xBADF3000u; return 1; }
        if ((off & 0xFFFu) == 0x608) { *v = i < FP_GPC ? fake_pgraph.tpcs[i] : 0; return 1; }   /* TPCs in this GPC */
        return fal_rd(&fake_gr.gpccs[i], off & 0xFFFu, v);
    }
    if (off >= NV_GPCCS_BCAST && off < NV_GPCCS_BCAST + 0x1000u) {
        *v = fake_gr.on ? 0 : 0xBADF3000u;
        return 1;
    }
    if (fake_pgraph_rd(off, v)) {   /* PGRAPH's own registers (fake_pgraph.c) */
        if (!fake_gr.on) *v = 0xBADF1200u;
        return 1;
    }
    return 0;
}

int fake_gr_wr(uint32_t off, uint32_t v) {
    fake_gr.writes++;
    if (pgob_wr(off, v)) return 1;
    if (off == NV_PMC_ENABLE) {
        fake_gr.pgob_hold = (v & NV_PMC_ENABLE_PGOB) != 0;
        int on = (v & NV_PMC_ENABLE_GR) != 0;
        if (fake_gr.on && !on) {
            fake_gr.resets++;
            gr_reset();
        }
        fake_gr.on = on;
        return 0;   /* fake_nv keeps the register value itself */
    }
    if (off == NV_PMC_UNK260) { fake_gr.unk260 = v; return 1; }
    if (ring_wr(off, v)) return 1;
    if (off >= NV_FECS && off < NV_FECS + 0x1000u) {
        if (fake_gr.on) fake_pgraph_fecs_wr(off - NV_FECS, v);
        if (fake_gr.on) fal_wr(&fake_gr.fecs, off - NV_FECS, v, 1, -1);
        return 1;
    }
    if (off >= NV_GPCCS_BCAST && off < NV_GPCCS_BCAST + 0x1000u) {
        for (int i = 0; fake_gr.on && fake_gr.ring_up && i < fake_gr.ngpc; i++)
            fal_wr(&fake_gr.gpccs[i], off - NV_GPCCS_BCAST, v, 0, i);
        return 1;
    }
    if (off >= NV_GPCCS(0) && off < NV_GPCCS(NV_MAX_GPC) && (off & 0x7000u) == 0x2000u) {
        int i = (int)((off - NV_GPCCS(0)) / 0x8000u);
        if (fake_gr.on && fake_gr.ring_up && i < fake_gr.ngpc) fal_wr(&fake_gr.gpccs[i], off & 0xFFFu, v, 0, i);
        return 1;
    }
    if (fake_gr.on && fake_pgraph_wr(off, v)) return 1;
    if (off >= 0x400000u && off < 0x420000u) return 1;   /* PGRAPH while in reset: lost */
    if (off >= 0x500000u && off < 0x528000u) return 1;
    return 0;   /* not PGRAPH: fake_nv keeps it as a plain register */
}
