/*
 * fake_fifo.c — die 0's MMU and PFIFO for the host tests (what it models: fake_fifo.h)
 */

#include "fake_fifo.h"
#include "fake_pgraph.h"
#include "fake_nv.h"

#include <string.h>

fake_fifo_t fake_fifo;

static uint32_t sem_a[FAKE_CHAN], sem_b[FAKE_CHAN], sem_c[FAKE_CHAN];
static uint32_t ce_reg[FAKE_CHAN][0x120];   /* copy-engine methods 0x100..0x57c, by (m - 0x100) / 4 */

/* PTOP as a K80's dies report it: GR runlist 0, CE0 4, CE1 5, CE2 0 */
static const uint32_t PTOP[16] = { 0x8006183e, 0x00000003, 0x90828c3e, 0x00000007, 0x94a30e3e,
                                   0x0000000b, 0x9c03aa3e, 0x0000000f, 0x8428a23e, 0x00000023,
                                   0x8840023e, 0x00000027, 0x8c679e3e, 0x0000002b, 0x98c8243e,
                                   0x0000002f };

void fake_fifo_init(void) {
    memset(&fake_fifo, 0, sizeof(fake_fifo));
    memset(sem_a, 0, sizeof(sem_a));
    memset(sem_b, 0, sizeof(sem_b));
    memset(sem_c, 0, sizeof(sem_c));
    memset(ce_reg, 0, sizeof(ce_reg));
    fake_fifo.mmu_ctrl = 0x00208001u;   /* 64 KB big pages, as devinit leaves it */
    fake_fifo.pbdma_en = 7;
}

static void fault(uint64_t inst, uint64_t va, uint32_t reason) {
    fake_fifo.intr |= 0x10000000u;
    fake_fifo.fault_id |= 1u << 7;
    fake_fifo.fault[0] = (uint32_t)(inst >> 12);
    fake_fifo.fault[1] = (uint32_t)va;
    fake_fifo.fault[2] = (uint32_t)(va >> 32);
    fake_fifo.fault[3] = reason | 0x40u | (6u << 8);
}

/* a GPU read of VRAM: it must have been BAR-flushed since the host wrote it */
static int gpu_rd(uint64_t pa, uint32_t *v) {
    if (fake_vram_page_gen(pa) > fake_fifo.bar_gen) {
        fake_fifo.memreq++;
        fake_fifo.intr |= 0x20000000u;
        return -1;
    }
    *v = fake_vram_rd(pa);
    return 0;
}

/* the MMU's walk for the VM of instance block inst; 0 ok */
static int translate(uint64_t inst, uint64_t va, uint64_t *pa) {
    uint32_t lo, hi, llo, lhi;
    if (gpu_rd(inst + 0x200, &lo) || gpu_rd(inst + 0x204, &hi) || gpu_rd(inst + 0x208, &llo) ||
        gpu_rd(inst + 0x20c, &lhi)) return -1;
    if (lo & 3u) { fault(inst, va, 0x0a); return -1; }                  /* UNSUPPORTED_APERTURE */
    uint64_t pd = (((uint64_t)hi << 32) | lo) & ~(uint64_t)0xFFFu;
    if (va > (((uint64_t)lhi << 32) | llo)) { fault(inst, va, 0x03); return -1; }   /* VA_LIMIT */
    int shift = (fake_fifo.mmu_ctrl & 1u) ? 26 : 27;
    uint64_t pde = pd + (va >> shift) * 8u;
    if (fake_vram_entry_gen(pde) > fake_fifo.tlb_gen || fake_fifo.tlb_pd != (uint32_t)(pd >> 12)) {
        fault(inst, va, 0x00);                                          /* stale: PDE */
        return -1;
    }
    uint32_t ph;
    if (gpu_rd(pde + 4, &ph)) return -1;
    if ((ph & 3u) != 1u) { fault(inst, va, 0x00); return -1; }
    uint64_t pte = ((uint64_t)(ph & ~0xFu) << 8) + ((va >> 12) & ((1u << (shift - 12)) - 1u)) * 8u;
    if (fake_vram_entry_gen(pte) > fake_fifo.tlb_gen) { fault(inst, va, 0x02); return -1; }
    uint32_t tl, th;
    if (gpu_rd(pte, &tl) || gpu_rd(pte + 4, &th)) return -1;
    if (!(tl & 1u)) { fault(inst, va, 0x02); return -1; }              /* PTE */
    if (th & 6u) { fault(inst, va, 0x0a); return -1; }
    *pa = ((uint64_t)(tl & ~0xFu) << 8) | (va & 0xFFFu);
    return 0;
}

static uint64_t inst_of(int c) { return (uint64_t)(fake_fifo.ccsr_inst[c] & 0x0FFFFFFFu) << 12; }

/* KEPLER_DMA_COPY_A by physical address (what nv_ce.c uses): the methods from 0x240 to 0x41c */
static uint32_t *loc(int target, uint64_t pa, uint64_t len) {   /* host RAM (target 1) */
    return target == 1 ? (uint32_t *)(void *)fake_dma_ptr(pa, len) : 0;
}

static void ce_launch(int c, uint32_t d) {
    uint32_t *r = ce_reg[c];
#define R(m) r[((m) - 0x100) / 4]
    uint64_t in = ((uint64_t)(R(0x400) & 0xFFu) << 32) | R(0x404), out = ((uint64_t)(R(0x408) & 0xFFu) << 32) | R(0x40c);
    uint32_t pin = R(0x410), pout = R(0x414), line = R(0x418), count = (d & 0x200u) ? R(0x41c) : 1;
    int st = (int)(R(0x260) & 3u), dt = (int)(R(0x264) & 3u);
    if ((d & 3u) == 0) goto sem;   /* no transfer */
    if (!(d & 0x1000u) || !(d & 0x2000u) || !(d & 0x80u) || !(d & 0x100u)) { fake_fifo.ce_err++; return; }  /* not ours */
    if ((st == 1 || dt == 1) && !fake_can_dma(0)) { fake_fifo.ce_err++; fake_fifo.ce_aborts++; return; }    /* master abort */
    for (uint32_t l = 0; l < count; l++)
        for (uint32_t o = 0; o < line; o += 4) {
            uint64_t sa = in + (uint64_t)l * pin + o, da = out + (uint64_t)l * pout + o;
            uint32_t v;
            if (st == 0) v = fake_vram_rd(sa) ^ (fake_fifo.ce_flip_addr && sa == fake_fifo.ce_flip_addr ? 1u : 0u);
            else { uint32_t *p = loc(st, sa, 4); if (!p) { fake_fifo.ce_err++; return; } v = *p; }
            if (dt == 0) fake_vram_wr(da, v);
            else { uint32_t *p = loc(dt, da, 4); if (!p) { fake_fifo.ce_err++; return; } *p = v; }
        }
    fake_fifo.ce_copies++;
    fake_fifo.ce_bytes += (uint64_t)line * count;
sem:
    if (((d >> 3) & 3u) == 1u) {
        uint64_t pa, va = ((uint64_t)(R(0x240) & 0xFFu) << 32) | R(0x244);
        extern int fake_translate(uint64_t inst, uint64_t va, uint64_t *pa);
        if (fake_translate(inst_of(c), va, &pa) == 0) fake_vram_wr(pa, R(0x248));
    }
#undef R
}

static void method(int c, int subc, uint32_t m, uint32_t d) {
    fake_fifo.last_mthd = m;
    fake_fifo.last_data = d;
    if (m >= 0x100 && fake_fifo.ccsr_runl[c] == 0 && fake_fifo.klass[c][subc] == 0xa1c0u) {
        fake_fifo.gr_methods++;
        fake_pgraph_method(c, inst_of(c), m, d);
        return;
    }
    if (m >= 0x100) {
        if (fake_fifo.klass[c][subc] != 0xa0b5u || fake_fifo.ccsr_runl[c] != 4 || m >= 0x580) { fake_fifo.method_err++; return; }
        ce_reg[c][(m - 0x100) / 4] = d;
        if (m == 0x300) ce_launch(c, d);
        return;
    }
    switch (m) {
    case 0x000:
        fake_fifo.klass[c][subc] = d & 0xFFFFu;
        if (fake_fifo.ccsr_runl[c] == 0) fake_pgraph_wr(0x404200u + (uint32_t)subc * 4u, d & 0xFFFFu);
        break;
    case 0x010: sem_a[c] = d; break;
    case 0x014: sem_b[c] = d; break;
    case 0x018: sem_c[c] = d; break;
    case 0x01c: {
        if ((d & 0xFu) != 2u) { fake_fifo.method_err++; break; }
        uint64_t pa, va = ((uint64_t)(sem_a[c] & 0xFFu) << 32) | (sem_b[c] & ~3u);
        if (translate(inst_of(c), va, &pa)) break;
        fake_vram_wr(pa, sem_c[c]);
        if (!(d & 0x01000000u)) { fake_vram_wr(pa + 4, 0); fake_vram_wr(pa + 8, 1); fake_vram_wr(pa + 12, 0); }
        fake_fifo.releases++;
        break;
    }
    default: break;
    }
}

int fake_translate(uint64_t inst, uint64_t va, uint64_t *pa) { return translate(inst, va, pa); }

static int pb_word(int c, uint64_t va, uint32_t *w) {
    uint64_t pa;
    return translate(inst_of(c), va, &pa) || gpu_rd(pa, w);
}

static int run_pb(int c, uint64_t va, uint32_t len) {
    uint32_t i = 0, h, d;
    while (i < len) {
        if (pb_word(c, va + i++ * 4u, &h)) return -1;
        uint32_t op = h >> 29, cnt = (h >> 16) & 0x1FFFu, subc = (h >> 13) & 7u, m = (h & 0xFFFu) << 2;
        if (op == 4) { method(c, (int)subc, m, cnt); continue; }
        if (op != 1 && op != 3 && op != 5) { fake_fifo.method_err++; return -1; }
        for (uint32_t k = 0; k < cnt; k++) {
            if (i >= len || pb_word(c, va + i++ * 4u, &d)) return -1;
            method(c, (int)subc, m, d);
            if (op == 1 || (op == 5 && k == 0)) m += 4;
        }
    }
    return 0;
}

static int engine_up(uint32_t runl) {
    uint32_t pmc = fake_get_reg(0, NV_PMC_ENABLE);
    if (runl == 4) return (pmc >> 6) & 1u;
    if (runl == 5) return (pmc >> 7) & 1u;
    if (runl == 0) return ((pmc >> 12) & 1u) && fake_gr.fecs.ctx_ready;   /* GR: FECS must be up */
    return 0;
}

static void run(int c) {
    uint64_t in = inst_of(c);
    if (fake_fifo.ccsr_runl[c] == 0) fake_pgraph_load(c, in);   /* GR loads the channel's context */
    uint32_t lo, hi, get, userd_lo, userd_hi;
    if (gpu_rd(in + 0x48, &lo) || gpu_rd(in + 0x4c, &hi) || gpu_rd(in + 0x14, &get) ||
        gpu_rd(in + 0x08, &userd_lo) || gpu_rd(in + 0x0c, &userd_hi)) return;
    uint64_t base = ((uint64_t)(hi & 0xFFu) << 32) | lo, userd = ((uint64_t)userd_hi << 32) | (userd_lo & ~0x1FFu);
    uint32_t n = 1u << ((hi >> 16) & 0x1Fu);
    if (fake_fifo.gp_put[c] >= n) { fake_fifo.gpptr_err++; fake_fifo.intr |= 0x20000000u; return; }   /* GPPTR */
    while (get != fake_fifo.gp_put[c]) {
        uint64_t e;
        uint32_t w0, w1;
        if (translate(in, base + get * 8u, &e) || gpu_rd(e, &w0) || gpu_rd(e + 4, &w1)) return;
        if (run_pb(c, ((uint64_t)(w1 & 0xFFu) << 32) | (w0 & ~3u), (w1 >> 10) & 0x1FFFFFu)) return;
        get = (get + 1) % n;
        fake_vram_wr(userd + 0x88, get);
        fake_vram_wr(in + 0x14, get);
    }
    fake_fifo.pending[c] = 0;
}

static void schedule(void) {
    for (uint32_t r = 0; r < 16; r++)
        for (int k = 0; k < fake_fifo.runl_count[r]; k++) {
            uint32_t c = fake_fifo.runl_chid[r][k];
            if (c < FAKE_CHAN && (fake_fifo.ccsr_inst[c] & 0x80000000u) && fake_fifo.enabled[c] &&
                fake_fifo.pending[c] && fake_fifo.ccsr_runl[c] == r && engine_up(r))
                run((int)c);
        }
}

static void bind(int c) {
    if (!(fake_fifo.bar1_userd & 0x10000000u) || !(fake_fifo.bar1_inst & 0x80000000u)) {
        fake_fifo.bind_err = 0x02;   /* SNOOP_WITHOUT_BAR1 */
        fake_fifo.intr |= 1u;
        return;
    }
    uint64_t in = inst_of(c);
    uint32_t sig, lo, hi, put, get;
    if (gpu_rd(in + 0x10, &sig) || gpu_rd(in + 0x08, &lo) || gpu_rd(in + 0x0c, &hi) || gpu_rd(in + 0x14, &get))
        return;
    if (sig != 0xface || (lo & 3u)) { fake_fifo.intr |= 0x20000000u; return; }   /* SIGNATURE */
    if (gpu_rd((((uint64_t)hi << 32) | (lo & ~0x1FFu)) + 0x8c, &put)) return;
    fake_fifo.gp_put[c] = put;
    fake_fifo.pending[c] = put != get;
    fake_fifo.binds[c]++;
}

int fake_fifo_rd(uint32_t off, uint32_t *v) {
    if (off == NV_MMU_CTRL) { *v = (fake_fifo.mmu_ctrl & 1u) | 0x00208000u; return 1; }
    if (off == NV_LTC_LPG) { *v = fake_fifo.ltc_lpg; return 1; }
    if (off == NV_BAR_FLUSH) { *v = 0; return 1; }
    if (off == 0x001704) { *v = fake_fifo.bar1_inst; return 1; }
    if (off == 0x002254) { *v = fake_fifo.bar1_userd; return 1; }
    if (off == 0x000204) { *v = fake_fifo.pbdma_en; return 1; }
    if (off == 0x002100) { *v = fake_fifo.intr; return 1; }
    if (off == 0x00252c) { *v = fake_fifo.bind_err; return 1; }
    if (off == NV_FIFO_FAULT_ID) { *v = fake_fifo.fault_id; return 1; }
    if (off >= 0x002800 && off < 0x002a00) { *v = fake_fifo.fault[(off & 0xFu) / 4]; return 1; }
    if (off >= 0x002284 && off < 0x002284 + 16 * 8 && !((off - 0x002284) & 7u)) { *v = 0; return 1; }
    if (off == 0x002634) { *v = fake_fifo.preempts ? 1 : 0; return 1; }   /* pending bit 20 clear */
    if (off >= 0x002390 && off < 0x0023a0) {
        static const uint32_t map[4] = { 0x01, 0x6e, 0x10, 0xbad0011f };
        *v = map[(off - 0x002390) / 4];
        return 1;
    }
    if (off >= 0x022700 && off < 0x022800) { *v = (off - 0x022700) / 4 < 16 ? PTOP[(off - 0x022700) / 4] : 0; return 1; }
    if (off >= 0x800000 && off < 0x800000 + FAKE_CHAN * 8) {
        int c = (int)((off - 0x800000) / 8);
        *v = (off & 4) ? (fake_fifo.ccsr_runl[c] << 16) | (uint32_t)fake_fifo.enabled[c] |
                         (fake_fifo.pending[c] ? 0x11000000u : 0)
                       : fake_fifo.ccsr_inst[c];
        return 1;
    }
    if (off >= 0x040000 && off < 0x048000) { *v = 0; return 1; }
    return 0;
}

int fake_fifo_wr(uint32_t off, uint32_t v) {
    if (off == NV_MMU_CTRL) { fake_fifo.mmu_ctrl = v & 1u; return 1; }
    if (off == NV_LTC_LPG) { fake_fifo.ltc_lpg = v; return 1; }
    if (off == 0x100cb8) { fake_fifo.tlb_pdb = v; return 1; }
    if (off == 0x100cbc) {
        if (v & 0x80000000u) {
            fake_fifo.tlb_gen = fake_vram_gen();
            fake_fifo.tlb_pd = fake_fifo.tlb_pdb >> 4;
            fake_fifo.tlb_flushes++;
        }
        return 1;
    }
    if (off == NV_BAR_FLUSH) {
        if (v & 1u) { fake_fifo.bar_gen = fake_vram_gen(); fake_fifo.bar_flushes++; }
        return 1;
    }
    if (off == 0x001704) { fake_fifo.bar1_inst = v; return 1; }
    if (off == 0x002254) { fake_fifo.bar1_userd = v; return 1; }
    if (off == 0x000204) { fake_fifo.pbdma_en = v & 7u; return 1; }
    if (off == 0x002100) { fake_fifo.intr &= ~v; return 1; }
    if (off == 0x002140) { fake_fifo.intren = v; return 1; }
    if (off == NV_FIFO_FAULT_ID) { fake_fifo.fault_id &= ~v; return 1; }
    if (off == 0x002270) { fake_fifo.runl_base = v; return 1; }
    if (off == 0x002274) {
        uint32_t r = (v >> 20) & 0xFu, n = v & 0xFFFFu;
        uint64_t base = (uint64_t)(fake_fifo.runl_base & 0x0FFFFFFFu) << 12;
        if ((fake_fifo.runl_base >> 28) & 3u) return 1;   /* not VRAM: ignored */
        fake_fifo.runl_count[r] = 0;
        for (uint32_t i = 0; i < n && i < FAKE_CHAN; i++) {
            uint32_t w;
            if (gpu_rd(base + i * 8u, &w)) return 1;
            fake_fifo.runl_chid[r][fake_fifo.runl_count[r]++] = w & 0xFFFu;
        }
        fake_fifo.runl_commits++;
        schedule();
        return 1;
    }
    if (off == 0x002634) { fake_fifo.preempts++; return 1; }
    if (off >= 0x800000 && off < 0x800000 + FAKE_CHAN * 8) {
        int c = (int)((off - 0x800000) / 8);
        if (off & 4) {
            fake_fifo.ccsr_runl[c] = (v >> 16) & 0xFu;
            if (v & 0x400u) fake_fifo.enabled[c] = 1;
            if (v & 0x800u) fake_fifo.enabled[c] = 0;
        } else {
            int was = (fake_fifo.ccsr_inst[c] & 0x80000000u) != 0;
            fake_fifo.ccsr_inst[c] = v;
            if (!(v & 0x80000000u)) fake_fifo.pending[c] = 0;
            else if (!was) bind(c);
        }
        schedule();
        return 1;
    }
    if (off >= 0x040000 && off < 0x048000) return 1;
    if (off == 0x002a04) return 1;
    return 0;
}
