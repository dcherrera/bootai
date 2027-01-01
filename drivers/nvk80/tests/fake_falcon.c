/*
 * fake_falcon.c — see fake_falcon.h.
 */

#include "fake_falcon.h"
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
}

void fake_gr_init(int ngpc) {
    memset(&fake_gr, 0, sizeof(fake_gr));
    fake_gr.ngpc = ngpc;
    fake_gr.corrupt_word = -1;
    fake_gr.unk260 = 1;
    fake_gr.ring_up = 1;
    gr_reset();
}

static int holds(const fake_falcon *f, const nv_fw *fw) {
    if (fw->ncode > FAKE_IMEM_MAX || fw->ndata > FAKE_DMEM_MAX) return 0;
    for (uint32_t b = 0; b < (fw->ncode + 63) / 64; b++)
        if (!f->tagged[b] || f->tag[b] != b) return 0;
    return memcmp(f->imem, fw->code, fw->ncode * 4) == 0;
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
    if (!is_fecs || !holds(f, &hub) || memcmp(f->dmem, hub.data, hub.ndata * 4) != 0) return;
    f->scratch[7] = 0x4;                /* trace: a T_ bit, as the hub sets while it works */
    if (fake_gr.behaviour == FAKE_FAL_HANG_INIT) return;
    for (int i = 0; i < fake_gr.ngpc; i++)
        if (!holds(&fake_gr.gpccs[i], &gpc) ||
            memcmp(fake_gr.gpccs[i].dmem, gpc.data, gpc.ndata * 4) != 0)
            return;
    f->scratch[1] = 0x2a000;            /* context size */
    f->scratch[0] |= 0x80000000u;
    f->scratch[7] = 0;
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

int fake_gr_rd(uint32_t off, uint32_t *v) {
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
        if ((off & 0xFFFu) == 0x608) { *v = 3; return 1; }     /* TPCs in this GPC */
        return fal_rd(&fake_gr.gpccs[i], off & 0xFFFu, v);
    }
    if (off >= NV_GPCCS_BCAST && off < NV_GPCCS_BCAST + 0x1000u) {
        *v = fake_gr.on ? 0 : 0xBADF3000u;
        return 1;
    }
    return 0;
}

int fake_gr_wr(uint32_t off, uint32_t v) {
    fake_gr.writes++;
    if (off == NV_PMC_ENABLE) {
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
    fake_gr.refused++;
    return 1;
}
