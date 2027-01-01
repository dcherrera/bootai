/*
 * nv_fifo_cmd.c — the commands for the GPU MMU and PFIFO (after gpu devinit N run)
 *
 *   gpu mmu N           a VM with three 4 KB pages at VA != PA: PD/PTE read back, the MMU's
 *                       walk done over VRAM as it stands, TLB invalidate (resets the arena)
 *   gpu fifo N          PTOP engines and runlists, PBDMAs, PFIFO interrupt state
 *   gpu fifo N init     PBDMAs, the BAR1 VM with USERD, the channels' VM (resets the arena)
 *   gpu fifo N test     a channel on CE0's runlist (CE0 out of reset); the PBDMA runs host methods
 *                       we pushed: three semaphore releases into VRAM, each kicked and read back.
 */

#include "nv_internal.h"

static const nv_gpu *die_gpu(int die) {
    const char *why = 0;
    if (die < 0 || die >= g_nv.ngpu) {
        nv_puts("  gpu: no such die\r\n");
        return 0;
    }
    if (!nv_chip_ok(&g_nv.gpu[die], &why)) {
        nv_puts("  gpu: BAR0 NOT reachable: ");
        nv_puts(why);
        nv_puts("\r\n");
        return 0;
    }
    nv_pramin_forget(&g_nv.gpu[die]);
    return &g_nv.gpu[die];
}

static void hx(const char *k, uint64_t v, int digits) {
    nv_puts(k);
    nv_puts("0x");
    nv_put_hex(v, digits);
}

static uint64_t ptimer_ns(const nv_gpu *g) {
    uint32_t hi, lo;
    do {
        hi = nv_rd32(g, 0x009410);
        lo = nv_rd32(g, 0x009400);
    } while (hi != nv_rd32(g, 0x009410));
    return ((uint64_t)hi << 32) | lo;
}

static const char *top_name(int type) {
    switch (type) {
    case 0: return "GR";
    case 1: return "CE0";
    case 2: return "CE1";
    case 3: return "CE2";
    case 8: return "MSPDEC";
    case 9: return "MSPPP";
    case 10: return "MSVLD";
    case 11: return "MSENC";
    default: return "?";
    }
}

static int posted(const nv_gpu *g) {
    nv_chipinfo ci;
    nv_chip_read(g, &ci);
    if (!ci.posted) nv_puts("  gpu: not POSTed: run gpu devinit N run first\r\n");
    return ci.posted;
}

void nv_cmd_mmu(int die) {
    const nv_gpu *g = die_gpu(die);
    if (!g || !posted(g)) return;
    nv_fifo_of(g)->ready = 0;   /* the arena is reset below */
    int rc = nv_mmu_init(g);
    hx("    big pages: 128 KB (0x100c80 = ", nv_rd32(g, NV_MMU_CTRL), 8);
    nv_puts(rc ? ") FAILED\r\n" : ")\r\n");
    if (rc) return;
    nv_arena_reset(g);
    static nv_vm vm;
    const uint64_t va = NV_VA_ARENA + 0x00200000u;
    uint64_t pa[3] = { 0, 0, 0 };
    if (nv_vm_new(g, &vm, NV_VM_LIMIT) != 0) { nv_puts("    VM: arena full\r\n"); return; }
    for (int i = 0; i < 3; i++) {
        pa[i] = nv_vram_alloc(g, 0x1000, 0x1000);
        nv_vram_wr32(g, pa[i], 0xa5a50000u | (uint32_t)i);
        /* the pages out of order in VA, so a walk that ignores the PTE can't pass */
        if (!pa[i] || nv_vm_map(g, &vm, va + (uint64_t)(2 - i) * 0x1000u, pa[i], 0x1000, 0) != 0) {
            nv_puts("    map FAILED\r\n");
            return;
        }
    }
    hx("    PD ", vm.pd, 10);
    hx("  PDE[", (va >> 27), 3);
    hx("] = ", nv_vram_rd32(g, vm.pd + (va >> 27) * 8u + 4), 8);
    hx("_", nv_vram_rd32(g, vm.pd + (va >> 27) * 8u), 8);
    hx("  SPT ", vm.spt[va >> 27], 10);
    nv_puts("\r\n");
    int bad = 0;
    for (int i = 0; i < 3; i++) {
        uint64_t v = va + (uint64_t)(2 - i) * 0x1000u, got = 0;
        uint32_t pte = 0;
        int w = nv_vm_walk(g, &vm, v + 0x10, &got, &pte);
        int ok = w == 0 && got == pa[i] + 0x10 && nv_vram_rd32(g, got - 0x10) == (0xa5a50000u | (uint32_t)i);
        bad |= !ok;
        hx("    VA ", v + 0x10, 10);
        hx(" -> PTE ", pte, 8);
        hx(" -> PA ", got, 10);
        nv_puts(ok ? " ok\r\n" : " WRONG\r\n");
    }
    uint64_t t0 = ptimer_ns(g);
    int f = nv_vm_flush(g, &vm, 0);
    uint64_t t1 = ptimer_ns(g);
    nv_puts(f ? "    TLB invalidate FAILED" : "    TLB invalidate done");
    nv_puts(" (");
    nv_put_dec((t1 - t0) / 1000u);
    nv_puts(" us)\r\n");
    nv_puts(bad || f ? "    MMU FAILED\r\n" : "    MMU OK: tables read back, walk matches, invalidate done\r\n");
}

static void put_diag(const nv_gpu *g, int pbdma) {
    nv_fifo_diag d;
    nv_fifo_state(g, pbdma, &d);
    hx("    PFIFO intr ", d.intr, 8);
    hx(" bind_err ", d.bind_err, 8);
    hx(" chsw_err ", d.chsw_err, 8);
    hx(" mmu_fault ", d.fault_id, 8);
    hx(" engine0 ", d.engine0, 8);
    nv_puts("\r\n");
    if (d.fault_unit >= 0) {
        nv_puts("    fault unit ");
        nv_put_dec((uint64_t)d.fault_unit);
        hx(": inst ", d.fault[0], 8);
        hx(" va ", ((uint64_t)d.fault[2] << 32) | d.fault[1], 10);
        hx(" info ", d.fault[3], 8);
        nv_puts("\r\n");
    }
    static const char names[NV_PBDMA_DIAG][7] = { "gp_put", "gp_get", "gp_bas", "gp_bhi", "userd",
                                                  "sig", "get", "put", "status", "chan", "intr0",
                                                  "intr1", "mthd0", "data0" };
    nv_puts("    PBDMA");
    nv_put_dec((uint64_t)pbdma);
    nv_puts(":");
    for (int i = 0; i < NV_PBDMA_DIAG; i++) {
        nv_puts(i == 7 ? "\r\n          " : " ");
        nv_puts(names[i]);
        hx("=", d.pbdma[i], 8);
    }
    nv_puts("\r\n");
}

static int pbdma_of(const nv_gpu *g, int runl) {
    for (int i = 0; i < NV_MAX_PBDMA; i++)
        if (!nv_pri_err(nv_rd32(g, 0x002390u + (uint32_t)i * 4u)) &&
            (nv_rd32(g, 0x002390u + (uint32_t)i * 4u) & (1u << runl)))
            return i;
    return 0;
}

static void cmd_status(const nv_gpu *g) {
    nv_top t;
    nv_top_read(g, &t);
    for (int i = 0; i < t.n; i++) {
        nv_puts("    engine ");
        nv_puts(top_name(t.dev[i].type));
        nv_puts(": id ");
        nv_put_dec((uint64_t)t.dev[i].engine);
        nv_puts(", runlist ");
        nv_put_dec((uint64_t)t.dev[i].runl);
        nv_puts(", reset bit ");
        nv_put_dec((uint64_t)t.dev[i].reset);
        nv_puts("\r\n");
    }
    hx("    PBDMAs 0x204 = ", nv_rd32(g, 0x000204), 8);
    for (int i = 0; i < NV_MAX_PBDMA; i++) {
        uint32_t m = nv_rd32(g, 0x002390u + (uint32_t)i * 4u);
        if (nv_pri_err(m)) break;
        hx(i ? ", " : "; runlists per PBDMA ", m, 2);
    }
    nv_puts(nv_fifo_of(g)->ready ? "\r\n    channels: set up (gpu fifo N init done)\r\n"
                                 : "\r\n    channels: not set up\r\n");
    put_diag(g, 0);
}

static int cmd_init(const nv_gpu *g) {
    int rc = nv_fifo_init(g);
    nv_fifo *f = nv_fifo_of(g);
    if (rc) {
        nv_puts(rc == -2 ? "    FIFO init FAILED: a wait timed out\r\n" :
                rc == -3 ? "    FIFO init FAILED: arena full\r\n" : "    FIFO init FAILED: a write was refused\r\n");
        return rc;
    }
    hx("    PBDMA mask ", f->pbdma_mask, 2);
    hx("  USERD ", f->userd, 10);
    hx("  BAR1 inst ", f->bar1_inst, 10);
    hx(" (0x1704 = ", nv_rd32(g, 0x001704), 8);
    hx(", 0x2254 = ", nv_rd32(g, 0x002254), 8);
    hx(")\r\n    channel VM: PD ", f->vm.pd, 10);
    hx(", arena PA ", NV_ARENA_BASE, 8);
    hx(" at VA ", NV_VA_ARENA, 8);
    nv_puts("\r\n");
    uint64_t pa = 0;
    int w = nv_vm_walk(g, &f->vm, NV_VA_ARENA + 0x3000u, &pa, 0);
    nv_puts(w == 0 && pa == NV_ARENA_BASE + 0x3000u ? "    FIFO init OK (VM read back)\r\n"
                                                     : "    FIFO init: VM read back WRONG\r\n");
    return w == 0 && pa == NV_ARENA_BASE + 0x3000u ? 0 : -1;
}

/* push one semaphore release, kick, wait; 0 = the value landed */
static int release(const nv_gpu *g, nv_chan *c, uint64_t sem, uint32_t value) {
    uint32_t w[8], got = 0;
    uint32_t n = nv_push_sem_release(w, nv_arena_va(sem), value);
    if (nv_chan_push(g, c, w, n) != 0) { nv_puts("    push buffer full\r\n"); return -1; }
    uint64_t t0 = ptimer_ns(g);
    int k = nv_chan_kick(g, c);
    int rc = k ? k : nv_vram_wait(g, sem, value, 1000000, &got);
    uint64_t t1 = ptimer_ns(g);
    hx("    kick GP_PUT ", c->gp_put, 3);
    hx(": semaphore ", got, 8);
    nv_puts(rc == 0 ? " = expected, " : " != expected, ");
    nv_put_dec((t1 - t0) / 1000u);
    nv_puts(" us\r\n");
    return rc;
}

static void cmd_test(const nv_gpu *g) {
    nv_fifo *f = nv_fifo_of(g);
    if (!f->ready && cmd_init(g) != 0) return;
    /* CE0: an engine that needs no context; GR would (FECS, golden context) */
    const nv_topdev *ce = nv_top_find(&f->top, NV_TOP_CE0);
    if (!ce || ce->runl < 0) { nv_puts("    no CE0 in PTOP\r\n"); return; }
    if (nv_engine_on(g, ce) != 0) { nv_puts("    CE0 would not come out of reset\r\n"); return; }
    hx("    CE0 out of reset: PMC_ENABLE ", nv_rd32(g, NV_PMC_ENABLE), 8);
    nv_puts("\r\n");
    nv_chan *c = 0;
    int rc = nv_chan_new(g, 1, ce->runl, &c);
    uint64_t sem = nv_vram_alloc(g, 0x1000, 0x1000);
    if (rc || !sem) { nv_puts("    channel FAILED (arena full or a write refused)\r\n"); return; }
    nv_vram_wr32(g, sem, 0xdeaddeadu);
    hx("    channel 1 on runlist ", (uint64_t)ce->runl, 1);
    hx(": inst ", c->inst, 10);
    hx(", GPFIFO VA ", c->gp_va, 10);
    hx(", semaphore PA ", sem, 10);
    hx(" VA ", nv_arena_va(sem), 10);
    nv_puts("\r\n");
    int bad = 0;
    for (uint32_t i = 0; i < 3 && !bad; i++) bad = release(g, c, sem, 0x600dcafeu + i);
    hx("    CCSR ", nv_rd32(g, 0x800008), 8);
    hx(" ", nv_rd32(g, 0x80000c), 8);
    nv_puts("\r\n");
    put_diag(g, pbdma_of(g, ce->runl));
    nv_puts(bad ? "    FIFO FAILED: a release did not land\r\n"
                : "    FIFO OK: the PBDMA ran our push buffer; three semaphore releases read back\r\n");
}

void nv_cmd_fifo(int die, const char *op) {
    const nv_gpu *g = die_gpu(die);
    if (!g) return;
    if (op[0] == 0) { cmd_status(g); return; }
    if (!posted(g)) return;
    if (op[0] == 'i') cmd_init(g);
    else cmd_test(g);
}
