/*
 * nv_fal_cmd.c — Phase 1 commands: gpu wr, gpu gr, gpu falcon (status, probe, ctxctl, dump).
 * Every write is read back and printed; nv_wr32 refuses anything outside the Phase 1 list.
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
        nv_puts(" (gpu map N ADDR first)\r\n");
        return 0;
    }
    return &g_nv.gpu[die];
}

static void put_reg(const char *name, uint32_t off, uint32_t v) {
    nv_puts(name);
    nv_puts(" ");
    nv_put_hex(off, 6);
    nv_puts("=");
    nv_put_hex(v, 8);
    if (nv_pri_err(v)) nv_puts(" (no answer)");
}

static void put_falcon_name(uint32_t base) {
    if (base == NV_FECS) {
        nv_puts("FECS   ");
        return;
    }
    nv_puts("GPCCS");
    nv_put_dec((base - NV_GPCCS(0)) / 0x8000u);
    nv_puts(" ");
}

void nv_cmd_wr(int die, uint32_t off, uint32_t val) {
    const nv_gpu *g = die_gpu(die);
    if (!g) return;
    if (!nv_wr_allowed(off)) {
        nv_puts("  gpu: wr refused: only PMC_ENABLE, 0x260 and the FECS/GPCCS windows are writable\r\n");
        return;
    }
    uint32_t before = nv_rd32(g, off);
    nv_wr32(g, off, val);
    put_reg("  gpu: wr", off, before);
    nv_puts(" -> ");
    nv_put_hex(val, 8);
    nv_puts(", reads ");
    nv_put_hex(nv_rd32(g, off), 8);
    nv_puts("\r\n");
}

static void put_falcon(const nv_gpu *g, uint32_t base) {
    nv_falinfo fi;
    nv_puts("    ");
    put_falcon_name(base);
    nv_put_hex(base, 6);
    if (nv_fal_info(g, base, &fi) != 0) {
        nv_puts(": no answer (HWCFG ");
        nv_put_hex(fi.hwcfg, 8);
        nv_puts(")\r\n");
        return;
    }
    nv_puts(": IMEM ");
    nv_put_size(fi.imem);
    nv_puts(" DMEM ");
    nv_put_size(fi.dmem);
    nv_puts(" CPUCTL ");
    nv_put_hex(fi.cpuctl, 8);
    nv_puts(" MAILBOX ");
    nv_put_hex(fi.mbox0, 8);
    nv_puts(" ");
    nv_put_hex(fi.mbox1, 8);
    nv_puts(" SCRATCH0 ");
    nv_put_hex(nv_rd32(g, base + NV_FAL_SCRATCH0), 8);
    nv_puts("\r\n");
}

static void put_status(const nv_gpu *g) {
    uint32_t pmc = nv_rd32(g, NV_PMC_ENABLE), units = nv_rd32(g, NV_GR_UNITS);
    nv_puts("  ");
    put_reg("PMC_ENABLE", NV_PMC_ENABLE, pmc);
    nv_puts((pmc & NV_PMC_ENABLE_GR) ? " (PGRAPH on)" : " (PGRAPH off)");
    nv_puts("  ");
    put_reg("0x260", NV_PMC_UNK260, nv_rd32(g, NV_PMC_UNK260));
    nv_puts("\r\n  ");
    put_reg("GR units", NV_GR_UNITS, units);
    if (!nv_pri_err(units)) {
        nv_puts(": ");
        nv_put_dec(units & 0x1Fu);
        nv_puts(" GPC, ");
        nv_put_dec((units >> 16) & 0x1Fu);
        nv_puts(" ROP");
    }
    nv_puts("\r\n");
    /* PGRAPH's own units (not the falcons): a PRI error here is what stops ctxctl init */
    static const uint32_t UNIT[] = { 0x400100, 0x400500, 0x404000, 0x405800, 0x418000 };
    nv_puts("    units");
    for (uint32_t i = 0; i < sizeof(UNIT) / sizeof(UNIT[0]); i++) {
        nv_puts(" ");
        nv_put_hex(UNIT[i], 6);
        nv_puts("=");
        nv_put_hex(nv_rd32(g, UNIT[i]), 8);
    }
    nv_puts("\r\n");
    put_falcon(g, NV_FECS);
    int n = nv_gr_gpcs(g);
    for (int i = 0; i < n; i++) {
        put_falcon(g, NV_GPCCS(i));
        nv_puts("      TPCs ");
        nv_put_hex(nv_rd32(g, NV_GPCCS(i) + 0x608), 8);
        nv_puts("\r\n");
    }
}

static void put_pgob(const nv_pgob_result *r, int rc) {
    nv_puts("  pgob: ");
    nv_puts(rc == -1 ? "a write was refused or did not answer" : rc == -2 ? "a power step timed out" : "done");
    nv_puts(", PMC_ENABLE ");
    nv_put_hex(r->pmc, 8);
    nv_puts("\r\n    steps");
    for (int i = 0; i < NV_PGOB_STEPS; i++) {
        nv_puts(" ");
        nv_put_hex(r->last[i], 8);
    }
    nv_puts("\r\n");
}

void nv_cmd_gr(int die, const char *op) {
    const nv_gpu *g = die_gpu(die);
    if (!g) return;
    uint32_t pmc = nv_rd32(g, NV_PMC_ENABLE);
    if (nv_pri_err(pmc)) {
        nv_puts("  gpu: PMC_ENABLE does not answer\r\n");
        return;
    }
    int rc = 0;
    if (op[0] == 'o' && op[1] == 'n') rc = nv_wr32(g, NV_PMC_ENABLE, pmc | NV_PMC_ENABLE_GR);
    else if (op[0] == 'o') rc = nv_wr32(g, NV_PMC_ENABLE, pmc & ~NV_PMC_ENABLE_GR);
    else if (op[0] == 'r') rc = nv_gr_reset(g);
    else if (op[0] == 'p') {
        nv_pgob_result pr;
        rc = nv_gr_pgob(g, &pr);
        put_pgob(&pr, rc);
        if (rc == -2) rc = 0;
    }
    if (rc != 0) nv_puts("  gpu: the write did not take\r\n");
    put_status(g);
}

static void put_probe(uint32_t base, const nv_probe_result *r) {
    nv_puts("    ");
    put_falcon_name(base);
    switch (r->stage) {
    case NV_PROBE_OK:
        nv_puts("ANSWERED: MAILBOX1 ");
        nv_put_hex(r->mbox1, 8);
        nv_puts(" = nonce ^ key, MAILBOX0 ");
        nv_put_hex(r->mbox0, 8);
        nv_puts(", halted; IMEM + DMEM read back identical\r\n");
        return;
    case NV_PROBE_INFO:   nv_puts("FAIL: no answer, or the program does not fit\r\n"); return;
    case NV_PROBE_UPLOAD: nv_puts("FAIL: upload write refused\r\n"); return;
    case NV_PROBE_VERIFY:
        nv_puts("FAIL: read-back differs at ");
        nv_puts((r->where & 0x80000000u) ? "IMEM " : "DMEM ");
        nv_put_hex(r->where & 0xFFFFu, 4);
        nv_puts("\r\n");
        return;
    case NV_PROBE_START: nv_puts("FAIL: start write refused\r\n"); return;
    case NV_PROBE_HALT:
        nv_puts("FAIL: did not halt in 100 ms, CPUCTL ");
        nv_put_hex(r->cpuctl, 8);
        nv_puts("\r\n");
        return;
    default:
        nv_puts("FAIL: wrong answer: MAILBOX0 ");
        nv_put_hex(r->mbox0, 8);
        nv_puts(" MAILBOX1 ");
        nv_put_hex(r->mbox1, 8);
        nv_puts(" (want ");
        nv_put_hex(r->nonce ^ r->key, 8);
        nv_puts(")\r\n");
    }
}

static void cmd_probe(const nv_gpu *g) {
    if (nv_gr_reset(g) != 0) {
        nv_puts("  gpu: PGRAPH reset failed\r\n");
        return;
    }
    int n = nv_gr_gpcs(g), ok = 0;
    nv_puts("  gpu: PGRAPH reset; our probe program on FECS and ");
    nv_put_dec((uint64_t)n);
    nv_puts(" GPCCS\r\n");
    nv_probe_result r;
    ok += nv_fal_probe(g, NV_FECS, &r) == 0;
    put_probe(NV_FECS, &r);
    for (int i = 0; i < n; i++) {
        ok += nv_fal_probe(g, NV_GPCCS(i), &r) == 0;
        put_probe(NV_GPCCS(i), &r);
    }
    nv_puts(ok == n + 1 ? "  gpu: probe OK: every falcon ran our code\r\n" : "  gpu: probe FAILED\r\n");
}

static void cmd_ctxctl(const nv_gpu *g) {
    nv_ctxctl_result r;
    int rc = nv_ctxctl_run(g, 10000000u, &r);
    nv_puts("  gpu: ctxctl (gk110 hub + gpc microcode, ours): ");
    nv_put_dec((uint64_t)r.gpcs);
    nv_puts(" GPC\r\n");
    switch (r.stage) {
    case NV_CTX_RESET: nv_puts("    FAIL: PGRAPH reset\r\n"); break;
    case NV_CTX_FIT:
        nv_puts("    FAIL: no GPCs, or a falcon that does not answer / is too small: ");
        nv_put_hex(r.bad_falcon, 6);
        nv_puts("\r\n");
        break;
    case NV_CTX_UPLOAD: nv_puts("    FAIL: upload write refused\r\n"); break;
    case NV_CTX_VERIFY:
        nv_puts("    FAIL: read-back differs on ");
        put_falcon_name(r.bad_falcon);
        nv_puts((r.where & 0x80000000u) ? "IMEM " : "DMEM ");
        nv_put_hex(r.where & 0xFFFFu, 4);
        nv_puts("\r\n");
        break;
    case NV_CTX_LISTS: nv_puts("    FAIL: register lists: a DMEM write was refused or did not answer\r\n"); break;
    case NV_CTX_START: nv_puts("    FAIL: start write refused\r\n"); break;
    default:
        nv_puts("    IMEM + DMEM of every falcon read back identical; FECS started\r\n    ");
        nv_puts(rc == 0 ? "INIT DONE: " : "init did not finish in 10 s: ");
        put_reg("SCRATCH0", NV_FECS + NV_FAL_SCRATCH0, r.scratch0);
        nv_puts("  ctx size ");
        nv_put_hex(r.ctx_size, 8);
        nv_puts("  trace ");
        nv_put_hex(r.trace, 8);
        nv_puts("\r\n");
    }
    put_status(g);
}

void nv_cmd_falcon(int die, const char *op) {
    const nv_gpu *g = die_gpu(die);
    if (!g) return;
    if (op[0] == 'p') cmd_probe(g);
    else if (op[0] == 'c') cmd_ctxctl(g);
    else put_status(g);
}

void nv_cmd_fal_dump(int die, uint32_t base, int imem, uint32_t off, uint32_t cnt) {
    const nv_gpu *g = die_gpu(die);
    nv_falinfo fi;
    if (!g) return;
    if (nv_fal_info(g, base, &fi) != 0) {
        nv_puts("  gpu: that falcon does not answer\r\n");
        return;
    }
    uint32_t size = imem ? fi.imem : fi.dmem;
    if ((off & 3) || off >= size || cnt == 0 || cnt > 256) {
        nv_puts("  gpu: dump OFF must be word-aligned and inside the memory, COUNT 1..256\r\n");
        return;
    }
    if (off + cnt * 4 > size) cnt = (size - off) / 4;
    nv_wr32(g, base + (imem ? NV_FAL_IMEMC : NV_FAL_DMEMC), NV_FAL_MEMC_AINCR | off);
    for (uint32_t i = 0; i < cnt; i++) {
        if (i % 8 == 0) {
            nv_puts("    ");
            nv_put_hex(off + i * 4, 4);
            nv_puts(":");
        }
        nv_puts(" ");
        nv_put_hex(nv_rd32(g, base + (imem ? NV_FAL_IMEMD : NV_FAL_DMEMD)), 8);
        if (i % 8 == 7 || i + 1 == cnt) nv_puts("\r\n");
    }
}

void nv_cmd_ring(int die, int start) {
    const nv_gpu *g = die_gpu(die);
    nv_ringinfo ri;
    if (!g) return;
    if (start) {
        int rc = nv_ring_start(g);
        nv_puts(rc == 0 ? "  gpu: PRI ring start sent (the VBIOS devinit sequence)\r\n"
                : rc == -2 ? "  gpu: PRI ring command did not finish in 2 s\r\n"
                : "  gpu: PRI ring write refused\r\n");
    }
    nv_ring_read(g, &ri);
    nv_puts("  PRI ring: command ");
    nv_put_hex(ri.command, 8);
    nv_puts(" start results ");
    nv_put_hex(ri.start, 8);
    nv_puts((ri.start & 1) ? " (connected)" : " (not started)");
    nv_puts(" intr ");
    nv_put_hex(ri.intr, 8);
    nv_puts("\r\n  enumerated: ");
    nv_put_hex(ri.gpcs, 8);
    nv_puts(" GPC, ");
    nv_put_hex(ri.fbps, 8);
    nv_puts(" FBP; sys decode ");
    nv_put_hex(ri.decode, 8);
    nv_puts("; PTOP ");
    nv_put_dec(nv_rd32(g, NV_TOP_NUM_GPCS));
    nv_puts(" GPC x ");
    nv_put_dec(nv_rd32(g, NV_TOP_NUM_GPCS + 4));
    nv_puts(" TPC, ");
    nv_put_dec(nv_rd32(g, NV_TOP_NUM_GPCS + 8));
    nv_puts(" FBP\r\n");
}
