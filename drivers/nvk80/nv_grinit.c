/*
 * nv_grinit.c — the graphics engine's init and the golden context's contents (GK110B path)
 *
 *   nv_gr_topo      the floorsweeping as the die reports it: GPCs, TPCs per GPC, PPC masks, ROPs;
 *                   the screen-tile map and SM ids made from it (gf100_gr_oneinit, _oneinit_tiles,
 *                   _oneinit_sm_id)
 *   nv_gr_hw_init   gf100_gr_init up to the microcode: GPC MMU, the gk110b mmio pack, zcull, LTCs,
 *                   ROP FBPs, PGRAPH enabled, every exception reported (nouveau's gk110b_gr hooks)
 *   nv_grctx_main   gf100_grctx_generate_main, run while a channel is current on FECS: the context
 *                   lists' defaults, the global buffers, floorsweeping, the icmd bundles and the
 *                   method defaults, all written into the engine so FECS's save captures them
 *   nv_grctx_patch  the per-channel MMIO list (gf100_grctx_patch_wr32's pairs: pagepool, bundle
 *                   and attribute buffers, attribute sizes, LTC) that FECS applies on a context's
 *                   first load; the golden context gets the same pairs as plain writes
 *
 * Ported from nouveau drivers/gpu/drm/nouveau/nvkm/engine/gr/ at Linux 4282ca89: gf100.c, gf117.c,
 * gk104.c, gk110.c, ctxgf100.c, ctxgf117.c, ctxgk104.c, ctxgk110.c, ctxgk110b.c, and
 * nvkm/engine/fifo/gk104.c (gk104_engn_status' chsw bit). Nothing of the zero-bandwidth clear
 * tables (gf100_gr_zbc_init): they serve 3D clears only. Those files' notice:
 *
 * Copyright 2010, 2012, 2013 Red Hat Inc.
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
 *
 * Authors: Ben Skeggs
 */

#include "nv_internal.h"

#define GPC_BCAST(r)      (0x418000u + (r))
#define GPC_UNIT(g, r)    (0x500000u + (uint32_t)(g) * 0x8000u + (r))
#define PPC_UNIT(g, p, r) (0x503000u + (uint32_t)(g) * 0x8000u + (uint32_t)(p) * 0x200u + (r))
#define TPC_UNIT(g, t, r) (0x504000u + (uint32_t)(g) * 0x8000u + (uint32_t)(t) * 0x800u + (r))
#define ROP_UNIT(u, r)    (0x410000u + (uint32_t)(u) * 0x400u + (r))

/* gk110b_grctx */
#define BUNDLE_MIN_GPM_FIFO_DEPTH 0x180u
#define BUNDLE_TOKEN_LIMIT        0x600u
#define ATTRIB_NR_MAX             0x324u
#define ATTRIB_NR                 0x218u
#define ALPHA_NR_MAX              0x7ffu
#define ALPHA_NR                  0x648u

/* The registers this file writes: PGRAPH (hub units, the GPC broadcast windows, ROPs) and each
 * GPC's unicast window (its TPCs and PPCs), plus the two LTC words patch_ltc rewrites. */
int nv_grinit_reg(uint32_t off) {
    if (off >= 0x400000u && off < 0x420000u) return 1;
    if (off >= 0x500000u && off < GPC_UNIT(NV_MAX_GPC, 0)) return 1;
    return off == 0x17e91cu || off == 0x17e920u;
}

/* nvkm_mask: -1 if the write is refused or the read is a PRI error (never write back junk) */
static int mask32(const nv_gpu *g, uint32_t off, uint32_t m, uint32_t v) {
    uint32_t old = nv_rd32(g, off);
    if (nv_pri_err(old)) return -1;
    return nv_wr32(g, off, (old & ~m) | v);
}

static int popcount8(uint32_t v) {
    int n = 0;
    for (v &= 0xffu; v; v &= v - 1u) n++;
    return n;
}

/* ---- topology (gf100_gr_oneinit) ---- */

static void oneinit_tiles(nv_grtopo *t) {
    static const uint8_t primes[] = { 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53, 59, 61 };
    int init_frac[NV_MAX_GPC], init_err[NV_MAX_GPC], run_err[NV_MAX_GPC];
    uint8_t gpc_map[NV_MAX_GPC];
    switch (t->tpc_total) {
    case 15: t->screen_tile_row_offset = 0x06; break;
    case 14: t->screen_tile_row_offset = 0x05; break;
    case 13: t->screen_tile_row_offset = 0x02; break;
    case 11: t->screen_tile_row_offset = 0x07; break;
    case 10: t->screen_tile_row_offset = 0x06; break;
    case 7:
    case 5:  t->screen_tile_row_offset = 0x01; break;
    case 3:  t->screen_tile_row_offset = 0x02; break;
    case 2:
    case 1:  t->screen_tile_row_offset = 0x01; break;
    default:
        t->screen_tile_row_offset = 0x03;
        for (uint32_t i = 0; i < sizeof(primes); i++)
            if (t->tpc_total % primes[i]) {
                t->screen_tile_row_offset = primes[i];
                break;
            }
        break;
    }
    /* GPCs by TPC count, highest first (a stable bubble sort, as nouveau) */
    for (int i = 0; i < t->gpc_nr; i++) gpc_map[i] = (uint8_t)i;
    for (int sorted = 0; !sorted;) {
        sorted = 1;
        for (int i = 0; i < t->gpc_nr - 1; i++)
            if (t->tpc_nr[gpc_map[i + 1]] > t->tpc_nr[gpc_map[i]]) {
                uint8_t s = gpc_map[i];
                gpc_map[i] = gpc_map[i + 1];
                gpc_map[i + 1] = s;
                sorted = 0;
            }
    }
    int mul_factor = (t->gpc_nr * t->tpc_max) & 1 ? 2 : 1;
    int comm_denom = t->gpc_nr * t->tpc_max * mul_factor;
    for (int i = 0; i < t->gpc_nr; i++) {
        init_frac[i] = t->tpc_nr[gpc_map[i]] * t->gpc_nr * mul_factor;
        init_err[i] = i * t->tpc_max * mul_factor - comm_denom / 2;
        run_err[i] = init_frac[i] + init_err[i];
    }
    for (int i = 0; i < t->tpc_total;) {
        for (int j = 0; j < t->gpc_nr; j++) {
            if (run_err[j] * 2 >= comm_denom) {
                if (i < NV_GR_TILES) t->tile[i] = gpc_map[j];   /* nouveau: may run past tpc_total */
                i++;
                run_err[j] += init_frac[j] - comm_denom;
            } else {
                run_err[j] += init_frac[j];
            }
        }
    }
}

int nv_gr_topo(const nv_gpu *g, nv_grtopo *t) {
    for (uint32_t i = 0; i < sizeof(*t); i++) ((uint8_t *)t)[i] = 0;
    uint32_t units = nv_rd32(g, NV_GR_UNITS);
    if (nv_pri_err(units)) return -1;
    t->gpc_nr = (int)(units & 0x1fu);
    t->rop_nr = (int)((units >> 16) & 0x1fu);
    if (t->gpc_nr == 0 || t->gpc_nr > NV_MAX_GPC) return -1;
    for (int i = 0; i < t->gpc_nr; i++) {
        uint32_t tpcs = nv_rd32(g, GPC_UNIT(i, 0x2608));
        if (nv_pri_err(tpcs) || (tpcs & 0xffu) > NV_GR_TPC_PER_GPC) return -1;
        t->tpc_nr[i] = (uint8_t)tpcs;
        if (t->tpc_nr[i] > t->tpc_max) t->tpc_max = t->tpc_nr[i];
        t->tpc_total += t->tpc_nr[i];
        for (int j = 0; j < NV_GR_PPC; j++) {
            uint32_t m = nv_rd32(g, GPC_UNIT(i, 0x0c30 + (uint32_t)j * 4u));
            if (nv_pri_err(m)) return -1;
            t->ppc_tpc_mask[i][j] = (uint8_t)m;
            if (!t->ppc_tpc_mask[i][j]) continue;
            t->ppc_nr[i]++;
            t->ppc_mask[i] |= (uint8_t)(1u << j);
            t->ppc_tpc_nr[i][j] = (uint8_t)popcount8(m);
        }
        t->ppc_total += t->ppc_nr[i];
    }
    if (t->tpc_total == 0 || t->tpc_total > NV_GR_TILES) return -1;
    for (int i = 0; i < NV_GR_TILES; i++) t->tile[i] = 0xff;
    oneinit_tiles(t);
    for (int tpc = 0; tpc < t->tpc_max; tpc++)          /* gf100_gr_oneinit_sm_id */
        for (int gpc = 0; gpc < t->gpc_nr; gpc++)
            if (tpc < t->tpc_nr[gpc]) {
                t->sm_gpc[t->sm_nr] = (uint8_t)gpc;
                t->sm_tpc[t->sm_nr] = (uint8_t)tpc;
                t->sm_nr++;
            }
    return 0;
}

/* ---- the engine ---- */

/* gf100_gr_wait_idle: PGRAPH off, or neither busy (0x40060c bit 0) nor in a context switch (GR's
 * engine status 0x2640: busy and chsw). 0 idle, -2 still busy after 2 s. */
int nv_gr_wait_idle(const nv_gpu *g) {
    for (uint32_t t = 0; t < 2000000u; t += 10) {
        (void)nv_rd32(g, 0x400700);   /* makes 0x2640 current */
        uint32_t pmc = nv_rd32(g, NV_PMC_ENABLE), st = nv_rd32(g, 0x002640);
        uint32_t busy = nv_rd32(g, 0x40060c);
        if (nv_pri_err(pmc) || nv_pri_err(busy)) return -1;
        if (!(pmc & NV_PMC_ENABLE_GR) || (!(busy & 1u) && (st & 0x80008000u) != 0x80008000u)) return 0;
        nv_stall_us(10);
    }
    return -2;
}

/* gf100_gr_mmio: every register of a list gets its data */
int nv_gr_pack_mmio(const nv_gpu *g, const nv_gr_init *init, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch)
            if (nv_wr32(g, a, init[i].data)) return -1;
    return 0;
}

/* gf100_gr_icmd: bundles through 0x400200 (address) / 0x400204 (data, written when it changes),
 * each waited out on 0x400700 bit 2; a GO_IDLE bundle (0xe100) waits for the engine idle.
 * 0 ok, -1 refused, -2 a bundle never finished. */
int nv_gr_icmd(const nv_gpu *g, const nv_gr_init *init, uint32_t n) {
    int rc = 0;
    if (nv_wr32(g, 0x400208, 0x80000000u)) return -1;
    for (uint32_t i = 0; i < n && !rc; i++) {
        if (i == 0 || init[i].data != init[i - 1].data)
            if (nv_wr32(g, 0x400204, init[i].data)) rc = -1;
        for (uint32_t a = init[i].addr; !rc && a < init[i].addr + init[i].count * init[i].pitch;
             a += init[i].pitch) {
            if (nv_wr32(g, 0x400200, a)) { rc = -1; break; }
            if ((a & 0xffffu) == 0xe100u && nv_gr_wait_idle(g) != 0) rc = -2;
            if (!rc && nv_poll(g, 0x400700, 0x4u, 0, 2000000u, 0) != 0) rc = -2;
        }
    }
    if (nv_wr32(g, 0x400208, 0) && !rc) rc = -1;
    return rc;
}

/* gf100_gr_mthd: a class's default methods through 0x40448c (data, when it changes) and
 * 0x404488 (0x80000000 | class | method << 14) */
int nv_gr_mthd(const nv_gpu *g, const nv_gr_init *init, uint32_t n, uint32_t klass) {
    for (uint32_t i = 0; i < n; i++) {
        if ((i == 0 || init[i].data != init[i - 1].data) && nv_wr32(g, 0x40448c, init[i].data)) return -1;
        for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch)
            if (nv_wr32(g, 0x404488, 0x80000000u | klass | (a << 14))) return -1;
    }
    return 0;
}

static int pack(const nv_gpu *g, int which, int ctx) {
    const nv_gr_init *init;
    uint32_t n;
    if ((ctx ? nv_grctx_list(which, &init, &n) : nv_grinit_list(which, &init, &n)) != 0) return -1;
    return nv_gr_pack_mmio(g, init, n);
}

/* gf100_gr_init_gpc_mmu: the GPC MMU told what the FB MMU uses; its two fault buffers */
static int gpc_mmu(const nv_gpu *g, nv_grctx *r) {
    if (!r->mmu_wr) {
        r->mmu_wr = nv_vram_alloc(g, 0x20000, 0x1000);   /* nouveau: 1 << big-page shift each */
        r->mmu_rd = nv_vram_alloc(g, 0x20000, 0x1000);
        if (!r->mmu_wr || !r->mmu_rd) return -1;
    }
    return nv_wr32(g, 0x418880, nv_rd32(g, NV_MMU_CTRL) & 1u) || nv_wr32(g, 0x4188a4, 0x03000000) ||
           nv_wr32(g, 0x418888, 0) || nv_wr32(g, 0x41888c, 0) || nv_wr32(g, 0x418890, 0) ||
           nv_wr32(g, 0x418894, 0) || nv_wr32(g, 0x4188b4, (uint32_t)(r->mmu_wr >> 8)) ||
           nv_wr32(g, 0x4188b8, (uint32_t)(r->mmu_rd >> 8)) ? -1 : 0;
}

/* gf117_gr_init_zcull (no litter values for gk110b: 32 tiles) */
static int zcull(const nv_gpu *g, const nv_grtopo *t) {
    const uint32_t magic918 = (0x00800000u + (uint32_t)t->tpc_total - 1u) / (uint32_t)t->tpc_total;
    uint8_t bank[NV_MAX_GPC] = { 0 };
    int rc = 0;
    for (int i = 0; i < NV_GR_TILES; i += 8) {
        uint32_t data = 0;
        for (int j = 0; j < 8 && i + j < t->tpc_total; j++) {
            data |= (uint32_t)bank[t->tile[i + j]] << (j * 4);
            bank[t->tile[i + j]]++;
        }
        rc |= nv_wr32(g, GPC_BCAST(0x0980 + (uint32_t)(i / 8) * 4u), data);
    }
    for (int gpc = 0; gpc < t->gpc_nr; gpc++) {
        rc |= nv_wr32(g, GPC_UNIT(gpc, 0x0914), (uint32_t)t->screen_tile_row_offset << 8 | t->tpc_nr[gpc]);
        rc |= nv_wr32(g, GPC_UNIT(gpc, 0x0910), 0x00040000u | (uint32_t)t->tpc_total);
        rc |= nv_wr32(g, GPC_UNIT(gpc, 0x0918), magic918);
    }
    rc |= nv_wr32(g, GPC_BCAST(0x3fd4), magic918);
    return rc ? -1 : 0;
}

/* gk110_gr_init_419eb4 */
static int init_419eb4(const nv_gpu *g) {
    for (uint32_t b = 0x1000u; b <= 0x8000u; b <<= 1)
        if (mask32(g, 0x419eb4, b, b)) return -1;
    for (uint32_t b = 0x1000u; b <= 0x8000u; b <<= 1)
        if (mask32(g, 0x419eb4, b, 0)) return -1;
    return 0;
}

/* exceptions reported everywhere (gf100_gr_init's tail with gk110b's hooks). Each entry is one
 * write; the per-unit ones follow. */
static const uint32_t GR_ENABLE[][2] = {
    { 0x400500, 0x00010001 }, { 0x400100, 0xffffffff }, { 0x40013c, 0xffffffff }, { 0x400124, 0x00000002 },
    { 0x409c24, 0x000e0001 },  /* gf100_gr_init_fecs_exceptions (our own microcode) */
    { 0x404000, 0xc0000000 }, { 0x404600, 0xc0000000 }, { 0x408030, 0xc0000000 }, { 0x406018, 0xc0000000 },
    { 0x404490, 0xc0000000 }, { 0x407020, 0x40000000 } /* sked */, { 0x405840, 0xc0000000 },
    { 0x405844, 0x00ffffff },
};
#define GR_ENABLE_N (sizeof(GR_ENABLE) / sizeof(GR_ENABLE[0]))

static int exceptions(const nv_gpu *g, const nv_grtopo *t) {
    int rc = 0;
    for (uint32_t i = 0; i < GR_ENABLE_N; i++) rc |= nv_wr32(g, GR_ENABLE[i][0], GR_ENABLE[i][1]);
    rc |= mask32(g, 0x419cc0, 0x8u, 0x8u);                                   /* gf100_gr_init_419cc0 */
    for (int gpc = 0; gpc < t->gpc_nr; gpc++)
        for (int tpc = 0; tpc < t->tpc_nr[gpc]; tpc++) rc |= nv_wr32(g, TPC_UNIT(gpc, tpc, 0x48c), 0xc0000000u);
    rc |= init_419eb4(g);
    for (int gpc = 0; gpc < t->gpc_nr; gpc++)                                /* gk104_gr_init_ppc_exceptions */
        for (int ppc = 0; ppc < NV_GR_PPC; ppc++)
            if (t->ppc_mask[gpc] & (1u << ppc)) rc |= nv_wr32(g, PPC_UNIT(gpc, ppc, 0x038), 0xc0000000u);
    for (int gpc = 0; gpc < t->gpc_nr; gpc++) {
        rc |= nv_wr32(g, GPC_UNIT(gpc, 0x0420), 0xc0000000u) | nv_wr32(g, GPC_UNIT(gpc, 0x0900), 0xc0000000u) |
              nv_wr32(g, GPC_UNIT(gpc, 0x1028), 0xc0000000u) | nv_wr32(g, GPC_UNIT(gpc, 0x0824), 0xc0000000u);
        for (int tpc = 0; tpc < t->tpc_nr[gpc]; tpc++)
            rc |= nv_wr32(g, TPC_UNIT(gpc, tpc, 0x508), 0xffffffffu) |
                  nv_wr32(g, TPC_UNIT(gpc, tpc, 0x50c), 0xffffffffu) |
                  nv_wr32(g, TPC_UNIT(gpc, tpc, 0x224), 0xc0000000u) |  /* tex hww esr */
                  nv_wr32(g, TPC_UNIT(gpc, tpc, 0x084), 0xc0000000u) |
                  nv_wr32(g, TPC_UNIT(gpc, tpc, 0x644), 0x001ffffeu) |  /* shader exceptions */
                  nv_wr32(g, TPC_UNIT(gpc, tpc, 0x64c), 0x0000000fu);
        rc |= nv_wr32(g, GPC_UNIT(gpc, 0x2c90), 0xffffffffu) | nv_wr32(g, GPC_UNIT(gpc, 0x2c94), 0xffffffffu);
    }
    for (int rop = 0; rop < t->rop_nr; rop++)                                /* gf100_gr_init_rop_exceptions */
        rc |= nv_wr32(g, ROP_UNIT(rop, 0x144), 0x40000000u) | nv_wr32(g, ROP_UNIT(rop, 0x070), 0x40000000u) |
              nv_wr32(g, ROP_UNIT(rop, 0x204), 0xffffffffu) | nv_wr32(g, ROP_UNIT(rop, 0x208), 0xffffffffu);
    rc |= nv_wr32(g, 0x400108, 0xffffffffu) | nv_wr32(g, 0x400138, 0xffffffffu) |
          nv_wr32(g, 0x400118, 0xffffffffu) | nv_wr32(g, 0x400130, 0xffffffffu) |
          nv_wr32(g, 0x40011c, 0xffffffffu) | nv_wr32(g, 0x400134, 0xffffffffu) |  /* exception2 */
          nv_wr32(g, 0x400054, 0x34ce3464u);                                      /* init_400054 */
    return rc ? -1 : 0;
}

/* gf100_gr_init up to gf100_gr_init_ctxctl. r->init_step says where it stopped. */
int nv_gr_hw_init(const nv_gpu *g, nv_grctx *r) {
    const nv_grtopo *t = &r->topo;
    r->init_step = NV_GRINIT_MMU;
    if (mask32(g, 0x400500, 0x00010001u, 0) || gpc_mmu(g, r)) return -1;
    r->init_step = NV_GRINIT_MMIO;
    if (pack(g, NV_GR_MMIO, 0)) return -1;
    r->init_step = NV_GRINIT_IDLE;
    if (nv_gr_wait_idle(g)) return -1;
    r->init_step = NV_GRINIT_ZCULL;
    if (nv_wr32(g, GPC_UNIT(0, 0x3018), 1) || zcull(g, t)) return -1;   /* vsc stream master, zcull */
    r->init_step = NV_GRINIT_FBP;
    uint32_t ltcs = nv_rd32(g, 0x100800), fbps = nv_rd32(g, NV_RING_ENUM_FBP);
    if (nv_pri_err(ltcs) || nv_pri_err(fbps) || nv_wr32(g, GPC_BCAST(0x08ac), ltcs) ||
        mask32(g, 0x408850, 0xfu, fbps & 0xfu) || mask32(g, 0x408958, 0xfu, fbps & 0xfu)) return -1;
    r->init_step = NV_GRINIT_EXCEPTIONS;
    if (exceptions(g, t)) return -1;
    r->init_step = NV_GRINIT_DONE;
    return 0;
}

/* ---- the golden context (gf100_grctx_generate_main) ---- */

/* The per-channel pairs (gf100_grctx_patch_wr32), in nouveau's order: gk104 pagepool, gk104
 * bundle, gf100 attrib_cb, gf117 attrib, gk104 patch_ltc. Returns the number of pairs. */
uint32_t nv_grctx_patch(const nv_gpu *g, const nv_grctx *r, uint32_t pair[][2], uint32_t max) {
    const nv_grtopo *t = &r->topo;
    uint32_t n = 0;
#define PATCH(a, d) do { if (n < max) { pair[n][0] = (a); pair[n][1] = (d); } n++; } while (0)
    uint32_t pp = (uint32_t)(nv_arena_va(r->pagepool) >> 8);
    PATCH(0x40800c, pp);
    PATCH(0x408010, 0x80000000u);
    PATCH(0x419004, pp);
    PATCH(0x419008, 0);
    PATCH(0x4064cc, 0x80000000u);
    uint32_t bu = (uint32_t)(nv_arena_va(r->bundle) >> 8);
    uint32_t state_limit = NV_GR_BUNDLE_SIZE / 0x20u;
    if (state_limit > BUNDLE_MIN_GPM_FIFO_DEPTH) state_limit = BUNDLE_MIN_GPM_FIFO_DEPTH;
    PATCH(0x408004, bu);
    PATCH(0x408008, 0x80000000u | (NV_GR_BUNDLE_SIZE >> 8));
    PATCH(0x418808, bu);
    PATCH(0x41880c, 0x80000000u | (NV_GR_BUNDLE_SIZE >> 8));
    PATCH(0x4064c8, (state_limit << 16) | BUNDLE_TOKEN_LIMIT);
    uint32_t at = (uint32_t)(nv_arena_va(r->attrib) >> 12);
    PATCH(0x418810, 0x80000000u | at);
    PATCH(0x419848, 0x10000000u | at);
    uint32_t bo = 0, ao = ATTRIB_NR_MAX * (uint32_t)t->tpc_total;
    PATCH(0x405830, (ATTRIB_NR << 16) | ALPHA_NR);
    PATCH(0x4064c4, ((ALPHA_NR / 4u) << 16) | 0xffffu);
    for (int gpc = 0; gpc < t->gpc_nr; gpc++)
        for (int ppc = 0; ppc < NV_GR_PPC; ppc++) {
            if (!(t->ppc_mask[gpc] & (1u << ppc))) continue;
            uint32_t nt = t->ppc_tpc_nr[gpc][ppc];
            PATCH(PPC_UNIT(gpc, ppc, 0xc0), (1u << 28) | ((ATTRIB_NR * nt) << 16) | bo);  /* timeslice mode 1 */
            bo += ATTRIB_NR_MAX * nt;
            PATCH(PPC_UNIT(gpc, ppc, 0xe4), ((ALPHA_NR * nt) << 16) | ao);
            ao += ALPHA_NR_MAX * nt;
        }
    PATCH(0x17e91c, nv_rd32(g, 0x17e91c));
    PATCH(0x17e920, nv_rd32(g, 0x17e920));
#undef PATCH
    return n;
}

uint32_t nv_grctx_attrib_size(const nv_grtopo *t) {   /* gf100_grctx_generate_attrib_cb_size */
    return 0x20u * (ATTRIB_NR_MAX + ALPHA_NR_MAX) * (uint32_t)t->tpc_total;
}

static void num_tpc_per_gpc(const nv_gpu *g, const nv_grtopo *t, uint32_t reg, int *rc) {
    for (int gpc = 0, i = 0; i < 4; i++) {
        uint32_t data = 0;
        for (int j = 0; j < 8 && gpc < t->gpc_nr; j++, gpc++) data |= (uint32_t)t->tpc_nr[gpc] << (j * 4);
        *rc |= nv_wr32(g, reg + (uint32_t)i * 4u, data);
    }
}

/* gf117_grctx_generate_rop_mapping */
static int rop_mapping(const nv_gpu *g, const nv_grtopo *t) {
    uint32_t data[6] = { 0 }, data2[2] = { 0 };
    int rc = 0;
    for (int i = 0; i < 32; i++) data[i / 6] |= (uint32_t)(t->tile[i] & 0x07) << ((i % 6) * 5);
    uint32_t shift = 0, ntpcv = (uint32_t)t->tpc_total;
    while (!(ntpcv & (1u << 4))) {
        ntpcv = (ntpcv << 1) & 0xffu;   /* nouveau's u8 */
        shift++;
    }
    data2[0] = (ntpcv << 16) | (shift << 21) | (((1u << 5) % ntpcv) << 24);
    for (int i = 1; i < 7; i++) data2[1] |= ((1u << (i + 5)) % ntpcv) << ((i - 1) * 5);
    uint32_t head = ((uint32_t)t->tpc_total << 8) | t->screen_tile_row_offset;
    rc |= nv_wr32(g, 0x418bb8, head);
    for (int i = 0; i < 6; i++) rc |= nv_wr32(g, 0x418b08 + (uint32_t)i * 4u, data[i]);
    rc |= nv_wr32(g, 0x41bfd0, head | data2[0]);
    rc |= nv_wr32(g, 0x41bfe4, data2[1]);
    for (int i = 0; i < 6; i++) rc |= nv_wr32(g, 0x41bf00 + (uint32_t)i * 4u, data[i]);
    rc |= nv_wr32(g, 0x4078bc, head);
    for (int i = 0; i < 6; i++) rc |= nv_wr32(g, 0x40780c + (uint32_t)i * 4u, data[i]);
    return rc ? -1 : 0;
}

/* gk104_grctx_generate_alpha_beta_tables */
static int alpha_beta(const nv_gpu *g, const nv_grtopo *t) {
    int rc = 0;
    for (uint32_t i = 0; i < 32; i++) {
        uint32_t atarget = (uint32_t)t->tpc_total * i / 32u;
        if (atarget < 1) atarget = 1;
        uint32_t btarget = (uint32_t)t->tpc_total - atarget;
        int alpha = atarget < btarget;
        uint64_t amask = 0, bmask = 0;
        for (int gpc = 0; gpc < t->gpc_nr; gpc++)
            for (int ppc = 0; ppc < NV_GR_PPC; ppc++) {
                uint32_t ppc_tpcs = t->ppc_tpc_nr[gpc][ppc], abits, bbits;
                if (alpha) {
                    abits = atarget ? ppc_tpcs : 0;
                    bbits = ppc_tpcs - abits;
                } else {
                    bbits = btarget ? ppc_tpcs : 0;
                    abits = ppc_tpcs - bbits;
                }
                uint32_t pmask = t->ppc_tpc_mask[gpc][ppc];
                while (ppc_tpcs-- > abits) pmask &= pmask - 1u;
                amask |= (uint64_t)pmask << (gpc * 8);
                pmask ^= t->ppc_tpc_mask[gpc][ppc];
                bmask |= (uint64_t)pmask << (gpc * 8);
                atarget -= abits < atarget ? abits : atarget;
                btarget -= bbits < btarget ? bbits : btarget;
                if (abits > 0 || bbits > 0) alpha = !alpha;
            }
        for (int j = 0; j < t->gpc_nr; j += 4, amask >>= 32, bmask >>= 32) {
            rc |= nv_wr32(g, 0x406800 + i * 0x20u + (uint32_t)j, (uint32_t)amask);
            rc |= nv_wr32(g, 0x406c00 + i * 0x20u + (uint32_t)j, (uint32_t)bmask);
        }
    }
    return rc ? -1 : 0;
}

/* gf100_grctx_generate_floorsweep with gk110b's hooks */
static int floorsweep(const nv_gpu *g, const nv_grtopo *t) {
    int rc = 0;
    for (int sm = 0; sm < t->sm_nr; sm++) {
        int gpc = t->sm_gpc[sm], tpc = t->sm_tpc[sm];
        rc |= nv_wr32(g, TPC_UNIT(gpc, tpc, 0x698), (uint32_t)sm) |
              nv_wr32(g, TPC_UNIT(gpc, tpc, 0x4e8), (uint32_t)sm) |
              nv_wr32(g, GPC_UNIT(gpc, 0x0c10 + (uint32_t)tpc * 4u), (uint32_t)sm) |
              nv_wr32(g, TPC_UNIT(gpc, tpc, 0x088), (uint32_t)sm);
        rc |= nv_wr32(g, GPC_UNIT(gpc, 0x0c08), t->tpc_nr[gpc]) |
              nv_wr32(g, GPC_UNIT(gpc, 0x0c8c), t->tpc_nr[gpc]);
    }
    num_tpc_per_gpc(g, t, 0x405870, &rc);   /* ds */
    num_tpc_per_gpc(g, t, 0x406028, &rc);   /* pd */
    if (rc || rop_mapping(g, t) || alpha_beta(g, t)) return -1;
    for (uint32_t i = 0; i < 8; i++) rc |= nv_wr32(g, 0x4064d0 + i * 4u, 0);   /* gf117 dist skip table */
    rc |= nv_wr32(g, 0x405b00, ((uint32_t)t->tpc_total << 8) | (uint32_t)t->gpc_nr);  /* gk104 gpc_tpc_nr */
    rc |= mask32(g, 0x419f78, 0x8u, 0);                                          /* gk110 r419f78 */
    return rc ? -1 : 0;
}

/* Run with the golden channel current on FECS; r->main_step says where it stopped. */
int nv_grctx_main(const nv_gpu *g, nv_grctx *r) {
    const nv_grtopo *t = &r->topo;
    static const int ctx_packs[] = { NV_GRCTX_HUB, NV_GRCTX_GPC_0, NV_GRCTX_ZCULL, NV_GRCTX_GPC_1,
                                     NV_GRCTX_TPC, NV_GRCTX_PPC };
    const nv_gr_init *init;
    uint32_t n, pair[NV_GR_PATCH_MAX][2];
    r->main_step = NV_GRMAIN_LISTS;
    if (nv_wr32(g, NV_PMC_UNK260, 0)) return -1;
    for (uint32_t i = 0; i < sizeof(ctx_packs) / sizeof(ctx_packs[0]); i++)
        if (pack(g, ctx_packs[i], 1)) return -1;
    r->main_step = NV_GRMAIN_IDLE1;
    if (nv_gr_wait_idle(g)) return -1;
    r->main_step = NV_GRMAIN_PATCH;
    uint32_t idle_timeout = nv_rd32(g, 0x404154);
    if (nv_pri_err(idle_timeout) || nv_wr32(g, 0x404154, 0)) return -1;
    n = nv_grctx_patch(g, r, pair, NV_GR_PATCH_MAX);
    if (n > NV_GR_PATCH_MAX) return -1;
    for (uint32_t i = 0; i < n; i++)
        if (nv_wr32(g, pair[i][0], pair[i][1])) return -1;
    r->main_step = NV_GRMAIN_FLOORSWEEP;
    if (mask32(g, 0x418c6c, 0x1u, 0x1u) || mask32(g, 0x41980c, 0x10u, 0x10u) ||    /* gk104 unkn */
        mask32(g, 0x41be08, 0x4u, 0x4u) || mask32(g, 0x4064c0, 0x80000000u, 0x80000000u) ||
        mask32(g, 0x405800, 0x08000000u, 0x08000000u) || mask32(g, 0x419c00, 0x8u, 0x8u) ||
        floorsweep(g, t)) return -1;
    r->main_step = NV_GRMAIN_IDLE2;
    if (nv_gr_wait_idle(g)) return -1;
    r->main_step = NV_GRMAIN_ICMD;
    if (nv_grinit_list(NV_GR_ICMD, &init, &n) || nv_gr_icmd(g, init, n)) return -1;
    r->main_step = NV_GRMAIN_MTHD;
    if (nv_wr32(g, 0x404154, idle_timeout)) return -1;
    if (nv_grinit_list(NV_GR_MTHD_A197, &init, &n) || nv_gr_mthd(g, init, n, 0xa197)) return -1;
    if (nv_grinit_list(NV_GR_MTHD_902D, &init, &n) || nv_gr_mthd(g, init, n, 0x902d)) return -1;
    if (nv_wr32(g, NV_PMC_UNK260, 1)) return -1;
    r->main_step = NV_GRMAIN_IDLE3;
    if (mask32(g, 0x419eb0, 0x1000u, 0x1000u) || nv_gr_wait_idle(g)) return -1;   /* gk110 r419eb0 */
    r->main_step = NV_GRMAIN_DONE;
    return 0;
}
