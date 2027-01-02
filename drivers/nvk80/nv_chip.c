/*
 * nv_chip.c — BAR0 register reads: chip id, straps, POST state
 *
 * Register meanings from nouveau (MIT, see NOTICE): PMC_BOOT_0 (engine/device/base.c),
 * the crystal strap (engine/device/base.c), the devinit-ran bit 0x2240c[1]
 * (subdev/devinit/gf100.c); the BAR1 size field of PSTRAPS from our K80 strap quirk.
 */

#include "nv_internal.h"

#define BAR0_SPAN 0x01000000u   /* GK210 BAR0 is 16 MB */

int nv_chip_ok(const nv_gpu *g, const char **why) {
    const nv_bar *b0 = &g->bar[0];
    if (b0->is_io || b0->base == 0 || (b0->base & 0xFFFFFFFFu) >= 0xFFFFF000u) {
        if (why) *why = "BAR0 is not assigned";
        return 0;
    }
    return nv_reachable(g, b0->base, BAR0_SPAN, why);
}

uint32_t nv_rd32(const nv_gpu *g, uint32_t off) {
    if (off >= BAR0_SPAN || (off & 3) || !nv_chip_ok(g, 0))
        return 0xFFFFFFFFu;
    return nv_phys_rd32(g->bar[0].base + off);
}

uint32_t nv_crystal_khz(uint32_t straps) {
    switch (straps & 0x00400040u) {
    case 0x00000000u: return 13500;
    case 0x00000040u: return 14318;
    case 0x00400000u: return 27000;
    default:          return 25000;
    }
}

void nv_chip_read(const nv_gpu *g, nv_chipinfo *ci) {
    ci->boot0      = nv_rd32(g, NV_PMC_BOOT_0);
    ci->pmc_enable = nv_rd32(g, NV_PMC_ENABLE);
    ci->straps     = nv_rd32(g, NV_PSTRAPS);
    ci->posted_reg = nv_rd32(g, NV_POSTED_REG);
    ci->crystal_khz    = nv_crystal_khz(ci->straps);
    ci->bar1_strap     = (int)((ci->straps >> 14) & 0xF);
    ci->strap_override = (int)(ci->straps >> 31);
    ci->posted = ci->posted_reg != 0xFFFFFFFFu && (ci->posted_reg & 2) != 0;
}

/* Phase 1 writes: PMC_ENABLE, 0x260 (nouveau's mc unk260, held low while microcode uploads), the
 * PRI ring start (nv_ring.c) and the graphics engine's falcons (FECS, the GPCCS broadcast window
 * and each GPC's GPCCS). */
int nv_wr_allowed(uint32_t off) {
    if (off == NV_PMC_ENABLE || off == NV_PMC_UNK260) return 1;
    if (nv_pgob_reg(off)) return 1;   /* the power-gate override (nv_pgob.c) */
    if (nv_pramin_reg(off)) return 1;  /* VRAM through PRAMIN (nv_vram.c) */
    if (nv_fifo_reg(off)) return 1;    /* MMU, PFIFO, channels (nv_mmu.c, nv_fifo.c) */
    if (nv_reclock_reg(off)) return 1;  /* core clocks, VID lines, the fuse read (nv_reclock.c) */
    if (nv_ram_reg(off)) return 1;      /* the memory reclock (nv_ram.c) */
    if (off == NV_RING_COMMAND_DATA || off == NV_RING_COMMAND || off == NV_RING_0x120060 ||
        off == NV_RING_SYS_DECODE) return 1;
    if (off >= NV_FECS && off < NV_FECS + 0x1000u) return 1;
    if (off >= NV_GPCCS_BCAST && off < NV_GPCCS_BCAST + 0x1000u) return 1;
    return off >= NV_GPCCS(0) && off < NV_GPCCS(NV_MAX_GPC) && (off & 0x7000u) == 0x2000u;
}

int nv_wr32(const nv_gpu *g, uint32_t off, uint32_t v) {
    if (off >= BAR0_SPAN || (off & 3) || !nv_wr_allowed(off) || !nv_chip_ok(g, 0))
        return -1;
    nv_phys_wr32(g->bar[0].base + off, v);
    return 0;
}
