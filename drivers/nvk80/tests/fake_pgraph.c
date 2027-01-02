/*
 * fake_pgraph.c — PGRAPH's registers and the golden-context rules (fake_pgraph.h says what it models)
 */

#include "fake_pgraph.h"
#include "fake_sm.h"
#include "fake_falcon.h"
#include "fake_fifo.h"
#include "../nv_internal.h"

#define HUB_BASE  0x400000u
#define HUB_WORDS (0x20000u / 4u)
#define GPC_BASE  0x500000u
#define GPC_WORDS (FP_GPC * 0x8000u / 4u)
#define BUNDLES   0x20000u
#define METHODS   (0x4000u / 4u)
#define MARKER    0x60d0c0deu

fake_pgraph_t fake_pgraph;

static uint32_t hub[HUB_WORDS], gpc[GPC_WORDS];
static uint8_t  hub_w[HUB_WORDS], gpc_w[GPC_WORDS];   /* written while the golden channel was current */
static uint32_t bundle[BUNDLES], want[BUNDLES];
static uint8_t  bundle_set[BUNDLES];
static uint32_t m_a197[METHODS], m_902d[METHODS];
static uint8_t  m_a197_set[METHODS], m_902d_set[METHODS];

static uint32_t *slot(uint32_t off, uint8_t **w) {
    if (off >= HUB_BASE && off < HUB_BASE + HUB_WORDS * 4u) {
        if (w) *w = &hub_w[(off - HUB_BASE) / 4u];
        return &hub[(off - HUB_BASE) / 4u];
    }
    if (off >= GPC_BASE && off < GPC_BASE + GPC_WORDS * 4u) {
        if (w) *w = &gpc_w[(off - GPC_BASE) / 4u];
        return &gpc[(off - GPC_BASE) / 4u];
    }
    return 0;
}

static uint32_t reg(uint32_t off) {
    uint32_t *p = slot(off, 0);
    return p ? *p : 0;
}

uint32_t fake_pgraph_reg(uint32_t off) { return reg(off); }

static int written(uint32_t off) {
    uint8_t *w = 0;
    return slot(off, &w) && *w;
}

static void clear(void *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) ((uint8_t *)p)[i] = 0;
}

void fake_pgraph_reset(void) {
    clear(hub, sizeof(hub));
    clear(gpc, sizeof(gpc));
    clear(hub_w, sizeof(hub_w));
    clear(gpc_w, sizeof(gpc_w));
    clear(bundle, sizeof(bundle));
    clear(bundle_set, sizeof(bundle_set));
    clear(m_a197, sizeof(m_a197));
    clear(m_902d, sizeof(m_902d));
    clear(m_a197_set, sizeof(m_a197_set));
    clear(m_902d_set, sizeof(m_902d_set));
    fake_pgraph.icmd_busy = 0;
    fake_pgraph.fe_reset = 0;
    fake_pgraph.mmio_at_start = 0;
}

void fake_pgraph_init(int ngpc) {
    clear(&fake_pgraph, sizeof(fake_pgraph));
    fake_pgraph.ngpc = ngpc > FP_GPC ? FP_GPC : ngpc;
    fake_pgraph.bad_index = -1;
    for (int i = 0; i < FP_GPC; i++) {
        fake_pgraph.tpcs[i] = 3;
        fake_pgraph.ppc[i][0] = 0x5;
        fake_pgraph.ppc[i][1] = 0x2;
    }
    fake_pgraph_reset();
}

static int golden_live(void) {
    return fake_gr.fecs.ctx_ready && (fake_gr.fecs.chan_addr & 0x80000000u);
}

int fake_pgraph_rd(uint32_t off, uint32_t *v) {
    if (off == 0x400700) {
        *v = fake_pgraph.icmd_busy > 0 ? 0x4u : 0;
        if (fake_pgraph.icmd_busy > 0) fake_pgraph.icmd_busy--;
        return 1;
    }
    if (off == 0x40060c) { *v = 0; return 1; }   /* never busy */
    if (off >= GPC_BASE && off < GPC_BASE + FP_GPC * 0x8000u) {
        uint32_t i = (off - GPC_BASE) / 0x8000u, r = off & 0x7fffu;
        if ((int)i >= fake_pgraph.ngpc) { *v = 0xbadf1100u; return 1; }
        if (r == 0xc30 || r == 0xc34) { *v = fake_pgraph.ppc[i][(r - 0xc30) / 4u]; return 1; }
    }
    uint32_t *p = slot(off, 0);
    if (!p) return 0;
    *v = *p;
    return 1;
}

int fake_pgraph_wr(uint32_t off, uint32_t v) {
    uint8_t *w = 0;
    uint32_t *p = slot(off, &w);
    if (!p) return 0;
    if (off == 0x400200) {   /* send a bundle */
        if (!(reg(0x400208) & 0x80000000u) || fake_pgraph.icmd_busy > 0) fake_pgraph.icmd_lost++;
        else if (v < BUNDLES) {
            bundle[v] = fake_pgraph.icmd_data;
            bundle_set[v] = 1;
            fake_pgraph.icmd_sent++;
            fake_pgraph.icmd_busy = 2;
        }
    }
    if (off == 0x400204) fake_pgraph.icmd_data = v;
    if (off == 0x40448c) fake_pgraph.mthd_data = v;
    if (off == 0x404488 && (v & 0x80000000u)) {   /* a plain write (the pack clears it) sends nothing */
        uint32_t klass = v & 0xffffu, m = ((v >> 16) & 0x3fffu) << 2;   /* method << 14: bits 16-29 */
        uint32_t *store = klass == 0xa197u ? m_a197 : klass == 0x902du ? m_902d : 0;
        uint8_t *set = klass == 0xa197u ? m_a197_set : m_902d_set;
        if (!store || m / 4u >= METHODS) fake_pgraph.mthd_bad++;
        else {
            store[m / 4u] = fake_pgraph.mthd_data;
            set[m / 4u] = 1;
            fake_pgraph.mthd_sent++;
        }
    }
    *p = v;
    if (golden_live()) *w = 1;
    return 1;
}

void fake_pgraph_fecs_wr(uint32_t r, uint32_t v) {
    if (r != 0x614 || !fake_gr.fecs.ctx_ready) return;
    if (v == 0x70) fake_pgraph.fe_reset = 1;
    else if (fake_pgraph.fe_reset == 1 && (v & 0x700u) == 0x700u) fake_pgraph.fe_reset = 2;
}

/* every register of a list holds its data (the last write of it in the list, as the pack leaves it) */
/* gf100_gr_init writes these again after the pack (zcull, LTC and ROP FBP counts, PGRAPH enable,
 * exceptions) */
static int rewritten(uint32_t a) {
    if (a >= 0x418980 && a <= 0x41898c) return 1;   /* zcull bank map */
    static const uint32_t R[] = { 0x400100, 0x400108, 0x400118, 0x40011c, 0x400124, 0x400130, 0x400134,
                                  0x400138, 0x40013c, 0x400054, 0x400500, 0x404000, 0x404490, 0x404600,
                                  0x405840, 0x405844, 0x406018, 0x407020, 0x408030, 0x408850, 0x408958,
                                  0x4188ac, 0x41bfd4, 0x419cc0, 0x419eb4 };
    for (uint32_t i = 0; i < sizeof(R) / sizeof(R[0]); i++)
        if (R[i] == a) return 1;
    return 0;
}

static int holds_list(const nv_gr_init *init, uint32_t n, int skip_rewritten) {
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch) {
            uint32_t last = init[i].data;
            for (uint32_t j = i + 1; j < n; j++)
                if (a >= init[j].addr && a < init[j].addr + init[j].count * init[j].pitch &&
                    (a - init[j].addr) % init[j].pitch == 0) last = init[j].data;
            if (reg(a) != last && !(skip_rewritten && rewritten(a))) return 0;
        }
    return 1;
}

void fake_pgraph_fecs_start(void) {
    const nv_gr_init *init;
    uint32_t n;
    fake_pgraph.mmio_at_start = nv_grinit_list(NV_GR_MMIO, &init, &n) == 0 && holds_list(init, n, 1) &&
                                reg(0x400500) == 0x00010001u;
}

static int lists_written(void) {
    static const int which[] = { NV_GRCTX_HUB, NV_GRCTX_GPC_0, NV_GRCTX_ZCULL, NV_GRCTX_GPC_1, NV_GRCTX_TPC,
                                 NV_GRCTX_PPC };
    for (uint32_t k = 0; k < sizeof(which) / sizeof(which[0]); k++) {
        const nv_gr_init *init;
        uint32_t n;
        if (nv_grctx_list(which[k], &init, &n)) return 0;
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch)
                if (!written(a)) return 0;
    }
    return 1;
}

/* the engine's bundle (or method) state equals what the whole list leaves */
static int bundles_ok(void) {
    const nv_gr_init *init;
    uint32_t n;
    if (nv_grinit_list(NV_GR_ICMD, &init, &n)) return 0;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch)
            want[a] = init[i].data;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch)
            if (!bundle_set[a] || bundle[a] != want[a]) return 0;
    return !fake_pgraph.icmd_lost;
}

static int methods_ok(int which, const uint32_t *store, const uint8_t *set) {
    const nv_gr_init *init;
    uint32_t n;
    if (nv_grinit_list(which, &init, &n)) return 0;
    for (uint32_t i = 0; i < METHODS; i++) want[i] = 0;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch)
            want[a / 4u] = init[i].data;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t a = init[i].addr; a < init[i].addr + init[i].count * init[i].pitch; a += init[i].pitch)
            if (!set[a / 4u] || store[a / 4u] != want[a / 4u]) return 0;
    return !fake_pgraph.mthd_bad;
}

static int floorswept(void) {
    int total = 0;
    for (int i = 0; i < fake_pgraph.ngpc; i++) total += fake_pgraph.tpcs[i];
    if (!written(0x405b00) || reg(0x405b00) != ((uint32_t)total << 8 | (uint32_t)fake_pgraph.ngpc)) return 0;
    for (int i = 0; i < fake_pgraph.ngpc; i++)
        for (int t = 0; t < fake_pgraph.tpcs[i]; t++)
            if (!written(0x504000u + (uint32_t)i * 0x8000u + (uint32_t)t * 0x800u + 0x698u)) return 0;
    return 1;
}

void fake_pgraph_save(uint64_t inst, uint64_t image_pa) {
    (void)inst;
    uint32_t miss = 0;
    if (!fake_pgraph.mmio_at_start) miss |= FP_NO_MMIO;
    if (fake_pgraph.fe_reset != 2) miss |= FP_NO_FE_RESET;
    if (!lists_written()) miss |= FP_NO_LISTS;
    if (!bundles_ok()) miss |= FP_NO_ICMD;
    if (!methods_ok(NV_GR_MTHD_A197, m_a197, m_a197_set) || !methods_ok(NV_GR_MTHD_902D, m_902d, m_902d_set))
        miss |= FP_NO_MTHD;
    if (!floorswept()) miss |= FP_NO_FLOORSWEEP;
    if (!written(0x40800c) || !written(0x408004) || !written(0x418810) || !written(0x405830)) miss |= FP_NO_PATCH;
    if (!written(0x404154) || reg(0x404154) == 0) miss |= FP_NO_IDLE_TIMEOUT;
    fake_pgraph.saves++;
    fake_pgraph.golden_missing = miss;
    fake_pgraph.golden_ok = miss == 0;
    fake_vram_wr(image_pa + 0x200, miss ? 0 : MARKER);
    clear(hub_w, sizeof(hub_w));
    clear(gpc_w, sizeof(gpc_w));
}

/* the pair (addr, data) in the channel's MMIO list, or 0 */
static int find_pair(uint64_t list, uint32_t n, uint32_t addr, uint32_t *data) {
    for (uint32_t i = 0; i < n; i++)
        if (fake_vram_rd(list + i * 8u) == addr) { *data = fake_vram_rd(list + i * 8u + 4); return 1; }
    return 0;
}

void fake_pgraph_load(int c, uint64_t inst) {
    uint64_t img, list, pa;
    uint32_t lo = fake_vram_rd(inst + 0x210), hi = fake_vram_rd(inst + 0x214), pp, bu, at, ab;
    if (c < 0 || c >= 8) return;
    fake_pgraph.loads++;
    fake_pgraph.ctx_ok[c] = 0;
    if (!(lo & 4u) || fake_translate(inst, (((uint64_t)hi << 32) | lo) & ~(uint64_t)0xfffu, &img)) return;
    uint32_t n = fake_vram_rd(img), lva = fake_vram_rd(img + 4);
    if (fake_vram_rd(img + 0x200) != MARKER || n == 0 || n > 512 || fake_translate(inst, (uint64_t)lva << 8, &list))
        return;
    if (!find_pair(list, n, 0x40800c, &pp) || !find_pair(list, n, 0x408004, &bu) ||
        !find_pair(list, n, 0x418810, &at) || !find_pair(list, n, 0x405830, &ab) || !(at & 0x80000000u) ||
        fake_translate(inst, (uint64_t)pp << 8, &pa) || fake_translate(inst, (uint64_t)bu << 8, &pa) ||
        fake_translate(inst, (uint64_t)(at & 0x0fffffffu) << 12, &pa))
        return;
    fake_pgraph.ctx_ok[c] = 1;
}

enum { FL_NO_CODE = 1, FL_NO_TEMP, FL_QMD, FL_NO_CB0, FL_REGS, FL_GRID, FL_SHARED, FL_SM };

static int vread(uint64_t inst, uint64_t va, uint32_t *v) {
    uint64_t pa;
    if (fake_translate(inst, va, &pa)) return -1;
    *v = fake_vram_rd(pa);
    return 0;
}

/* SKED's own words of a QMD: inner get and put, span list 0; next QMD = itself (as read back on the die) */
static void sked_words(uint64_t va, uint64_t pa) {
    for (uint32_t i = 0; i < 3; i++) fake_vram_wr(pa + (48u + i) * 4u, 0);
    fake_vram_wr(pa + 51u * 4u, (uint32_t)(va >> 8));
}

static void sked(uint64_t inst, uint64_t va) {
    uint64_t pa;
    if (fake_translate(inst, va, &pa)) return;
    int seen = 0;
    for (int i = 0; i < fake_pgraph.nsked; i++) {
        sked_words(fake_pgraph.sked_va[i], fake_pgraph.sked_pa[i]);
        seen |= fake_pgraph.sked_pa[i] == pa;
    }
    sked_words(va, pa);
    if (seen) return;
    if (fake_pgraph.nsked == 64) {   /* the oldest goes */
        for (int i = 1; i < 64; i++) {
            fake_pgraph.sked_va[i - 1] = fake_pgraph.sked_va[i];
            fake_pgraph.sked_pa[i - 1] = fake_pgraph.sked_pa[i];
        }
        fake_pgraph.nsked = 63;
    }
    fake_pgraph.sked_va[fake_pgraph.nsked] = va;
    fake_pgraph.sked_pa[fake_pgraph.nsked++] = pa;
}

/* LAUNCH: the QMD, then the grid on the functional SM (fake_sm.c), then release 0 */
static void launch(uint64_t inst) {
    uint32_t q[64], w;
    fake_pgraph.launch_err = 0;
    for (uint32_t i = 0; i < 64; i++)
        if (vread(inst, fake_pgraph.desc_va + i * 4u, &q[i])) { fake_pgraph.launch_err = FL_QMD; return; }
    sked(inst, fake_pgraph.desc_va);
    if (!fake_pgraph.code_va || vread(inst, fake_pgraph.code_va + q[8], &w)) { fake_pgraph.launch_err = FL_NO_CODE; return; }
    if (!fake_pgraph.temp_va || !fake_pgraph.temp_size || vread(inst, fake_pgraph.temp_va, &w)) {
        fake_pgraph.launch_err = FL_NO_TEMP;
        return;
    }
    fake_sm_launch l = {
        .inst = inst, .code_va = fake_pgraph.code_va + q[8],
        .grid = { q[12], q[13] & 0xffffu, q[13] >> 16 }, .block = { q[18] >> 16, q[19] & 0xffffu, q[19] >> 16 },
        .regs = q[46] >> 24, .shared = q[17] & 0x3ffffu, .barriers = (q[45] >> 27) & 0x1fu,
        .cb0_va = ((uint64_t)(q[30] & 0xffu) << 32) | q[29], .cb0_size = q[30] >> 15,
    };
    /* the die trapped LAUNCH (GR intr bit 21, 0x400704 = LAUNCH) on a cb0 size of 16 bytes; Mesa's
     * sizes are all multiples of 256 [inferred: the rule is 256-byte units] */
    if (!(q[20] & 1u) || !l.cb0_size || (l.cb0_size & 0xffu) || vread(inst, l.cb0_va, &w)) {
        fake_pgraph.launch_err = FL_NO_CB0;
        return;
    }
    if (!l.regs) { fake_pgraph.launch_err = FL_REGS; return; }
    if (!l.grid[0] || !l.grid[1] || !l.grid[2] || !l.block[0] || !l.block[1] || !l.block[2]) {
        fake_pgraph.launch_err = FL_GRID;
        return;
    }
    /* the die trapped LAUNCH (SKED, as for cb0) on a shared size of 16 bytes; Mesa aligns it to 0x100 */
    if (l.shared & 0xffu) { fake_pgraph.launch_err = FL_SHARED; return; }
    uint32_t l1 = (q[20] >> 29) & 7u;   /* L1_CONFIGURATION: 16, 32, 48 KB directly addressable */
    if (l1 < 1 || l1 > 3 || l.shared > l1 * 0x4000u) { fake_pgraph.launch_err = FL_SHARED; return; }
    fake_sm_hook.bad_store = fake_pgraph.bad_index;
    fake_sm_hook.no_writes = fake_pgraph.no_writes;
    fake_sm_hook.stores = 0;
    if (fake_pgraph.hang) { fake_pgraph.launch_err = FL_SM; return; }
    if (fake_sm_run(&l, &fake_pgraph.sm) != FSM_OK) { fake_pgraph.launch_err = FL_SM; return; }   /* a trap: never ends */
    fake_pgraph.ran_threads += (int)fake_pgraph.sm.threads;
    fake_pgraph.clock += 1000u + fake_pgraph.sm.insns;   /* a timestamp that moves forward with the work */
    if (q[6] & (1u << 10)) {   /* SEMAPHORE_RELEASE_ENABLE0: one word (bit 799) or four (payload, 0, timestamp) */
        uint64_t pa, va = ((uint64_t)(q[24] & 0xffu) << 32) | q[23];
        if (!fake_translate(inst, va, &pa)) {
            fake_vram_wr(pa, q[25]);
            if (!(q[24] >> 31)) {
                fake_vram_wr(pa + 4, 0);
                fake_vram_wr(pa + 8, (uint32_t)fake_pgraph.clock);
                fake_vram_wr(pa + 12, (uint32_t)(fake_pgraph.clock >> 32));
            }
        }
    }
    fake_pgraph.launches++;
}

int fake_pgraph_method(int c, uint64_t inst, uint32_t m, uint32_t d) {
    static uint32_t sem[3];
    uint64_t pa;
    if (c < 0 || c >= 8) return 0;
    if (!fake_pgraph.ctx_ok[c]) return 1;   /* consumed, no effect: the die before GR init */
    if (m >= 0x180 && m <= 0x190) fake_pgraph.i2m_reg[(m - 0x180) / 4u] = d;
    else if (m == 0x1b4) {
        uint64_t va = ((uint64_t)(fake_pgraph.i2m_reg[2] & 0xffu) << 32) | fake_pgraph.i2m_reg[3];
        if (!fake_translate(inst, va, &pa)) { fake_vram_wr(pa, d); fake_pgraph.i2m++; }
    } else if (m >= 0x1b00 && m <= 0x1b08) sem[(m - 0x1b00) / 4u] = d;
    else if (m == 0x1b0c && (d & 3u) == 0) {
        uint64_t va = ((uint64_t)(sem[0] & 0xffu) << 32) | sem[1];
        if (!fake_translate(inst, va, &pa)) { fake_vram_wr(pa, sem[2]); fake_pgraph.sems++; }
    }
    else if (m == 0x1608) fake_pgraph.code_va = (fake_pgraph.code_va & 0xffffffffu) | (uint64_t)d << 32;
    else if (m == 0x160c) fake_pgraph.code_va = (fake_pgraph.code_va & ~(uint64_t)0xffffffffu) | d;
    else if (m == 0x790) fake_pgraph.temp_va = (fake_pgraph.temp_va & 0xffffffffu) | (uint64_t)d << 32;
    else if (m == 0x794) fake_pgraph.temp_va = (fake_pgraph.temp_va & ~(uint64_t)0xffffffffu) | d;
    else if (m == 0x2e8) fake_pgraph.temp_size = d;
    else if (m == 0x248) fake_pgraph.fw_0248++;
    else if (m == 0x2b4) fake_pgraph.desc_va = (uint64_t)d << 8;
    else if (m == 0x2bc && d == 3) launch(inst);
    return 1;
}
