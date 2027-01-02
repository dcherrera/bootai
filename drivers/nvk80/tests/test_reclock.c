/*
 * test_reclock.c — the VBIOS's performance tables (nv_pstate.c), the clock programming (nv_clk.c) and
 * the reclock with its voltage, read-back and fallback (nv_reclock.c) on the fake board.
 *
 * The PROM holds a VBIOS built here in the K80's shapes (BIT 'P' v2: perf v0x40, cstep v0x10,
 * boost v0x11, volt v0x50 ranged GPIO, vmap v0x20; BIT 'C' PLL limits v0x40; the DCB GPIO table
 * v0x41), with our own values; the die's registers start at a K80 test board's boot values (fake_clk.c).
 *
 *   make test-nvk80
 */

#include "fake_nv.h"
#include "fake_clk.h"
#include "fake_sm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); \
        if (getenv("RC_DEBUG")) printf("%s\n", fake.out); \
    } \
} while (0)

static uint8_t rom[0x8000];

static void put16(uint32_t o, uint32_t v) { rom[o] = (uint8_t)v; rom[o + 1] = (uint8_t)(v >> 8); }
static void put32(uint32_t o, uint32_t v) { put16(o, v); put16(o + 2, v >> 16); }

/* perf entry: id, voltage id, pcie, then the nine domains in MHz */
static void perf_entry(uint32_t e, uint8_t id, uint8_t volt, uint8_t pcie, const uint16_t mhz[9]) {
    rom[e] = id;
    rom[e + 2] = volt;
    rom[e + 0xb] = pcie;
    for (int d = 0; d < 9; d++) put16(e + 26 + 4u * (uint32_t)d, mhz[d]);
}

static void vmap_entry(int id, uint8_t mode, uint8_t link, uint32_t min, uint32_t max, int32_t a0, int32_t a1,
                       int32_t a2) {
    uint32_t e = 0x700 + 13 + 34u * (uint32_t)id;
    rom[e] = mode;
    rom[e + 1] = link;
    put32(e + 2, min);
    put32(e + 6, max);
    put32(e + 0x0a, (uint32_t)a0);
    put32(e + 0x0e, (uint32_t)a1);
    put32(e + 0x12, (uint32_t)a2);
}

static void pll_entry(int i, uint32_t reg, uint16_t refmhz, uint32_t lim, uint16_t vmin, uint16_t vmax, uint16_t imin,
                      uint16_t imax, uint8_t mmin, uint8_t mmax) {
    uint32_t e = 0x900 + 5 + 16u * (uint32_t)i;
    rom[e] = 0x08;
    put16(e + 1, lim);
    put32(e + 3, reg);
    put16(e + 9, refmhz);
    put16(lim, vmin);
    put16(lim + 2, vmax);
    put16(lim + 4, imin);
    put16(lim + 6, imax);
    rom[lim + 8] = mmin;
    rom[lim + 9] = mmax;
    rom[lim + 10] = 8;
    rom[lim + 11] = 255;
    rom[lim + 12] = 1;
    rom[lim + 13] = 63;
}

static void make_rom(void) {
    memset(rom, 0, sizeof(rom));
    put16(0, 0xAA55);
    put16(0x18, 0x40);
    put32(0x40, 0x52494350u);
    put16(0x44, 0x10de);
    put16(0x46, 0x102d);
    put16(0x4A, 0x18);
    put16(0x50, 0x40);            /* 32 KB */
    rom[0x55] = 0x80;             /* last */
    const uint8_t bit[] = { 0xFF, 0xB8, 'B', 'I', 'T', 0, 0x00, 0x01, 12, 6, 4, 0 };
    memcpy(rom + 0x100, bit, sizeof(bit));
    const uint8_t ent[] = { 'i', 2, 5, 0, 0x80, 0x01, 'P', 2, 0x68, 0, 0x00, 0x03, 'C', 1, 16, 0, 0x80, 0x03, 'I', 1, 18, 0, 0xa0, 0x01 };
    memcpy(rom + 0x10C, ent, sizeof(ent));
    put32(0x180, 0x80211f00u);
    rom[0x184] = 0x01;
    put16(0x1a0, 0x0200);         /* 'I': a script table (devinit's; the loader wants one) */
    put16(0x0200, 0x1000);
    rom[0x1000] = 0x71;           /* DONE */
    /* BIT 'P' v2: perf, volt, vmap, boost, cstep */
    put32(0x300 + 0x00, 0x400);
    put32(0x300 + 0x0c, 0x600);
    put32(0x300 + 0x20, 0x700);
    put32(0x300 + 0x30, 0x500);
    put32(0x300 + 0x34, 0x580);
    /* perf v0x40: hdr 6, entries of 26 + 9 x 4 */
    const uint8_t ph[] = { 0x40, 6, 26, 4, 9, 3 };
    memcpy(rom + 0x400, ph, sizeof ph);
    const uint16_t boot[9] = { 648, 648, 648, 324, 648, 648, 405, 324, 540 };
    const uint16_t p0[9] = { 1098, 1054, 1054, 2505, 1098, 1080, 540, 324, 540 };
    perf_entry(0x406, 0x07, 9, 3, boot);
    memset(rom + 0x406 + 62, 0xff, 1);   /* an empty slot between */
    perf_entry(0x406 + 124, 0x0f, 7, 2, p0);
    /* boost v0x11: P07 pinned at 648, P0f 1098..1751 (rop and hubk07 at 96 %) */
    const uint8_t bh[] = { 0x11, 6, 6, 6, 3, 2 };
    memcpy(rom + 0x500, bh, sizeof bh);
    uint32_t b0 = 0x506, b1 = 0x506 + 24;
    put16(b0, 7u << 5); put16(b0 + 2, 648); put16(b0 + 4, 648);
    put16(b1, 15u << 5); put16(b1 + 2, 1098); put16(b1 + 4, 1751);
    const uint8_t doms[3] = { 2, 4, 1 }, pct[3] = { 96, 100, 96 };
    for (int s = 0; s < 3; s++) {
        uint32_t d0 = b0 + 6 + 6u * (uint32_t)s, d1 = b1 + 6 + 6u * (uint32_t)s;
        rom[d0] = doms[s]; rom[d0 + 1] = 100; put16(d0 + 2, 648); put16(d0 + 4, 648);
        rom[d1] = doms[s]; rom[d1 + 1] = pct[s];
        put16(d1 + 2, s == 1 ? 1098 : 1054);
        put16(d1 + 4, s == 1 ? 1751 : 1681);
    }
    /* cstep v0x10: P07 -> X0, P0f -> X0..X3 */
    const uint8_t ch[] = { 0x10, 6, 8, 2, 5, 4 };
    memcpy(rom + 0x580, ch, sizeof ch);
    put16(0x586, 7u << 5); rom[0x586 + 3] = 0;
    put16(0x58e, 15u << 5); rom[0x58e + 3] = 3;
    const uint16_t xf[4] = { 648, 1098, 1424, 1751 };
    const uint8_t xv[4] = { 9, 12, 13, 14 };
    for (int i = 0; i < 4; i++) { put16(0x596 + 5u * (uint32_t)i, xf[i]); rom[0x596 + 5u * (uint32_t)i + 4] = xv[i]; }
    /* volt v0x50: ranged GPIO VID, 5 bits, 1187.5 mV - 12.5 mV a step */
    rom[0x600] = 0x50; rom[0x601] = 0x1d; rom[0x602] = 4;
    rom[0x604] = 0x02; rom[0x606] = 0x1f;
    put32(0x60a, 800000); put32(0x60e, 1187500); put32(0x612, 1187500); put16(0x616, (uint16_t)-12500);
    /* vmap v0x20: 16 entries, max0 = id 1 (1.0 V) */
    rom[0x700] = 0x20; rom[0x701] = 13; rom[0x702] = 34; rom[0x703] = 16; rom[0x707] = 1; rom[0x708] = 0;
    for (int i = 0; i < 16; i++) vmap_entry(i, 0, 0xff, 0, 0, 0, 0, 0);
    vmap_entry(1, 3, 0xff, 1000000, 1000000, 0, 0, 0);
    vmap_entry(7, 0, 8, 800000, 900000, 8500000, 0, 0);       /* 850 mV + id 8 */
    vmap_entry(8, 1, 0xff, 0, 50000, 0, 0, 64);                /* + 976.5 uV a degree */
    vmap_entry(9, 0, 0xff, 800000, 900000, 8650000, 0, 0);    /* 865 mV */
    vmap_entry(12, 0, 0xff, 800000, 950000, 8000000, 100, 0); /* 800 mV + 10 uV a speedo unit */
    vmap_entry(13, 0, 0xff, 800000, 1100000, 9250000, 0, 0);  /* 925 mV */
    vmap_entry(14, 0, 0xff, 800000, 1187500, 10500000, 0, 0); /* 1050 mV: over max0 */
    /* BIT 'C' v1 -> PLL limits v0x40 */
    put16(0x380 + 8, 0x900);
    const uint8_t lh[] = { 0x40, 5, 16, 4 };
    memcpy(rom + 0x900, lh, sizeof lh);
    pll_entry(0, 0x137000, 405, 0x980, 1200, 2404, 50, 110, 8, 8);
    pll_entry(1, 0x137020, 810, 0x990, 1100, 2200, 25, 100, 17, 32);
    pll_entry(2, 0x137040, 810, 0x9a0, 1100, 2200, 25, 100, 17, 32);
    pll_entry(3, 0x1370e0, 810, 0x9b0, 1100, 2200, 25, 100, 17, 32);
    /* DCB v0x40 -> GPIO v0x41: VID0..4 on lines 0..4 (logic 0/1), a fan line */
    put16(0x36, 0xa00);
    rom[0xa00] = 0x40; rom[0xa01] = 27; rom[0xa02] = 0; rom[0xa03] = 8;
    put16(0xa00 + 0x0a, 0xa80);
    rom[0xa80] = 0x41; rom[0xa81] = 6; rom[0xa82] = 6; rom[0xa83] = 5;
    const uint8_t fn[6] = { 0x04, 0x05, 0x06, 0x1a, 0x73, 0x09 };
    for (int i = 0; i < 6; i++) {
        uint32_t e = 0xa86 + 5u * (uint32_t)i;
        put32(e, (uint32_t)i | ((uint32_t)fn[i] << 8) | (i < 5 && ((22 >> i) & 1) ? 0x80u : 0));   /* default: VID 22 */
        rom[e + 4] = 0x4f;   /* log 0/1 */
    }
}

static void board(int compute) {
    make_rom();
    fake_k80_board();
    if (compute) {
        fake_fifo_init();
        fake_gr_init(5);
        fake.fifo = 1;
        fake.vram_mb = FAKE_VRAM_MB;
    }
    fake.die[0].prom = rom;
    fake.die[0].prom_size = sizeof(rom);
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    fake_set_reg(0, 0x100800, 6);
    fake_clk_init();
    nv_scan();
    if (!compute) nv_grctx_of(&g_nv.gpu[0])->ready = 0;   /* no compute state left from the last board */
    if (compute) {
        const nv_gpu *g = &g_nv.gpu[0];
        nv_fifo_of(g)->ready = 0;
        nv_pramin_forget(g);
        nv_pgob_result pr;
        nv_gr_pgob(g, &pr);
        nv_cmd("gr 0 ctx");
    }
}

static nv_vbios vb;
static nv_pstates ps;

static void test_tables(void) {
    make_rom();
    nv_rom r;
    r.source = "test";
    CHECK(nv_rom_parse(rom, sizeof rom, &r) == 0, "the test ROM parses");
    nv_vbios_set(&vb, rom, sizeof rom, r.img[0].size, 0, r.bit_off);
    CHECK(nv_pstates_read(&vb, &ps) == 0 && ps.nperf == 2, "two P-states (the 0xff slot skipped)");
    const nv_perf *p0 = nv_pstate_find(&ps, 0x0f);
    CHECK(p0 && p0->volt == 7 && p0->pcie == 2 && p0->khz[NV_DOM_GPC] == 1098000 && p0->khz[NV_DOM_MEM] == 2505000 &&
          p0->khz[NV_DOM_ROP] == 1054000 && p0->khz[NV_DOM_HUBK01] == 1080000, "P0's domains");
    CHECK(nv_cstate_count(&ps, 0x0f) == 5 && nv_cstate_count(&ps, 0x07) == 2 && nv_cstate_count(&ps, 0x03) == 0,
          "cstates: the base plus steps 0..index");
    nv_cstate cs;
    CHECK(nv_cstate_get(&ps, 0x0f, 0, &cs) == 0 && cs.volt == 7 && cs.khz[NV_DOM_GPC] == 1098000 &&
          cs.khz[NV_DOM_ROP] == 1098000,
          "the base: perf clocks under the unscaled boost clamp (nouveau: rop 1054 lifts to the P-state's 1098)");
    CHECK(nv_cstate_get(&ps, 0x0f, 4, &cs) == 0 && cs.volt == 14 && cs.khz[NV_DOM_GPC] == 1751000 &&
          cs.khz[NV_DOM_HUBK06] == 1751000 && cs.khz[NV_DOM_ROP] == 1680960 && cs.khz[NV_DOM_HUBK07] == 1680960 &&
          cs.khz[NV_DOM_MEM] == 2505000, "the top step: gpc/hubk06 at 100 %, rop/hubk07 at 96 %, memory the P-state's");
    CHECK(nv_cstate_get(&ps, 0x0f, 2, &cs) == 0 && cs.khz[NV_DOM_ROP] == 1054080,
          "a step: 96 % of 1098 (1054.08, over the boost minimum)");
    CHECK(nv_cstate_get(&ps, 0x0f, 5, &cs) == -1, "past the last step: none");
    CHECK(ps.volt.type == NV_VOLT_GPIO && ps.volt.ranged && ps.volt.vidmask == 0x1f && ps.volt.step_uv == -12500 &&
          ps.volt.base_uv == 1187500 && ps.nvid == 5 && ps.vid[3].line == 3 && ps.vid[4].log1 == 1,
          "the regulator: ranged GPIO VID on lines 0..4");
    CHECK(nv_volt_map(&ps, 7, 2000, 40) == 850000 + 39062, "vmap mode 0 + a linked mode 1 (temperature)");
    CHECK(nv_volt_map(&ps, 12, 2000, 40) == 820000 && nv_volt_map(&ps, 12, 0, 40) == 800000, "speedo term");
    CHECK(nv_volt_map(&ps, 1, 2000, 40) == 1000000 && nv_volt_map(&ps, 12, -1, 40) == -1,
          "mode 3 = the middle; no speedo = no map");
    uint32_t uv;
    CHECK(nv_volt_vid(&ps.volt, 925000, &uv) == 21 && uv == 925000 && nv_volt_vid(&ps.volt, 925001, &uv) == 20 &&
          uv == 937500, "the lowest VID at or over the voltage");
    CHECK(nv_volt_vid(&ps.volt, 1200000, &uv) == -1, "over the regulator: none");
    nv_pll_limits l;
    int N, M, P;
    CHECK(nv_pll_limits_read(&vb, 0x137000, &l) == 0 && l.vco_max == 2404000 && l.m_min == 8 && l.refclk == 405000,
          "GPC PLL limits");
    CHECK(nv_pll_calc(&l, 405000, 1751000, &N, &M, &P) == 1721250 && N == 34 && M == 8 && P == 1,
          "the PLL never lands above the target (nouveau's rounding gives 1771.9)");
    CHECK(nv_pll_calc(&l, 405000, 1098000, &N, &M, &P) == 1088437 && N == 43 && P == 2, "P0 base: P 2, N 43");
    CHECK(nv_pll_limits_read(&vb, 0x132000, &l) == -1, "no entry: none");
}

static void test_policy(void) {
    CHECK(nv_wr_allowed(0x137000) && nv_wr_allowed(0x137100) && nv_wr_allowed(0x1371d0) && nv_wr_allowed(0x00d614) &&
          nv_wr_allowed(0x00d604) && nv_wr_allowed(0x122634), "core clocks, VID lines, the fuse dance allowed");
    CHECK(nv_wr_allowed(0x1373f4) && nv_wr_allowed(0x132000) && nv_wr_allowed(0x10f300) && nv_wr_allowed(0x115974) &&
          nv_wr_allowed(0x10a7e0), "the memory reclock's: memory PLLs, PFB, partitions, the FB pause");
    CHECK(!nv_wr_allowed(0x101000) && !nv_wr_allowed(0x100000) && !nv_wr_allowed(0x00d690) && !nv_wr_allowed(0x10a7c0) &&
          !nv_wr_allowed(0x132100) && !nv_wr_allowed(0x001620) && !nv_wr_allowed(0x0026f0), "host access (cut BAR0 on the die), straps, the rest of PFB, past the GPIO lines, the PMU output itself refused");
}

static uint32_t reg(uint32_t off) { return fake_get_reg(0, off); }

static void test_set(void) {
    board(1);
    fake_out_clear();
    nv_cmd("clk 0 measure");
    CHECK(fake_out_has("SM clock 324.0 MHz"), "boot: the SMs at half the gpc domain");
    fake_out_clear();
    nv_cmd("pstate 0");
    CHECK(fake_out_has("speedo 2000") && fake_out_has("temperature 40 C") && fake_out_has("VID 22 = 912.5 mV") &&
          fake_out_has("cap 1000.0 mV"), "speedo, temperature, the boot VID, the cap (max0)");
    CHECK(fake_out_has("*3: SM 712.0 MHz") && fake_out_has("4: SM 875.5 MHz (gpc 1751.0 MHz), 1050.0 mV"),
          "the best step is the highest under the cap");
    CHECK(reg(0x122634) == 0x41 && (reg(0x022400) & 0x800) == 0 && (reg(0x021000) & 1) == 0,
          "the fuse read restored 0x122634, 0x22400, 0x21000");

    fake_out_clear();
    uint32_t w0 = fake_clk.gpio_writes;
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("step 2: gpc 1088.4 MHz") && fake_out_has("SM clock 544.2 MHz"),
          "P0 step 2: the GPC PLL, measured by the clock kernel");
    CHECK(fake_clk.gpio_writes == w0 && fake_clk_vid() == 22, "889 mV needed, 912.5 there (the boot VID, our floor): untouched");
    CHECK((reg(0x137100) & 1) && (reg(0x137000) & 5) == 5 && reg(0x137004) == 0x00022b08,
          "gpc on its PLL (enabled, sync), coef P 2 N 43 M 8");
    CHECK(fake_sm_hook.sm_khz == 544218, "the fake SMs run at what the registers give");

    fake_out_clear();
    fake_clk.first_gpio_write = fake_clk.first_coef_write = 0;
    fake_clk.writes = 0;
    nv_cmd("clk 0 set 0x0f");
    CHECK(fake_out_has("step 3: gpc 1417.5 MHz") && fake_out_has("VID 21 = 925.0 mV") && fake_out_has("SM clock 708.7 MHz"),
          "no step: the best (3), voltage raised to 925 mV");
    CHECK(fake_clk.first_gpio_write && fake_clk.first_coef_write && fake_clk.first_gpio_write < fake_clk.first_coef_write,
          "the voltage goes up before the clocks");
    CHECK(fake_clk_vid() == 21 && (reg(0x00d610) & 0x3000) == 0x3000 && (reg(0x00d61c) & 0x3000) == 0x2000,
          "the lines driven: bit 0 high, bit 3 low");

    fake_out_clear();
    nv_cmd("clk 0 set 0x0f 4");
    CHECK(fake_out_has("over the cap") && fake_clk_vid() == 21 && fake_sm_hook.sm_khz == 708750,
          "the top step needs 1050 mV: refused, nothing changed");

    fake_out_clear();
    fake_clk.writes = 0;
    fake_clk.first_gpio_write = fake_clk.first_coef_write = fake_clk.last_gpio_write = 0;
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("step 2: gpc 1088.4 MHz") && fake_clk_vid() == 22 &&
          fake_clk.last_gpio_write > fake_clk.first_coef_write, "down a step: back to the boot VID, after the clocks");
    nv_cmd("clk 0 set 0x07 0");
    CHECK(fake_clk_vid() == 22, "the boot P-state needs 865 mV: never under the boot VID");

    nv_cmd("clk 0 set 0x0f 3");
    nv_reclock_forget(0);   /* a reload: the die keeps 708.7 MHz and VID 21 */
    fake_out_clear();
    nv_cmd("clk 0 boot");
    CHECK(fake_out_has("back on the boot clocks") && fake_clk_vid() == 22, "boot after a reload: the VBIOS's boot VID (the DCB default), not the one sensed");
    CHECK(!(reg(0x137100) & 1) && reg(0x137160) == 3 && reg(0x1371d0) == 0x81100303 && fake_sm_hook.sm_khz == 324000,
          "boot: the divider path devinit left");
}

static void test_faults(void) {
    board(1);
    fake_clk.nolock = 1;
    fake_out_clear();
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("stage 4 failed on engine 0") && fake_out_has("back on the boot clocks") &&
          !(reg(0x137100) & 1) && fake_sm_hook.sm_khz == 324000, "a PLL that never locks: back on the boot clocks");

    board(1);
    nv_cmd("clk 0 set 0x0f 3");
    fake_clk.nolock = 1;
    fake_out_clear();
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("back on the boot clocks") && fake_clk_vid() == 22, "a fallback from a raised voltage: the boot VID again");

    board(1);
    fake_clk.sm_half = 1;
    fake_sm_hook.sm_khz = fake_clk_sm_khz();
    fake_out_clear();
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("the SMs run at 272.1 MHz, the registers say 544.2 MHz") && fake_out_has("FALLBACK FAILED"),
          "SMs that disagree with the registers: refused (and the fallback's own check fails too)");

    board(1);
    fake_clk.vid_stuck = 1;
    fake_out_clear();
    nv_cmd("clk 0 set 0x0f 3");
    CHECK(fake_out_has("the VID lines did not take the new voltage") && fake_out_has("back on the boot clocks") &&
          fake_clk.pll_coef_writes == 0, "a VID that does not move: the clocks never go up");

    board(1);
    fake_clk.temp = 90;
    fake_out_clear();
    uint32_t w = fake_clk.writes;
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("too hot: refused") && fake_clk.writes == w, "90 C: refused, nothing written");

    board(0);
    fake_out_clear();
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("step 2: gpc 1088.4 MHz") && fake_out_has("the clock kernel did not run"),
          "no compute channel: registers checked, the SMs not timed");
    board(0);
    fake_clk.coef_bad = 1;
    fake_out_clear();
    nv_cmd("clk 0 set 0x0f 2");
    CHECK(fake_out_has("clk: engine 0 reads 2176.8 MHz, planned 1088.4 MHz") && fake_out_has("back on the boot clocks"),
          "no channel: a PLL that reads back otherwise is caught by the register read-back");
    fake_clk.coef_bad = 0;
    fake_out_clear();
    nv_cmd("clk 0 set 0x0e");
    CHECK(fake_out_has("no clock step"), "no such P-state");
    fake_out_clear();
    nv_cmd("clk 0 set");
    CHECK(fake_out_has("usage"), "set without a P-state: usage");
}

int main(void) {
    test_tables();
    test_policy();
    test_set();
    test_faults();
    printf("nv reclock tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
