/*
 * test_fifo.c — nv_mem.c, nv_mmu.c, nv_fifo.c and `gpu mmu` / `gpu fifo` against the fake MMU +
 * PFIFO (fake_fifo.h says what it models, as measured on a K80)
 *
 *   make test-nvk80
 */

#include "fake_nv.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

/* die 0 after devinit: POSTed, PFIFO on, 32 MB of fake VRAM */
static const nv_gpu *board(void) {
    fake_k80_board();
    fake_fifo_init();
    fake.fifo = 1;
    fake.vram_mb = FAKE_VRAM_MB;
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    nv_scan();
    const nv_gpu *g = &g_nv.gpu[0];
    nv_fifo_of(g)->ready = 0;
    nv_pramin_forget(g);
    return g;
}

static void test_policy(void) {
    board();
    CHECK(nv_wr_allowed(NV_MMU_CTRL) && nv_wr_allowed(0x100cb8) && nv_wr_allowed(0x100cbc) &&
          nv_wr_allowed(NV_BAR_FLUSH) && nv_wr_allowed(0x001704) && nv_wr_allowed(0x002254) &&
          nv_wr_allowed(0x002270) && nv_wr_allowed(0x002274) && nv_wr_allowed(0x002634) &&
          nv_wr_allowed(0x800000) && nv_wr_allowed(0x80003c), "MMU, BAR1, runlist, preempt, our CCSRs allowed");
    CHECK(!nv_wr_allowed(0x100c84) && !nv_wr_allowed(0x800040) && !nv_wr_allowed(0x002278) &&
          !nv_wr_allowed(0x040000) && !nv_wr_allowed(0x001714), "neighbours, other channels, PBDMA state, BAR2 refused");
    CHECK(nv_wr_allowed(0x040108) && nv_wr_allowed(0x04414c) && !nv_wr_allowed(0x04c108),
          "PBDMA interrupt registers of PBDMAs 0-3 only");
}

static void test_arena(void) {
    const nv_gpu *g = board();
    nv_arena_reset(g);
    uint64_t a = nv_vram_alloc(g, 100, 0x1000), b = nv_vram_alloc(g, 0x1000, 0x10000);
    CHECK(a == NV_ARENA_BASE && b == NV_ARENA_BASE + 0x10000u, "4 KB blocks from the arena base, aligned");
    nv_vram_wr32(g, a + 8, 0x1234);
    CHECK(fake_vram_rd(a + 8) == 0x1234 && nv_vram_rd32(g, a + 8) == 0x1234, "PRAMIN word reaches VRAM");
    fake_vram_wr(b + 0x1000 - 4, 7);
    uint64_t c = nv_vram_alloc(g, 0x2000, 0x1000);
    CHECK(c == b + 0x1000 && fake_vram_rd(c + 0x1000 - 4) == 0 && fake_vram_rd(c) == 0, "blocks come zeroed");
    CHECK(nv_vram_alloc(g, NV_ARENA_SIZE, 0x1000) == 0, "the arena end is enforced");
    fake_set_reg(0, NV_PRAMIN_BASE, 0x3);    /* someone else (gpu vram test, gpu wr) moved it */
    nv_pramin_forget(g);
    CHECK(nv_vram_rd32(g, a + 8) == 0x1234, "the window is moved again after someone else moved it");
    CHECK(nv_bar_flush(g) == 0 && fake_fifo.bar_flushes == 1, "BAR flush written");
}

static void test_mmu(void) {
    const nv_gpu *g = board();
    CHECK(nv_mmu_init(g) == 0 && !(fake_fifo.mmu_ctrl & 1u) && (fake_fifo.ltc_lpg & 2u), "128 KB big pages, LTC told");
    nv_arena_reset(g);
    static nv_vm vm;
    CHECK(nv_vm_new(g, &vm, NV_VM_LIMIT) == 0 && vm.pd == NV_ARENA_BASE, "PD from the arena");
    uint64_t va = NV_VA_ARENA + 0x00201000u, pa = NV_ARENA_BASE + 0x00800000u, got = 0;
    CHECK(nv_vm_map(g, &vm, va, pa, 0x2000, 0) == 0, "two pages mapped");
    uint32_t pdi = (uint32_t)(va >> 27), pte = 0;
    CHECK(fake_vram_rd(vm.pd + pdi * 8u) == 0 && fake_vram_rd(vm.pd + pdi * 8u + 4) == ((uint32_t)(vm.spt[pdi] >> 8) | 1u),
          "PDE: no big-page table, small-page table in VRAM in the high word");
    uint64_t e = vm.spt[pdi] + ((va >> 12) & 0x7fffu) * 8u;
    CHECK(fake_vram_rd(e) == ((uint32_t)(pa >> 8) | 1u) && fake_vram_rd(e + 4) == 0 &&
          fake_vram_rd(e + 8) == ((uint32_t)((pa + 0x1000) >> 8) | 1u), "PTEs: PA >> 8 | valid, VRAM, kind 0");
    CHECK(nv_vm_walk(g, &vm, va + 0x1234, &got, &pte) == 0 && got == pa + 0x1234, "walk over VRAM: second page");
    CHECK(nv_vm_walk(g, &vm, va + 0x2000, &got, &pte) == -3, "unmapped page: PTE not valid");
    CHECK(nv_vm_walk(g, &vm, va + 0x08000000u, &got, &pte) == -2, "unmapped PDE");
    CHECK(nv_vm_walk(g, &vm, NV_VM_LIMIT, &got, &pte) == -1, "past the limit");
    CHECK(nv_vm_map(g, &vm, va + 4, pa, 0x1000, 0) == -1 && nv_vm_map(g, &vm, NV_VM_LIMIT - 0x1000, pa, 0x2000, 0) == -1,
          "unaligned and past-the-limit maps refused");
    uint64_t top = NV_VA_ARENA + 0x07FFF000u;   /* the last PTE of this PDE's table */
    CHECK(nv_vm_map(g, &vm, top, pa, 0x1000, 0) == 0 &&
          fake_vram_rd(vm.spt[pdi] + 0x7FFFu * 8u) == ((uint32_t)(pa >> 8) | 1u), "PTE 32767: every index bit used");
    CHECK(nv_vm_map(g, &vm, va + 0x4000, pa, 0x1000, NV_MAP_PRIV) == 0 &&
          (fake_vram_rd(e + 0x20) & 0xFu) == 3u, "priv bit in the PTE");
    CHECK(nv_vm_flush(g, &vm, 0) == 0 && fake_fifo.tlb_flushes == 1 && fake_fifo.tlb_pd == (uint32_t)(vm.pd >> 12) &&
          fake_fifo.tlb_gen == fake_vram_gen() && fake_fifo.bar_flushes == 1, "invalidate names this PD, after a BAR flush");
    uint64_t in = nv_vram_alloc(g, 0x1000, 0x1000);
    nv_vm_join(g, &vm, in);
    CHECK(fake_vram_rd(in + 0x200) == (uint32_t)vm.pd && fake_vram_rd(in + 0x204) == 0 &&
          fake_vram_rd(in + 0x208) == (uint32_t)(NV_VM_LIMIT - 1) && fake_vram_rd(in + 0x20c) == 0, "instance block: PD, limit - 1");

    board();
    fake_out_clear();
    nv_cmd("mmu 0");
    CHECK(fake_out_has("MMU OK") && fake_out_has("TLB invalidate done"), "gpu mmu 0 reports OK");
    fake_set_reg(0, NV_POSTED_REG, 0);
    fake_out_clear();
    nv_cmd("mmu 0");
    CHECK(fake_out_has("not POSTed") && !fake_out_has("MMU OK"), "gpu mmu refuses an un-POSTed die");
}

static void test_top(void) {
    const nv_gpu *g = board();
    nv_top t;
    nv_top_read(g, &t);
    const nv_topdev *gr = nv_top_find(&t, NV_TOP_GR), *ce = nv_top_find(&t, NV_TOP_CE0), *ce2 = nv_top_find(&t, 3);
    CHECK(t.n == 8, "8 engines in PTOP");
    CHECK(gr && gr->runl == 0 && gr->reset == 12 && gr->engine == 0, "GR: runlist 0, reset bit 12");
    CHECK(ce && ce->runl == 4 && ce->reset == 6 && ce->engine == 4, "CE0: runlist 4, reset bit 6");
    CHECK(ce2 && ce2->runl == 0 && ce2->reset == 21, "CE2 on GR's runlist");
    CHECK(nv_engine_on(g, ce) == 0 && (fake_get_reg(0, NV_PMC_ENABLE) & 0x40u), "CE0 out of reset");
}

static const nv_gpu *fifo_up(void) {
    const nv_gpu *g = board();
    CHECK(nv_fifo_init(g) == 0, "nv_fifo_init");
    return g;
}

static void test_init(void) {
    const nv_gpu *g = board();
    fake_fifo.ccsr_inst[2] = 0x80000123u;   /* an earlier run's channel */
    fake_fifo.enabled[2] = 1;
    CHECK(nv_fifo_init(g) == 0, "init");
    nv_fifo *f = nv_fifo_of(g);
    CHECK(f->ready && f->pbdma_mask == 7 && fake_fifo.pbdma_en == 7, "3 PBDMAs enabled");
    CHECK(fake_fifo.ccsr_inst[2] == 0 && !fake_fifo.enabled[2] && fake_fifo.preempts == 1, "stale channel disabled, preempted, unbound");
    CHECK(fake_fifo.runl_commits == 8 && fake_fifo.runl_count[0] == 0 && fake_fifo.runl_count[4] == 0,
          "every engine's runlist committed empty");
    CHECK(fake_fifo.bar1_inst == (0x80000000u | (uint32_t)(f->bar1_inst >> 12)) &&
          fake_fifo.bar1_userd == (0x10000000u | (uint32_t)(NV_BAR1_USERD_VA >> 12)), "BAR1 VM bound, USERD window at its VA");
    uint64_t pa = 0;
    CHECK(nv_vm_walk(g, &f->bar1, NV_BAR1_USERD_VA + 0x200, &pa, 0) == 0 && pa == f->userd + 0x200, "USERD in BAR1's VM");
    CHECK(nv_vm_walk(g, &f->vm, NV_VA_ARENA + NV_ARENA_SIZE - 4, &pa, 0) == 0 && pa == NV_ARENA_BASE + NV_ARENA_SIZE - 4,
          "the whole arena in the channel VM");
    CHECK(fake_fifo.tlb_flushes == 2 && fake_fifo.tlb_pd == (uint32_t)(f->vm.pd >> 12), "both VMs invalidated");
    CHECK(fake_fifo.intren == 0x7fffffffu, "PFIFO interrupts reported");
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011202du);
    CHECK(nv_fifo_init(g) == -1 && !f->ready, "no PFIFO in PMC_ENABLE: refused");
}

static void test_channel(void) {
    const nv_gpu *g = fifo_up();
    nv_fifo *f = nv_fifo_of(g);
    nv_engine_on(g, nv_top_find(&f->top, NV_TOP_CE0));
    nv_chan *c = 0;
    CHECK(nv_chan_new(g, 1, 4, &c) == 0 && c && !c->bound, "channel 1, not bound yet");
    if (!c) return;
    CHECK(fake_vram_rd(c->inst + 0x10) == 0xface && fake_vram_rd(c->inst + 0x08) == (uint32_t)c->userd &&
          fake_vram_rd(c->inst + 0x48) == (uint32_t)c->gp_va && fake_vram_rd(c->inst + 0x4c) == (NV_GP_LOG2 << 16) &&
          fake_vram_rd(c->inst + 0xe8) == 1 && fake_vram_rd(c->inst + 0x200) == (uint32_t)f->vm.pd,
          "RAMFC: signature, USERD, GPFIFO at its VA with 512 entries, chid, VM");
    uint64_t sem = nv_vram_alloc(g, 0x1000, 0x1000);
    uint32_t w[8];
    uint32_t n = nv_push_sem_release(w, nv_arena_va(sem), 0x11);
    CHECK(n == 5 && w[0] == 0x20040004u && w[4] == 0x01000002u, "semaphore release: INC header, 4 methods from 0x10");
    CHECK(nv_chan_push(g, c, w, n) == 0 && c->gp_put == 1, "pushed one entry");
    CHECK(fake_vram_rd(c->gpfifo + 4) == (5u << 10) && fake_vram_rd(c->gpfifo) == (uint32_t)c->pb_va, "GP entry: PB VA, 5 words");
    CHECK(nv_chan_kick(g, c) == 0 && fake_vram_rd(sem) == 0x11 && fake_fifo.releases == 1, "first kick: release landed");
    CHECK(fake_vram_rd(c->userd + 0x88) == 1 && fake_fifo.runl_count[4] == 1 && c->on_runlist, "GP_GET back in USERD; on runlist 4");
    int commits = fake_fifo.runl_commits;
    for (uint32_t i = 0; i < 3; i++) {
        n = nv_push_sem_release(w, nv_arena_va(sem), 0x20 + i);
        nv_chan_push(g, c, w, n);
        CHECK(nv_chan_kick(g, c) == 0 && fake_vram_rd(sem) == 0x20 + i, "each later kick lands (rebind)");
    }
    CHECK(fake_fifo.binds[1] == 4 && fake_fifo.runl_commits == commits, "a bind per kick, the runlist committed once");
    CHECK(fake_fifo.intr == 0x00000000u || !(fake_fifo.intr & 0x30000001u), "no fault, no MEMREQ, no bind error");

    /* what the die did: a GP_PUT written to USERD while bound is not seen */
    n = nv_push_sem_release(w, nv_arena_va(sem), 0x99);
    nv_chan_push(g, c, w, n);
    nv_vram_wr32(g, c->userd + 0x8c, c->gp_put);
    nv_bar_flush(g);
    CHECK(fake_vram_rd(sem) == 0x22, "USERD write alone is not picked up");

    c->pb_put = NV_PB_BYTES - 8;
    c->gp_put = (1u << NV_GP_LOG2) - 1;
    n = nv_push_sem_release(w, nv_arena_va(sem), 0x33);
    CHECK(nv_chan_push(g, c, w, n) == 0 && c->pb_put == n * 4u && c->gp_put == 0 &&
          fake_vram_rd(c->gpfifo + ((1u << NV_GP_LOG2) - 1) * 8u) == (uint32_t)c->pb_va, "both rings wrap");
    CHECK(nv_chan_kick(g, c) == 0 && fake_vram_rd(sem) == 0x33, "a wrapped entry runs (GP_GET wraps too)");
    CHECK(nv_chan_push(g, c, w, NV_PB_BYTES / 4u + 1u) == -3, "an entry longer than the push buffer refused");
    CHECK(nv_chan_new(g, NV_MAX_CHAN, 4, &c) == -3, "channel id past ours refused");
}

static void test_engine_reset(void) {
    const nv_gpu *g = fifo_up();
    nv_chan *c = 0;
    CHECK(nv_chan_new(g, 1, 4, &c) == 0, "channel");
    if (!c) return;
    uint64_t sem = nv_vram_alloc(g, 0x1000, 0x1000);
    uint32_t w[8], n = nv_push_sem_release(w, nv_arena_va(sem), 0x5);
    nv_chan_push(g, c, w, n);
    CHECK(nv_chan_kick(g, c) == 0 && fake_vram_rd(sem) == 0 && fake_fifo.pending[1], "CE0 in reset: pending, nothing runs");
    board();
    g = fifo_up();
    c = 0;
    nv_chan_new(g, 1, 0, &c);
    if (!c) return;
    sem = nv_vram_alloc(g, 0x1000, 0x1000);
    nv_chan_push(g, c, w, nv_push_sem_release(w, nv_arena_va(sem), 0x5));
    nv_chan_kick(g, c);
    CHECK(fake_vram_rd(sem) == 0, "GR's runlist without a context: nothing runs (as on the die)");
}

static void test_fault(void) {
    const nv_gpu *g = fifo_up();
    nv_fifo *f = nv_fifo_of(g);
    nv_engine_on(g, nv_top_find(&f->top, NV_TOP_CE0));
    nv_chan *c = 0;
    CHECK(nv_chan_new(g, 1, 4, &c) == 0, "channel");
    if (!c) return;
    /* a page mapped after the last invalidate: the MMU still has the old (empty) entry */
    uint64_t sem = NV_ARENA_BASE + 0x00100000u, va = 0x30000000u;
    nv_vm_map(g, &f->vm, va, sem, 0x1000, 0);
    uint32_t w[8];
    nv_chan_push(g, c, w, nv_push_sem_release(w, va, 0x77));
    nv_chan_kick(g, c);
    CHECK(fake_vram_rd(sem) != 0x77 && (fake_fifo.intr & 0x10000000u) && fake_fifo.fault[1] == (uint32_t)va,
          "a stale TLB faults at the semaphore VA");
    fake_out_clear();
    nv_cmd("fifo 0");
    CHECK(fake_out_has("fault unit 7") && fake_out_has("va 0x0030000000"), "gpu fifo N prints the fault");
}

static void test_cmd(void) {
    board();
    fake_out_clear();
    nv_cmd("fifo 0 test");
    CHECK(fake_out_has("FIFO init OK") && fake_out_has("CE0 out of reset") &&
          fake_out_has("FIFO OK: the PBDMA ran our push buffer"), "gpu fifo 0 test reports OK");
    CHECK(fake_fifo.releases == 3, "three releases");
    fake_out_clear();
    nv_cmd("fifo 0");
    CHECK(fake_out_has("engine CE0: id 4, runlist 4, reset bit 6") && fake_out_has("channels: set up"), "gpu fifo 0 status");
    fake_set_reg(0, NV_POSTED_REG, 0);
    fake_out_clear();
    nv_cmd("fifo 0 init");
    CHECK(fake_out_has("not POSTed") && !fake_out_has("FIFO init OK"), "gpu fifo init refuses an un-POSTed die");
    fake_out_clear();
    nv_cmd("fifo 7 test");
    CHECK(fake_out_has("no such die"), "no such die");
}

/* die 0 with 64 MB of VRAM (one FBP), for the copy engine */
static const nv_gpu *ce_board(void) {
    const nv_gpu *g = board();
    fake_set_reg(0, 0x022438, 1);
    fake_set_reg(0, 0x022554, 0);
    fake_set_reg(0, 0x11020c, FAKE_VRAM_MB);
    return g;
}

static void test_ce(void) {
    const nv_gpu *g = ce_board();
    for (int i = 0; i < FAKE_FNS; i++) fake.fns[i].cfg[1] &= ~4u;   /* as the firmware leaves it: no bus mastering */
    CHECK(nv_bus_master(g) == 0, "bus mastering");
    CHECK((fake_find(3, 0, 0)->cfg[1] & 4u) && (fake_find(2, 8, 0)->cfg[1] & 4u) && (fake_find(1, 0, 0)->cfg[1] & 4u) &&
          (fake_find(0, 0x1c, 0)->cfg[1] & 4u) && !(fake_find(4, 0, 0)->cfg[1] & 4u) && !(fake_find(2, 0x10, 0)->cfg[1] & 4u),
          "on the die and its three bridges only");
    CHECK((fake_find(3, 0, 0)->cfg[1] & 2u), "memory decode kept");
    nv_ce *ce = nv_ce_up(g);
    CHECK(ce && ce->ready && ce->chan && ce->chan->chid == 2 && ce->chan->runl == 4, "CE0's channel 2 on runlist 4");
    if (!ce) return;
    CHECK(fake_get_reg(0, 0x100c10) == (uint32_t)(ce->flush_page >> 8) && ce->flush_page, "sysmem flush page set");
    uint64_t pa;
    uint32_t *h = nv_dma_alloc(0x20000, &pa), *back = nv_dma_alloc(0x20000, &pa);
    uint64_t hpa = pa - 0x21000u, bpa = pa;   /* fake DMA buffers: 128 KB + a 4 KB gap apart */
    for (uint32_t i = 0; i < 0x8000; i++) h[i] = 0x5a000000u + i;
    CHECK(nv_ce_copy(g, ce, 0x100000, NV_CE_VRAM, hpa, NV_CE_HOST, 0x20000, 1000000) == 0, "host -> VRAM");
    CHECK(fake_fifo.klass[2][4] == 0xa0b5u && fake_vram_rd(0x100000) == 0x5a000000u && fake_vram_rd(0x11fffc) == 0x5a007fffu,
          "copy class bound; every word landed");
    CHECK(nv_vram_rd32(g, ce->sem) == ce->seq && ce->seq == 1, "its semaphore released");
    CHECK(nv_ce_copy(g, ce, 0x300000, NV_CE_VRAM, 0x100000, NV_CE_VRAM, 0x20000, 1000000) == 0 &&
          fake_vram_rd(0x31fffc) == 0x5a007fffu, "VRAM -> VRAM");
    CHECK(nv_ce_copy(g, ce, bpa, NV_CE_HOST, 0x300000, NV_CE_VRAM, 0x20000, 1000000) == 0 &&
          memcmp(h, back, 0x20000) == 0, "VRAM -> host: the round trip matches");
    fake_vram_wr(0x400000, 0);
    CHECK(nv_ce_copy(g, ce, 0x400000, NV_CE_VRAM, 0x100000, NV_CE_VRAM, 0x200000, 1000000) == 0 &&
          fake_fifo.ce_bytes == 0x60000u + 0x200000u && fake_vram_rd(0x400000) == 0x5a000000u, "2 MB: two 1 MB lines");
    CHECK(nv_ce_copy(g, ce, 0, NV_CE_VRAM, 0, NV_CE_VRAM, 0, 1000) == -1 && nv_ce_copy(g, ce, 0, NV_CE_VRAM, 0, NV_CE_VRAM, 0x800, 1000) == -1 &&
          nv_ce_copy(g, ce, 0, NV_CE_VRAM, 0, NV_CE_VRAM, 0x180000, 1000) == -1, "0, unaligned and non-line sizes refused");
    fake_find(2, 8, 0)->cfg[1] &= ~4u;   /* a bridge without bus mastering: the DMA never reaches host RAM */
    CHECK(nv_ce_copy(g, ce, 0x100000, NV_CE_VRAM, hpa, NV_CE_HOST, 0x1000, 100000) == -2 && fake_fifo.ce_aborts == 1,
          "without bus mastering on a bridge the copy fails");

    ce_board();
    fake_out_clear();
    nv_cmd("ce 0 test 4");
    CHECK(fake_out_has("CE OK: host -> VRAM -> VRAM -> host") && fake_out_has("VRAM -> host: 4 MB in"), "gpu ce 0 test 4");
    fake_fifo.ce_flip_addr = NV_ARENA_BASE + NV_ARENA_SIZE + 0x1000u;   /* a word of the second copy, read on the way back */
    fake_out_clear();
    nv_cmd("ce 0 test 4");
    CHECK(fake_out_has("1 of 1048576 words differ") && fake_out_has("CE FAILED"), "a word that comes back wrong is caught");
    fake_fifo.ce_flip_addr = 0;
    fake_out_clear();
    nv_cmd("ce 0 test 32");
    CHECK(fake_out_has("too big"), "gpu ce test refuses more than fits below the arena");
    fake_out_clear();
    nv_cmd("ce 0 vram");
    CHECK(fake_out_has("tested 48 MiB") && fake_out_has("VRAM OK: every dword"), "gpu ce 0 vram: all but the arena");
    CHECK(fake_vram_rd(0x00fffffc) == ~nv_vram_pattern(0x00fffffc, 0) && fake_vram_rd(NV_ARENA_BASE + NV_ARENA_SIZE) ==
          ~nv_vram_pattern(NV_ARENA_BASE + NV_ARENA_SIZE, 0), "the inverse pattern is what is left, below and above");
    uint64_t pd = nv_fifo_of(g)->vm.pd;
    CHECK(fake_vram_rd(pd + 4 * 8 + 4) == ((uint32_t)(nv_fifo_of(g)->vm.spt[4] >> 8) | 1u), "the arena (page tables) untouched");
    fake_fifo.ce_flip_addr = 0x02345678u & ~3u;
    fake_out_clear();
    nv_cmd("ce 0 vram");
    CHECK(fake_out_has("first BAD at 0x0002345678") && fake_out_has("VRAM FAILED: 2 words differ"), "a bad word is found (both passes)");
    fake_fifo.ce_flip_addr = 0;
    fake_out_clear();
    nv_cmd("ce 0 vram 8");
    CHECK(fake_out_has("tested 8 MiB"), "gpu ce 0 vram 8: the first 8 MB");
    fake_set_reg(0, NV_POSTED_REG, 0);
    fake_out_clear();
    nv_cmd("ce 0 test");
    CHECK(fake_out_has("not POSTed"), "gpu ce refuses an un-POSTed die");
}

static void test_gr(void) {
    const nv_gpu *g = board();
    fake_set_reg(0, 0x100800, 6);                   /* LTCs */
    fake_out_clear();
    nv_cmd("gr 0 ctx");
    CHECK(fake_out_has("GR context FAILED at: ctxctl"), "without pgob: ctxctl can't finish");
    g = board();
    fake_set_reg(0, 0x100800, 6);
    nv_pgob_result pr;
    nv_gr_pgob(g, &pr);
    fake_out_clear();
    nv_cmd("gr 0 ctx");
    nv_grctx *r = nv_grctx_of(g);
    CHECK(fake_out_has("GR context OK: FECS saved the engine into our buffer") && r->ready, "gpu gr 0 ctx");
    if (!r->ready || !r->chan) return;
    CHECK(fake_gr.fecs.set_chans == 1 && fake_gr.fecs.saves == 1 && !(fake_gr.fecs.chan_addr & 0x80000000u),
          "HUB_SET_CHAN once, then the unload saved it");
    CHECK(fake_vram_rd(r->chan->inst + 0x210) == ((uint32_t)nv_arena_va(r->image) | 4u) &&
          fake_vram_rd(r->chan->inst + 0x214) == 0, "context pointer: image VA | 4");
    CHECK(r->written == 64 && fake_vram_rd(r->image + 0x100) == 0x0b000000u && r->head[1] == 0x0b000001u,
          "the image FECS wrote is what we count");
    CHECK(fake_vram_rd(r->image) == 0 && fake_vram_rd(r->image + 4) == 0, "header: no per-channel MMIO list");
    CHECK(r->size == 0x2a000, "size from ctxctl");
    CHECK(fake_get_reg(0, 0x404170) == 0x10 && fake_get_reg(0, 0x40802c) == 1, "FE power back to auto; SCC RAM init");
    CHECK(fake_get_reg(0, 0x400500) == 0x00010001u && fake_get_reg(0, 0x40013c) == 0xffffffffu, "PGRAPH enabled, traps on");
    CHECK(fake_get_reg(0, 0x418880) == 0 && fake_get_reg(0, 0x4188a4) == 0x03000000u &&
          fake_get_reg(0, 0x4188b4) == (uint32_t)(r->mmu_wr >> 8) && fake_get_reg(0, 0x4188b8) == (uint32_t)(r->mmu_rd >> 8) &&
          fake_get_reg(0, 0x4188ac) == 6, "GPC MMU: 128 KB pages like the FB MMU, fault buffers, LTC count");
    CHECK(!nv_wr_allowed(0x4188bc) && !nv_wr_allowed(0x400504) && nv_wr_allowed(0x404170), "GR writes: only these");
    fake_out_clear();
    nv_cmd("gr 0 compute");
    CHECK(fake_get_reg(0, 0x404204) == 0xa1c0u && fake_fifo.gr_methods >= 5, "compute class bound on subchannel 1, methods consumed");
    CHECK(fake_out_has("COMPUTE FAILED: inline to memory did not land"), "reported as the die does before GR init (4.1)");
    fake_set_reg(0, NV_POSTED_REG, 0);
    fake_out_clear();
    nv_cmd("gr 0 ctx");
    CHECK(fake_out_has("not POSTed"), "gpu gr ctx refuses an un-POSTed die");
}

int main(void) {
    test_policy();
    test_arena();
    test_mmu();
    test_top();
    test_init();
    test_channel();
    test_engine_reset();
    test_fault();
    test_cmd();
    test_ce();
    test_gr();
    printf("nv fifo tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
