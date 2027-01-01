/*
 * test_gr.c — GR init (nv_grinit.c), the golden context and the compute class (nv_gr.c) against the
 * fake PGRAPH (fake_pgraph.h says what it models, as the die behaved)
 *
 *   make test-nvk80
 */

#include "fake_nv.h"
#include "fake_pgraph.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

/* the two dies of the K80 this was measured on, as they reported */
static const uint8_t DIE_TPCS[2][5] = { { 2, 2, 3, 3, 3 }, { 2, 3, 2, 3, 3 } };
static const uint8_t DIE_PPC[2][5][2] = {
    { { 0x1, 0x2 }, { 0x1, 0x2 }, { 0x5, 0x2 }, { 0x5, 0x2 }, { 0x5, 0x2 } },
    { { 0x1, 0x2 }, { 0x5, 0x2 }, { 0x3, 0x0 }, { 0x5, 0x2 }, { 0x5, 0x2 } },
};

/* die 0 after devinit and pgob, floorswept like that K80's die `die`: POSTed, PFIFO on, 32 MB VRAM */
#define GPC_UNIT(t, r)    (0x500000u + (uint32_t)(t) * 0x8000u + (r))
#define PPC_UNIT(t, m, r) (0x503000u + (uint32_t)(t) * 0x8000u + (uint32_t)(m) * 0x200u + (r))
#define TPC_UNIT(t, m, r) (0x504000u + (uint32_t)(t) * 0x8000u + (uint32_t)(m) * 0x800u + (r))
static uint64_t fs_h;
static void H(uint32_t a) {
    fs_h = (fs_h ^ a) * 1099511628211ull;
    fs_h = (fs_h ^ fake_pgraph_reg(a)) * 1099511628211ull;
}

/* What floorsweeping, zcull and the attribute sizes leave in the registers, hashed in a fixed order:
 * the same hash comes from nouveau's gf117_gr_init_zcull, gf117_grctx_generate_rop_mapping and
 * _attrib, gk104_grctx_generate_alpha_beta_tables and _gpc_tpc_nr, gf100_grctx_generate_sm_id and
 * _tpc_nr, gf100_gr_init_num_tpc_per_gpc, compiled verbatim with recorded writes for each die's
 * topology (a one-off reference run, not in the repo: nouveau's code is not ours to carry). */
static uint64_t floorsweep_hash(void) {
    fs_h = 1469598103934665603ull;
    for (uint32_t a = 0x418980; a <= 0x41898c; a += 4) H(a);
    for (int g = 0; g < 5; g++) { H(GPC_UNIT(g, 0x914)); H(GPC_UNIT(g, 0x910)); H(GPC_UNIT(g, 0x918)); }
    H(0x41bfd4);
    H(0x418bb8);
    for (uint32_t i = 0; i < 6; i++) H(0x418b08 + i * 4);
    H(0x41bfd0);
    H(0x41bfe4);
    for (uint32_t i = 0; i < 6; i++) H(0x41bf00 + i * 4);
    H(0x4078bc);
    for (uint32_t i = 0; i < 6; i++) H(0x40780c + i * 4);
    for (uint32_t i = 0; i < 32; i++) {
        H(0x406800 + i * 0x20);
        H(0x406804 + i * 0x20);
        H(0x406c00 + i * 0x20);
        H(0x406c04 + i * 0x20);
    }
    for (int g = 0; g < 5; g++) {
        H(GPC_UNIT(g, 0xc08));
        H(GPC_UNIT(g, 0xc8c));
        for (int t = 0; t < 3; t++) {
            H(TPC_UNIT(g, t, 0x698));
            H(TPC_UNIT(g, t, 0x4e8));
            H(GPC_UNIT(g, 0xc10 + (uint32_t)t * 4));
            H(TPC_UNIT(g, t, 0x088));
        }
        for (int p = 0; p < 2; p++) { H(PPC_UNIT(g, p, 0xc0)); H(PPC_UNIT(g, p, 0xe4)); }
    }
    for (uint32_t i = 0; i < 4; i++) { H(0x405870 + i * 4); H(0x406028 + i * 4); }
    H(0x405b00);
    H(0x405830);
    H(0x4064c4);
    return fs_h;
}

static const nv_gpu *board(int die) {
    fake_k80_board();
    fake_fifo_init();
    fake_gr_init(5);
    for (int i = 0; i < 5; i++) {
        fake_pgraph.tpcs[i] = DIE_TPCS[die][i];
        fake_pgraph.ppc[i][0] = DIE_PPC[die][i][0];
        fake_pgraph.ppc[i][1] = DIE_PPC[die][i][1];
    }
    fake.fifo = 1;
    fake.vram_mb = FAKE_VRAM_MB;
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    fake_set_reg(0, 0x100800, 6);   /* LTCs */
    nv_scan();
    const nv_gpu *g = &g_nv.gpu[0];
    nv_fifo_of(g)->ready = 0;
    nv_pramin_forget(g);
    nv_pgob_result pr;
    nv_gr_pgob(g, &pr);
    return g;
}

static uint64_t table_hash(const nv_gr_init *t, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w[4] = { t[i].addr, t[i].count, t[i].pitch, t[i].data };
        for (int k = 0; k < 4; k++) h = (h ^ w[k]) * 1099511628211ull;
    }
    return h;
}

/* The ported tables, pinned: an edit to one of them (a lost entry, a changed value) fails here. */
static void test_tables(void) {
    static const struct { int ctx, which; uint32_t n; uint64_t hash; } T[] = {
        { 0, NV_GR_MMIO, 116, 0 }, { 0, NV_GR_ICMD, 246, 0 }, { 0, NV_GR_MTHD_A197, 297, 0 },
        { 0, NV_GR_MTHD_902D, 14, 0 }, { 1, NV_GRCTX_HUB, 93, 0 }, { 1, NV_GRCTX_GPC_0, 28, 0 },
        { 1, NV_GRCTX_ZCULL, 24, 0 }, { 1, NV_GRCTX_GPC_1, 18, 0 }, { 1, NV_GRCTX_TPC, 44, 0 },
        { 1, NV_GRCTX_PPC, 13, 0 },
    };
    static const uint64_t HASH[] = { 0x50eed8f6ebeea466ull, 0xbf990b1bd1a02d39ull, 0x8fae8eb445036934ull,
                                     0x83ac3b4648c39d0eull, 0x3cfb04498a11982dull, 0xdb0f0bb335ccbaf7ull,
                                     0x08b37b1b036778e3ull, 0xd54ffc3a97d72e72ull, 0xde4a3d7198d18378ull,
                                     0x26f58b8835276dcfull };
    for (uint32_t k = 0; k < sizeof(T) / sizeof(T[0]); k++) {
        const nv_gr_init *init;
        uint32_t n;
        int rc = T[k].ctx ? nv_grctx_list(T[k].which, &init, &n) : nv_grinit_list(T[k].which, &init, &n);
        CHECK(rc == 0 && n == T[k].n, "table length as nouveau's");
        if (rc == 0 && table_hash(init, n) != HASH[k])
            printf("  table %u hash 0x%016llxull\n", k, (unsigned long long)table_hash(init, n));
        CHECK(rc == 0 && table_hash(init, n) == HASH[k], "table content pinned");
    }
    const nv_gr_init *tpc;
    uint32_t n, found = 0;
    nv_grctx_list(NV_GRCTX_TPC, &tpc, &n);
    for (uint32_t i = 0; i < n; i++)
        if (tpc[i].addr == 0x419f70) found = tpc[i].data;
    CHECK(found == 0x6300, "TPC list is gk110b's (0x419f70 = 0x6300, gk110 has 0x7300)");
}

static void test_policy(void) {
    board(0);
    CHECK(nv_wr_allowed(0x400000) && nv_wr_allowed(0x41fffc) && nv_wr_allowed(0x500000) &&
          nv_wr_allowed(0x57fffc) && nv_wr_allowed(0x17e91c) && nv_wr_allowed(0x17e920),
          "PGRAPH, every GPC window, the two LTC words allowed");
    CHECK(!nv_wr_allowed(0x420000) && !nv_wr_allowed(0x580000) && !nv_wr_allowed(0x17e924) &&
          !nv_wr_allowed(0x3ffffc), "and nothing next to them");
}

static void test_topo(void) {
    static const uint8_t TILES[2][13] = { { 2, 3, 4, 0, 1, 2, 3, 4, 1, 2, 3, 4, 0 },
                                          { 1, 3, 4, 0, 2, 1, 3, 4, 2, 1, 3, 4, 0 } };
    for (int d = 0; d < 2; d++) {
        const nv_gpu *g = board(d);
        nv_grtopo t;
        nv_gr_reset(g);
        CHECK(nv_gr_topo(g, &t) == 0, "topology read");
        CHECK(t.gpc_nr == 5 && t.tpc_total == 13 && t.tpc_max == 3 && t.rop_nr == 2, "5 GPCs, 13 TPCs");
        CHECK(t.ppc_total == (d ? 9 : 10) && t.ppc_tpc_nr[2][0] == (d ? 2 : 2) && t.ppc_mask[2] == (d ? 1 : 3),
              "PPCs from the masks (die 1's GPC2 has one)");
        CHECK(t.screen_tile_row_offset == 2 && memcmp(t.tile, TILES[d], 13) == 0 && t.tile[13] == 0xff,
              "screen tiles as nouveau's gf100_gr_oneinit_tiles gives (checked against it verbatim)");
        CHECK(t.sm_nr == 13 && t.sm_gpc[0] == 0 && t.sm_tpc[0] == 0 && t.sm_gpc[5] == 0 && t.sm_tpc[5] == 1 &&
              t.sm_gpc[12] == 4 && t.sm_tpc[12] == 2, "SM ids TPC-major, as gf100_gr_oneinit_sm_id");
    }
    board(0);
    fake_pgraph.tpcs[1] = 9;
    nv_grtopo t;
    nv_gr_reset(&g_nv.gpu[0]);
    CHECK(nv_gr_topo(&g_nv.gpu[0], &t) == -1, "more than 8 TPCs in a GPC: refused");
}

static void test_ports(void) {
    const nv_gpu *g = board(0);
    nv_gr_reset(g);
    static const nv_gr_init B[] = { { 0x000038, 1, 0x01, 0x0fac6881 }, { 0x0000e8, 3, 0x01, 0x400 },
                                    { 0x01e100, 1, 0x01, 0x1 } };
    CHECK(nv_gr_icmd(g, B, 3) == 0 && fake_pgraph.icmd_sent == 5 && fake_pgraph.icmd_lost == 0,
          "icmd: every bundle sent, each waited out");
    CHECK(fake_pgraph_reg(0x400208) == 0, "icmd port closed after");
    static const nv_gr_init M[] = { { 0x000800, 2, 0x40, 0x7 }, { 0x001c00, 1, 0x04, 0x9 } };
    CHECK(nv_gr_mthd(g, M, 2, 0xa197) == 0 && fake_pgraph.mthd_sent == 3 && fake_pgraph.mthd_bad == 0,
          "methods: 0x80000000 | class | method << 14");
}

static void test_golden(void) {
    for (int d = 0; d < 2; d++) {
        const nv_gpu *g = board(d);
        fake_out_clear();
        nv_cmd("gr 0 ctx");
        nv_grctx *r = nv_grctx_of(g);
        if (fake_pgraph.golden_missing) printf("  golden_missing 0x%x\n", fake_pgraph.golden_missing);
        CHECK(fake_out_has("GR context OK") && r->ready, "gpu gr 0 ctx");
        CHECK(fake_pgraph.golden_ok && fake_pgraph.saves == 1, "the golden context holds all of GR init");
        static const uint64_t FS[2] = { 0xf175295c8dc68c06ull, 0xef3aedae4331dab3ull };
        CHECK(floorsweep_hash() == FS[d], "floorsweeping, zcull, attribute sizes: the registers nouveau's code leaves");
        CHECK(fake_out_has("GPCs 5, TPCs 2,") && fake_out_has("screen tiles (row offset 2)"), "topology printed");
        if (!r->ready) continue;
        CHECK(fake_vram_rd(r->chan->inst + 0x210) == 0, "the golden channel keeps no context pointer");
        CHECK(fake_vram_rd(r->cchan->inst + 0x210) == ((uint32_t)nv_arena_va(r->ctx) | 4u),
              "compute channel: its own context");
        CHECK(fake_vram_rd(r->ctx + 0x100) == 0x0b000000u && fake_vram_rd(r->ctx + 0x200) == 0x60d0c0deu,
              "its context is a copy of the golden image");
        CHECK(r->npatch == (d ? 34u : 36u) && fake_vram_rd(r->ctx) == r->npatch &&
              fake_vram_rd(r->ctx + 4) == (uint32_t)(nv_arena_va(r->mmio) >> 8), "header: MMIO list pairs, VA >> 8");
        CHECK(fake_vram_rd(r->mmio) == 0x40800c && fake_vram_rd(r->mmio + 4) == (uint32_t)(nv_arena_va(r->pagepool) >> 8) &&
              fake_vram_rd(r->mmio + 0x50) == 0x418810 &&
              fake_vram_rd(r->mmio + 0x54) == (0x80000000u | (uint32_t)(nv_arena_va(r->attrib) >> 12)),
              "MMIO list: pagepool, then bundle, attrib_cb (nouveau's order)");
        CHECK(fake_vram_rd(r->mmio + 0x60) == 0x405830 && fake_vram_rd(r->mmio + 0x64) == ((0x218u << 16) | 0x648u) &&
              fake_vram_rd(r->mmio + 0x4c) == ((0x180u << 16) | 0x600u), "attribute sizes, bundle limits (gk110b)");
        CHECK(fake_pgraph_reg(0x404170) == 0x10 && fake_pgraph_reg(0x40802c) == 1, "FE power back to auto; SCC RAM init");
        CHECK(fake_pgraph_reg(0x400500) == 0x00010001u && fake_pgraph_reg(0x409c24) == 0 &&
              fake_pgraph_reg(0x4188ac) == 6 && fake_pgraph_reg(0x4188b4) == (uint32_t)(r->mmu_wr >> 8),
              "PGRAPH enabled, GPC MMU fault buffers, LTC count");
        fake_out_clear();
        nv_cmd("gr 0 compute");
        CHECK(fake_pgraph.i2m == 1 && fake_pgraph.sems == 2, "inline to memory and two report semaphores ran");
        CHECK(fake_out_has("COMPUTE OK"), "gpu gr 0 compute");
    }
}

/* The fake's rules each fail the golden context alone (so the model can fail) */
static void test_golden_needs(void) {
    const nv_gpu *g = board(0);
    nv_grctx *r = nv_grctx_of(g);
    nv_gr_golden(g, r);
    CHECK(fake_pgraph.golden_ok, "baseline");
    /* the compute channel without its MMIO list: methods consumed, nothing lands */
    nv_vram_wr32(g, r->ctx, 0);
    nv_bar_flush(g);
    fake_out_clear();
    nv_cmd("gr 0 compute");
    CHECK(fake_out_has("COMPUTE FAILED") && fake_pgraph.i2m == 0, "no MMIO list: nothing lands (the die before 4.1)");
    /* a context that is not the golden one */
    board(0);
    r = nv_grctx_of(&g_nv.gpu[0]);
    nv_gr_golden(&g_nv.gpu[0], r);
    nv_vram_wr32(&g_nv.gpu[0], r->ctx + 0x200, 0);
    nv_bar_flush(&g_nv.gpu[0]);
    fake_out_clear();
    nv_cmd("gr 0 compute");
    CHECK(fake_out_has("COMPUTE FAILED"), "a context without GR init: nothing lands");
    /* un-POSTed */
    board(0);
    fake_set_reg(0, NV_POSTED_REG, 0);
    fake_out_clear();
    nv_cmd("gr 0 ctx");
    CHECK(fake_out_has("not POSTed"), "gpu gr ctx refuses an un-POSTed die");
    /* without pgob the hub never finishes */
    fake_k80_board();
    fake_fifo_init();
    fake_gr_init(5);
    fake.fifo = 1;
    fake.vram_mb = FAKE_VRAM_MB;
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    nv_scan();
    nv_fifo_of(&g_nv.gpu[0])->ready = 0;
    fake_out_clear();
    nv_cmd("gr 0 ctx");
    CHECK(fake_out_has("GR context FAILED at: PGRAPH reset / GPC") || fake_out_has("GR context FAILED at: GR init"),
          "without pgob: PGRAPH's units don't answer");
}


/* nv_qmd_build against the bit positions of open-gpu-doc cla1c0qmd.h (QMD 00_06), by word */
static void test_qmd(void) {
    uint32_t q[NV_QMD_WORDS];
    nv_qmd_build(q, 0x0000001220304100ull, 0x100, 0x0000003420305100ull, 0x77, 16, 128, 8);
    CHECK(q[6] == 1u << 10, "SEMAPHORE_RELEASE_ENABLE0: bit 202");
    CHECK(q[7] == 0xfc000000u, "cache invalidates: bits 250-255");
    CHECK(q[8] == 0, "PROGRAM_OFFSET 0");
    CHECK(q[11] == ((1u << 14) | (1u << 16) | (1u << 26)), "FE_SYSMEMBAR, L1_SYSMEMBAR, no call limit");
    CHECK(q[12] == 16 && q[13] == 0x00010001u, "grid 16 x 1 x 1");
    CHECK(q[17] == 0 && q[18] == 128u << 16 && q[19] == 0x00010001u, "no shared memory; block 128 x 1 x 1");
    CHECK(q[20] == (1u | (1u << 29)), "constant buffer 0 valid; L1 16 KB");
    CHECK(q[23] == 0x20305100u && q[24] == (0x34u | (1u << 31)) && q[25] == 0x77, "release 0: address, one word, payload");
    CHECK(q[29] == 0x20304100u && q[30] == (0x12u | (1u << 14) | (0x100u << 15)), "cb0: address, invalidate, 256 bytes");
    CHECK(q[45] == 0 && q[46] == 8u << 24 && q[47] == ((0x30u << 24) | 0x800u), "no local memory; 8 registers; CRS 0x800; SASS 0x30");
    int others = 0;
    for (uint32_t i = 0; i < NV_QMD_WORDS; i++)
        if (i != 6 && i != 7 && i != 11 && i != 12 && i != 13 && i != 18 && i != 19 && i != 20 && i != 23 && i != 24 &&
            i != 25 && i != 29 && i != 30 && i != 46 && i != 47 && q[i]) others++;
    CHECK(others == 0, "every other word 0");
}

static void test_kernel(void) {
    const nv_gpu *g = board(0);
    fake_out_clear();
    nv_cmd("gr 0 kernel");
    CHECK(fake_out_has("run gpu gr N ctx first"), "no compute channel yet: refused");
    nv_cmd("gr 0 ctx");
    fake_out_clear();
    nv_cmd("gr 0 kernel");
    nv_kernel *k = nv_kernel_of(g);
    if (fake_pgraph.launch_err) printf("  launch_err %d\n", fake_pgraph.launch_err);
    CHECK(fake_pgraph.launches == 1 && fake_pgraph.ran_threads == 2048, "one launch, 16 CTAs of 128 threads");
    CHECK(fake_out_has("2048 of 2048 words") && fake_out_has("KERNEL OK"), "gpu gr 0 kernel");
    CHECK(fake_vram_rd(k->out + 5 * 4) == (0x5a5a0000u ^ 5) && fake_vram_rd(k->sem) == k->seq, "output and release read back");
    CHECK(fake_pgraph.fw_0248 == 64, "Mesa's GK110 setup: 64 writes to 0x248");
    fake_out_clear();
    nv_cmd("gr 0 kernel");
    CHECK(fake_pgraph.launches == 2 && fake_pgraph.fw_0248 == 64 && fake_out_has("KERNEL OK"),
          "second launch: setup not sent again, new payload");
    fake_pgraph.bad_index = 1000;
    fake_out_clear();
    nv_cmd("gr 0 kernel");
    CHECK(fake_out_has("2047 of 2048 words") && fake_out_has("first bad out[0x03e8]") && fake_out_has("KERNEL FAILED"),
          "one wrong word: found, named");
    fake_pgraph.bad_index = -1;
    fake_pgraph.no_writes = 1;
    fake_out_clear();
    nv_cmd("gr 0 kernel");
    CHECK(fake_out_has("0 of 2048 words") && fake_out_has("KERNEL FAILED"),
          "a grid that writes nothing: the last run's words don't count (out is refilled)");
    fake_pgraph.no_writes = 0;
    const uint32_t *fw;
    uint32_t fn;
    nv_kernel_fixture(&fw, &fn);
    CHECK(fn == 22 && fw[2] == 0x109c0002u && fw[21] == 0x18000000u, "fixture: 11 instructions, s2r first, exit last");
    /* on a context without GR init nothing runs: the driver reports the grid never finished */
    board(0);
    nv_grctx *r = nv_grctx_of(&g_nv.gpu[0]);
    nv_gr_golden(&g_nv.gpu[0], r);
    nv_vram_wr32(&g_nv.gpu[0], r->ctx + 0x200, 0);
    nv_bar_flush(&g_nv.gpu[0]);
    nv_kernel_of(&g_nv.gpu[0])->code = 0;
    nv_kernel_of(&g_nv.gpu[0])->setup_done = 0;
    fake_out_clear();
    nv_cmd("gr 0 kernel");
    CHECK(fake_out_has("the grid never finished") && fake_out_has("KERNEL FAILED"), "no GR init: the grid never finishes");
}

int main(void) {
    test_tables();
    test_policy();
    test_topo();
    test_ports();
    test_golden();
    test_golden_needs();
    test_qmd();
    test_kernel();
    printf("nv gr tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
