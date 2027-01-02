/*
 * test_ram.c — the GDDR5 memory reclock (nv_ramcfg.c, nv_ram.c, nv_ram_gddr5.c, nv_ram_cmd.c) on the
 * fake board.
 *
 * The PROM holds a VBIOS built here in the K80's shapes (rammap v0x11 with ramcfg subentries, timing
 * v0x20, BIT 'M' M0205/M0209 training tables, memory PLL limits, DCB GPIO with the memory-voltage and
 * 0x2e lines, a minimal perf table), our own values; the FB registers start at values measured on
 * a K80 test board (die 0 after devinit). That the ported sequence equals nouveau's op for op is checked
 * against nouveau's own ramgk104.c on the real VBIOS by tools/nvk80/ram_oracle.sh, not here (NVIDIA's
 * VBIOS never enters the repo).
 *
 *   make test-nvk80
 */

#include "fake_nv.h"
#include "fake_clk.h"
#include "fake_sm.h"
#include "../nv_ram.h"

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

#define RAMMAP 0x1200
#define TIMING 0x1800
#define M0205T 0x2000
#define M0209T 0x2200
#define STRAP  4          /* PSTRAPS 0xc0423492 [5:2]; no M0203/xlat: the index is the strap */

/* rammap entries: 0-540 MHz (timing 1), 1300-3500 MHz (timing 0); 8 ramcfg each (strap 4 used) */
static void rammap(void) {
    const uint8_t h[] = { 0x11, 0x18, 0x12, 0x0a, 8, 2 };   /* ver hdr len ssz snr cnt */
    memcpy(rom + RAMMAP, h, sizeof h);
    put32(RAMMAP + 0x10, 0x1100);   /* the init scripts' pointer list */
    rom[RAMMAP + 0x14] = 2;
    put32(0x1100, 0x1180);          /* script 0: DONE (skipped: devinit's mode) */
    put32(0x1104, 0x1190);          /* script 1: a ZM_REG into PFB, then DONE */
    rom[0x1180] = 0x7a; put32(0x1181, 0x10f4f4); put32(0x1185, 1); rom[0x1189] = 0x71;   /* must not run */
    rom[0x1190] = 0x7a; put32(0x1191, 0x10f4f0); put32(0x1195, 0x5a5a0001); rom[0x1199] = 0x71;
    for (int e = 0; e < 2; e++) {
        uint32_t d = RAMMAP + 0x18 + (uint32_t)e * (0x12 + 8 * 0x0a);
        put16(d + 0, e ? 1300 : 0);
        put16(d + 2, e ? 3500 : 540);
        rom[d + 0x08] = e ? 0x11 : 0x00;               /* 08_01, 08_10 */
        put32(d + 0x09, e ? 0x0005f050u : 0x00001005u);  /* 09_01ff, 0a_03fe ... */
        rom[d + 0x0d] = e ? 0x99 : 0x44;
        rom[d + 0x0e] = e ? 0x24 : 0x00;
        rom[d + 0x0f] = e ? 0x24 : 0x4f;
        rom[d + 0x11] = e ? 0x08 : 0x00;               /* 11_0c = 2 */
        uint32_t c = d + 0x12 + STRAP * 0x0a;
        rom[c + 0] = e ? 0 : 1;                        /* timing index */
        rom[c + 1] = e ? 0x05 : 0x20;                  /* 01_01, 01_04 / DLLoff */
        rom[c + 2] = e ? 0x10 : 0x00;                  /* 02_10; 02_04 alike (no transition going up) */
        rom[c + 3] = 0x50;                             /* 03_30 = 1, 03_c0 = 1 */
        rom[c + 4] = e ? 0x06 : 0x02;
        rom[c + 6] = e ? 0x3a : 0x00;
        rom[c + 7] = 0x00;
        rom[c + 8] = e ? 0x10 : 0x00;                  /* 08_10 */
        rom[c + 9] = 1;
    }
}

static void timing(void) {
    const uint8_t h[] = { 0x20, 6, 0x33, 0, 0, 2 };
    memcpy(rom + TIMING, h, sizeof h);
    for (int t = 0; t < 2; t++) {
        uint32_t d = TIMING + 6 + (uint32_t)t * 0x33;
        /* timing[1]: WL 3, CL 15 (t0) / WL 2, CL 7; timing[2]: WR 16 / 8 */
        const uint32_t v[11] = { 0x1654983c, t ? 0x41164107u : 0x4116418fu, t ? 0x8c080a00u : 0x8c100a00u,
                                 0x220037f1, 0x43638019, 0xa6f270e3, 0x0000860f, 0x0034bc00, 0x0d073400, 7,
                                 0x0d0a44d4 };
        for (int i = 0; i < 11; i++) put32(d + 4u * (uint32_t)i, v[i] + (uint32_t)t);
        rom[d + 0x2e] = 0x52;
        rom[d + 0x2f] = 0x01;
        put16(d + 0x2c, 0x0fc2);
        rom[d + 0x30] = 0x12;
        put16(d + 0x31, 0x2a1b);
    }
}

/* M0205: types 0,1,4,6,7,8,9 (what train_init_0 needs), each -> an M0209 entry; type 4 remapped */
static void training(void) {
    static const uint8_t types[7] = { 0x00, 0x01, 0x04, 0x06, 0x07, 0x08, 0x09 };
    const uint8_t h5[] = { 0x10, 7, 1, 1, 8, 7 };   /* ver hdr len ssz snr cnt */
    memcpy(rom + M0205T, h5, sizeof h5);
    for (int i = 0; i < 7; i++) {
        uint32_t e = M0205T + 7 + (uint32_t)i * (1 + 8);
        rom[e] = types[i];
        rom[e + 1 + STRAP] = (uint8_t)i;   /* this strap's M0209 entry */
    }
    const uint8_t h9[] = { 0x10, 5, 4, 64, 8 };     /* ver hdr len ssz cnt */
    memcpy(rom + M0209T, h9, sizeof h9);
    for (int i = 0; i < 8; i++) {
        uint32_t e = M0209T + 5 + (uint32_t)i * (4 + 64);
        rom[e] = i == 3 || i == 5 ? 4 : 8;      /* bits: types 6 and 8 in nibbles */
        rom[e + 1] = 64;                        /* modulo */
        rom[e + 2] = i == 2 ? 2 : 1;            /* type 4 (entry 2): values remapped through entry 7 */
        rom[e + 3] = 7;
        for (int k = 0; k < 64; k++) rom[e + 4 + k] = (uint8_t)(i == 7 ? 255 - k : i * 16 + k % 16);
    }
}

static void pll(int i, uint32_t reg, uint16_t ref, uint32_t lim, uint16_t vmin, uint16_t vmax, uint16_t imin,
                uint16_t imax) {
    uint32_t e = 0x900 + 5 + 16u * (uint32_t)i;
    rom[e] = 0x04;
    put16(e + 1, lim);
    put32(e + 3, reg);
    put16(e + 9, ref);
    put16(lim, vmin); put16(lim + 2, vmax); put16(lim + 4, imin); put16(lim + 6, imax);
    rom[lim + 8] = 1; rom[lim + 9] = 255; rom[lim + 10] = 8; rom[lim + 11] = 255; rom[lim + 12] = 1; rom[lim + 13] = 63;
}

static void make_rom(void) {
    memset(rom, 0, sizeof(rom));
    put16(0, 0xAA55); put16(0x18, 0x40); put32(0x40, 0x52494350u); put16(0x44, 0x10de); put16(0x46, 0x102d);
    put16(0x4A, 0x18); put16(0x50, 0x40); rom[0x55] = 0x80;
    const uint8_t bit[] = { 0xFF, 0xB8, 'B', 'I', 'T', 0, 0x00, 0x01, 12, 6, 5, 0 };
    memcpy(rom + 0x100, bit, sizeof bit);
    const uint8_t ent[] = { 'i', 2, 5, 0, 0x80, 0x01, 'P', 2, 0x68, 0, 0x00, 0x03, 'C', 1, 16, 0, 0x80, 0x03,
                            'I', 1, 18, 0, 0xa0, 0x01, 'M', 2, 0x0d, 0, 0x40, 0x03 };
    memcpy(rom + 0x10C, ent, sizeof ent);
    put32(0x180, 0x80211f00u); rom[0x184] = 0x01;
    put16(0x1a0, 0x0200); put16(0x0200, 0x1000); rom[0x1000] = 0x71;
    put32(0x300 + 0x00, 0x400);    /* perf: one P-state, so the reclock's tables load */
    put32(0x300 + 0x04, RAMMAP);
    put32(0x300 + 0x08, TIMING);
    const uint8_t ph[] = { 0x40, 6, 26, 4, 9, 1 };
    memcpy(rom + 0x400, ph, sizeof ph);
    rom[0x406] = 0x07; rom[0x408] = 9;
    put16(0x406 + 26 + 3 * 4, 2505);   /* its memory domain: 2505 MHz */
    put32(0x340 + 0x05, M0205T);   /* BIT 'M' v2 */
    put32(0x340 + 0x09, M0209T);
    put16(0x380 + 8, 0x900);
    const uint8_t lh[] = { 0x40, 5, 16, 2 };
    memcpy(rom + 0x900, lh, sizeof lh);
    pll(0, 0x132000, 200, 0x980, 2000, 4000, 100, 250);
    pll(1, 0x132020, 27, 0x990, 600, 1200, 25, 75);
    put16(0x36, 0xa00);   /* DCB -> GPIO: memory voltage (0x18) on line 7, 0x2e on line 10 */
    rom[0xa00] = 0x40; rom[0xa01] = 27; rom[0xa03] = 8;
    put16(0xa00 + 0x0a, 0xa80);
    rom[0xa80] = 0x41; rom[0xa81] = 6; rom[0xa82] = 2; rom[0xa83] = 5;
    put32(0xa86, 7u | 0x18u << 8); rom[0xa8a] = 0x4f;
    put32(0xa8b, 10u | 0x2eu << 8); rom[0xa8f] = 0x1f;
    rammap();
    timing();
    training();
}

/* the test board's die 0 FB registers after devinit (gpu rd over 0x10f000.., 0x132000.., 0x1373e0..) */
static const uint32_t g_fb[][2] = {
    { 0x10f300, 0x00000135 }, { 0x10f304, 0x00100000 }, { 0x10f330, 0x00100070 }, { 0x10f334, 0x0020001b },
    { 0x10f338, 0x00300123 }, { 0x10f33c, 0x0040077f }, { 0x10f340, 0x00500005 }, { 0x10f344, 0x00600008 },
    { 0x10f348, 0x00700188 }, { 0x10f34c, 0x00f00000 }, { 0x10f354, 0x00800000 }, { 0x10f978, 0x88fa3e09 },
    { 0x10f200, 0x03cf9800 }, { 0x10f210, 0x80007878 }, { 0x10f808, 0x7aa00050 }, { 0x10f824, 0x0080ffe7 },
    { 0x10f830, 0x00275011 }, { 0x10f800, 0x00000004 }, { 0x10f82c, 0x00150000 }, { 0x10f670, 0x04081306 },
    { 0x10f694, 0x06090609 }, { 0x10f60c, 0xfd002050 }, { 0x10f604, 0x70000201 }, { 0x10f610, 0x50055e77 },
    { 0x10f614, 0x50055e77 }, { 0x100770, 0x938d0006 }, { 0x100778, 0x00000555 }, { 0x100750, 0x04000001 },
    { 0x10f250, 0x000000a2 }, { 0x10f24c, 0x0f053df0 }, { 0x10f224, 0x0b020a0e }, { 0x10fec4, 0x00140a05 },
    { 0x10fec8, 0x00000003 }, { 0x10f294, 0x2c31028b }, { 0x1373ec, 0x00010000 }, { 0x1373f0, 0x00000001 },
    { 0x1373f4, 0x00000011 }, { 0x132000, 0x18010000 }, { 0x132004, 0x00010801 }, { 0x132020, 0x20030001 },
    { 0x132024, 0x00032301 }, { 0x132028, 0xf0000000 }, { 0x132030, 0x10001007 }, { 0x132034, 0x0a3e1000 },
    { 0x137320, 0x00000000 }, { 0x137330, 0x81100034 }, { 0x10f910, 0x08020000 }, { 0x10f914, 0x08020000 },
    { 0x00d62c, 0x00004007 }, { 0x00d638, 0x0000700a }, { 0x10f468, 0x00001005 }, { 0x10f440, 0x22f84f10 },
    { 0x022438, 6 }, { 0x022554, 0 },
};

static void board(int compute, uint32_t nuts_part) {
    make_rom();
    fake_k80_board();
    if (compute) {
        fake_fifo_init();
        fake_gr_init(5);
        fake.fifo = 1;
    }
    fake.vram_mb = FAKE_VRAM_MB;
    fake.die[0].prom = rom;
    fake.die[0].prom_size = sizeof(rom);
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    fake_set_reg(0, 0x100800, 6);
    fake_clk_init();
    for (unsigned i = 0; i < sizeof g_fb / sizeof g_fb[0]; i++) fake_set_reg(0, g_fb[i][0], g_fb[i][1]);
    for (uint32_t p = 0; p < 6; p++) {
        fake_set_reg(0, 0x110204 + p * 0x1000, p == nuts_part ? 0x0266b000u : 0x0266a000u);
        fake_set_reg(0, 0x11020c + p * 0x1000, 10);   /* 60 MiB of fake VRAM */
        fake_set_reg(0, 0x110330 + p * 0x1000, 0x24);
    }
    nv_scan();
    nv_reclock_forget(0);
    nv_grctx_of(&g_nv.gpu[0])->ready = 0;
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
static nv_ram R;

static void vbios(void) {
    make_rom();
    nv_rom r;
    r.source = "test";
    nv_rom_parse(rom, sizeof rom, &r);
    nv_vbios_set(&vb, rom, sizeof rom, r.img[0].size, 0, r.bit_off);
}

static void test_tables(void) {
    vbios();
    nv_ramcfg c;
    CHECK(nv_ramcfg_read(&vb, 0, STRAP, &c) == 0 && c.rammap_min == 0 && c.rammap_max == 540 && c.ramcfg_timing == 1 &&
          c.ramcfg_DLLoff == 1 && c.ramcfg_11_02_04 == 0 && c.timing_ver == 0x20, "entry 0: 0-540 MHz, DLL off, timing 1");
    CHECK(nv_ramcfg_read(&vb, 1, STRAP, &c) == 0 && c.rammap_min == 1300 && c.rammap_11_08_01 && c.rammap_11_08_10 &&
          c.rammap_11_11_0c == 2 && c.rammap_11_09_01ff == 0x050 && c.rammap_11_0a_03fe == 0xf8 &&
          c.ramcfg_11_01_01 && c.ramcfg_11_01_04 && c.ramcfg_11_02_10 && c.ramcfg_11_03_30 == 1 && c.ramcfg_11_03_c0 == 1 &&
          c.ramcfg_11_04 == 6 && c.ramcfg_11_06 == 0x3a && c.ramcfg_11_08_10 && c.ramcfg_11_09 == 1,
          "entry 1: the rammap and ramcfg fields where nouveau reads them");
    CHECK(c.timing[1] == 0x4116418fu && c.timing[10] == 0x0d0a44d4 && c.timing_20_2e_c0 == 1 && c.timing_20_2e_30 == 1 &&
          c.timing_20_2e_03 == 2 && c.timing_20_2f_03 == 1 && c.timing_20_2c_003f == 2 && c.timing_20_2c_1fc0 == 0x3f &&
          c.timing_20_30_07 == 2 && c.timing_20_30_f8 == 2 && c.timing_20_31_0007 == 3 && c.timing_20_31_0078 == 3 &&
          c.timing_20_31_0780 == 4 && c.timing_20_31_0800 == 1 && c.timing_20_31_7000 == 2 && c.timing_20_31_8000 == 0,
          "timing 0: the eleven words and the packed fields");
    CHECK(nv_ramcfg_read(&vb, 2, STRAP, &c) == -1 && nv_ramcfg_read(&vb, 0, 8, &c) == -1, "past the entries, the straps");
    rom[RAMMAP + 2] = 0x11;   /* an entry shorter than the gk104 path reads */
    CHECK(nv_ramcfg_read(&vb, 0, STRAP, &c) == -2, "rammap hdr < 0x12: refused");
    make_rom();
    rom[TIMING + 2] = 0x32;
    CHECK(nv_ramcfg_read(&vb, 0, STRAP, &c) == -2, "timing hdr < 0x33: refused");
    make_rom();
    uint32_t first = 0;
    CHECK(nv_rammap_scripts(&vb, &first) == 2 && nv_rammap_script(&vb, first, 1) == 0x1190, "two init scripts");
    static nv_ram_train t;
    CHECK(nv_ram_train_read(&vb, STRAP, &t) == 0 && t.mask == 0x03d3, "training types 0,1,4,6,7,8,9");
    CHECK(t.type00[3] == 3 && t.type09[0x41] == 6 * 16 + 1 && t.type01[0x10] == 16, "values, repeating every 64");
    CHECK(t.type04[5] == 255 - (2 * 16 + 5), "type 4 remapped through entry 7");
    CHECK(t.type06[0] == 0 && t.type06[1] == 3 && t.type06[2] == 1 && t.type08[3] == 5, "4-bit fields: nibbles, low first");
    rom[M0209T + 5 + 2 * 68 + 2] = 3;
    CHECK(nv_ram_train_read(&vb, STRAP, &t) == -1, "an M0209 form nouveau does not know: refused");
}

static uint32_t reg(uint32_t off) { return fake_get_reg(0, off); }

static int find_wr(const nv_ram *r, uint32_t a, uint32_t v) {
    for (int i = 0; i < r->nops; i++)
        if (r->ops[i].op == NV_MX_WR && r->ops[i].a == a && (v == 0xffffffffu || r->ops[i].b == v)) return i;
    return -1;
}

static void test_plan(void) {
    board(0, 99);
    vbios();
    const char *why = "";
    CHECK(nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why) == 0 && R.parts == 6 && R.pnuts == 0 && R.ncfg == 2 &&
          R.have_mv && R.have_2e && R.gpio_mv == 0x00d62c && R.func_mv[0] == 0x2000 && R.func_mv[1] == 0x3000,
          "ctor: 6 partitions alike, two configs, the GPIO lines");
    CHECK(nv_ram_calc(&R, 324000, 2505000) == 0 && R.next == &R.target && R.mode == 2 && R.from == 1,
          "324 -> 2505 MHz: one script, mempll mode, from the refpll");
    int en = -1, lv = -1;
    for (int i = 0; i < R.nops; i++) {
        if (R.ops[i].op == NV_MX_ENTER && en < 0) en = i;
        if (R.ops[i].op == NV_MX_LEAVE) lv = i;
    }
    CHECK(en == 0 && lv > en && R.ops[R.nops - 1].op == NV_MX_WR && R.ops[R.nops - 1].a == 0x10f200,
          "enter first; after the leave only 0x10f200 (rammap 08_01)");
    CHECK(R.N1 == 0x28 && R.P1 == 7 && R.M1 == 1 && R.N2 == 16 && R.M2 == 1 && R.P2 == 0 && R.fN1 == 0x02e3,
          "hi-clock PLLs: refpll N 40 P 7 fN 0x2e3 (P2 stored less one), mempll N 16 (the die: 2504.9 MHz)");
    CHECK(find_wr(&R, 0x132024, 0x00072801) >= 0 && find_wr(&R, 0x132004, 0x00001001) >= 0 &&
          find_wr(&R, 0x132034, 0x0a3e02e3) >= 0, "the PLL coefficient writes (as on the die)");
    int t0 = find_wr(&R, 0x10f290, 0x1654983c), t10 = find_wr(&R, 0x10f248, 0x0d0a44d4);
    CHECK(t0 >= 0 && t10 >= 0 && t10 < t0, "timing[10] then timing[0] into PFB");
    /* nvkm_gddr5_calc on entry 1 / timing 0: WL 3, CL 15 -> 10, WR 16 -> 12 */
    CHECK(find_wr(&R, 0x10f300, (0x135u & ~0xf7fu) | (12u << 8) | (10u << 3) | 3u) >= 0, "MR0: WR, CL, WL");
    int w = 0;
    for (int i = 0; i < R.nops; i++) w += R.ops[i].op == NV_MX_WAIT && (R.ops[i].a & 0xfff) == 0x974;
    CHECK(w == 12, "training waits: 6 partitions, twice");
    int mv = find_wr(&R, 0x00d62c, 0xffffffffu), plla = find_wr(&R, 0x132020, 0xffffffffu);
    CHECK(mv >= 0 && plla >= 0 && mv < plla, "memory voltage GPIO before the PLLs");
    CHECK(reg(0x132004) == 0x00010801, "a plan writes nothing");
    nv_ram_tidy(&R);
    int far = 0;
    for (uint32_t khz = 1300000; khz <= 3500000; khz += 10000) {   /* the hi-clock PLLs land within 0.1 % */
        if (nv_ram_calc(&R, 324000, khz) != 0) { far++; nv_ram_tidy(&R); continue; }
        int64_t ref = ((int64_t)27000 * R.N1 + (((uint16_t)(R.fN1 + 4096) * (int64_t)27000) >> 13)) / R.P1;
        int64_t out = ref * R.N2, d = out > khz ? out - khz : khz - out;
        far += d > khz / 1000;
        nv_ram_tidy(&R);
    }
    CHECK(far == 0, "1300..3500 MHz in 10 MHz steps: every plan's PLLs within 0.1 % (both fN signs)");

    board(0, 99);
    fake_set_reg(0, 0x022554, 0x4);   /* partition 2 disabled */
    CHECK(nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why) == 0 && nv_ram_calc(&R, 324000, 2505000) == 0, "pmask 0x4");
    w = 0;
    int w2 = 0, w3 = 0;
    for (int i = 0; i < R.nops; i++) {
        w += R.ops[i].op == NV_MX_WAIT && (R.ops[i].a & 0xfff) == 0x974;
        w2 += R.ops[i].op == NV_MX_WAIT && R.ops[i].a == 0x112974;
        w3 += R.ops[i].op == NV_MX_WAIT && R.ops[i].a == 0x113974;
    }
    CHECK(w == 10 && w2 == 0 && w3 == 2, "no wait on the disabled partition; the ones after it still waited on");
    nv_ram_tidy(&R);

    board(0, 3);
    CHECK(nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why) == 0 && R.pnuts == 0x8, "partition 3 configured apart: nuts");
    CHECK(nv_ram_calc(&R, 324000, 2505000) == 0 && find_wr(&R, 0x113330, 0xffffffffu) >= 0 &&
          find_wr(&R, 0x112330, 0xffffffffu) < 0, "its MR1 gets its own write, the others the broadcast");
    nv_ram_tidy(&R);

    /* down: 2505 -> 324 on the post-switch registers takes a transition step first (as nouveau) */
    board(0, 99);
    CHECK(nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why) == 0 && nv_ram_calc(&R, 324000, 2505000) == 0, "up again");
    for (int i = 0; i < R.nops; i++) if (R.ops[i].op == NV_MX_WR) fake_set_reg(0, R.ops[i].a, R.ops[i].b);
    nv_ram_tidy(&R);
    CHECK(nv_ram_calc(&R, 2505000, 324000) == 0 && R.next == &R.xition && R.mode == 1 && R.from == 2,
          "down: a transition step first, refpll mode");
    int to;
    CHECK(nv_ram_prog(&R, 0, &to) == 1 && nv_ram_calc(&R, 2505000, 324000) == 0 && R.next == &R.target,
          "then the target");
    nv_ram_tidy(&R);
    CHECK(nv_ram_calc(&R, 324000, 5000000) == -1, "no config for 5 GHz");
    nv_ram_tidy(&R);
}

static void test_exec(void) {
    board(0, 99);
    const char *why = "";
    nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why);
    nv_ram_calc(&R, 324000, 2505000);
    int to = -1;
    CHECK(nv_ram_exec(&R, &to) == 0 && to == 0, "the script runs, every wait met");
    CHECK(fake_clk.pauses == 1 && !(fake_clk.pmu_out & 4), "the FB paused once and released");
    CHECK(fake_clk.touched_1620 == 0, "ENTER does not cut host access (0x1620/0x26f0 cut BAR0 on the die)");
    CHECK(reg(0x132004) == 0x00001001 && (reg(0x1373f4) & 3) == 2, "the mempll programmed and selected");
    nv_clocks c;
    nv_clk_read(&g_nv.gpu[0], 27000, &c);
    CHECK(c.mem > 2500000 && c.mem < 2510000, "the memory clock decodes to ~2505 MHz");
    nv_ram_tidy(&R);

    board(0, 99);
    nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why);
    nv_ram_calc(&R, 324000, 2505000);
    R.ops[5].a = 0x101000;   /* a write the policy refuses (the straps), in the middle */
    int w0 = fake.phys_writes;
    CHECK(nv_ram_exec(&R, &to) == -1 && fake.phys_writes == w0 && fake_clk.pauses == 0,
          "a refused write anywhere: nothing runs, the FB never paused");
    nv_ram_tidy(&R);

    board(0, 99);
    fake_clk.train_stuck = 1;
    fake_clk.mem_nolock = 1;
    nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why);
    nv_ram_calc(&R, 324000, 2505000);
    CHECK(nv_ram_exec(&R, &to) == 1 && to == 2 + 2 && !(fake_clk.pmu_out & 4),
          "waits that never meet: counted (2 PLL locks, partition 0 twice), the script still leaves");
    nv_ram_tidy(&R);

    board(0, 99);
    nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why);
    nv_ram_calc(&R, 324000, 2505000);
    nv_ram_stop_at = 1;
    CHECK(nv_ram_exec(&R, &to) == 0 && fake_clk.pauses == 1 && !(fake_clk.pmu_out & 4) && reg(0x132004) == 0x00010801,
          "stop 1: only the enter and the leave");
    nv_ram_stop_at = 0;
    nv_ram_tidy(&R);
}

static void test_cmd(void) {
    board(1, 99);
    fake_out_clear();
    nv_cmd("ram 0");
    CHECK(fake_out_has("partitions 6") && fake_out_has("rammap 1: 1300-3500 MHz, timing 0") &&
          fake_out_has("memory now 324.0 MHz") && fake_out_has("init not run"), "gpu ram: configs and the clock");
    fake_out_clear();
    nv_cmd("ram 0 set 2505000");
    CHECK(fake_out_has("run gpu ram N init first") && reg(0x132004) == 0x00010801, "set before init: refused");
    fake_out_clear();
    nv_cmd("ram 0 init");
    CHECK(reg(0x10f4f4) == 0, "init: devinit's own mode's script not run again");
    CHECK(fake_out_has("link-training patterns loaded") && reg(0x10f4f0) == 0x5a5a0001 && reg(0x10f65c) == 0 &&
          reg(0x10ecc0) == 0xffffffffu, "init: script 1 ran (0 skipped: devinit's mode), mode restored, 0x10ecc0");
    CHECK(reg(0x10f968) == 0xff && reg(0x10f900) == 255 - (2 * 16 + 15), "init: the training patterns, type 4 last");
    fake_out_clear();
    nv_cmd("ram 0 pause");
    CHECK(fake_out_has("the host can pause the FB"), "pause");
    fake_out_clear();
    nv_cmd("ram 0 plan 2505000");
    CHECK(fake_out_has("script 1: 114 ops") || fake_out_has("ops, mode 2 from 1"), "plan: printed");
    CHECK(reg(0x132004) == 0x00010801, "plan: nothing written");
    fake_out_clear();
    nv_cmd("ram 0 set 2505000");
    CHECK(fake_out_has("waits timed out 0") && fake_out_has("memory now 2504.9 MHz") &&
          fake_out_has("VRAM kept: 256 of 256") && fake_out_has("4096 of 4096 words") && fake_out_has("a kernel ran") &&
          fake_out_has("ram: done"), "set: run, then the PLLs, VRAM kept and written, a kernel");
    CHECK(reg(0x10f468) == 0x000f8050, "prog_0: the 1300-3500 MHz entry's rammap fields that differ (0a_03fe, 09_01ff)");
    nv_ram_forget(0);   /* a reload with the memory at 2505 */
    fake_set_reg(0, 0x10f4f4, 0);
    fake_out_clear();
    nv_cmd("ram 0 init");
    CHECK(fake_out_has("on the mempll already") && reg(0x10f4f4) == 0 && reg(0x10f4f0) == 0x5a5a0001,
          "init after a reload at 2505 MHz: not again (no script runs under the switched memory)");
    fake_out_clear();
    fake_clk.train_stuck = 1;
    nv_cmd("ram 0 set 324000");
    CHECK(fake_out_has("waits timed out") && fake_out_has("ram: done, but a wait timed out"),
          "a stuck training: reported");
    fake_clk.train_stuck = 0;
    fake_out_clear();
    nv_cmd("ram 0 set 5000000");
    CHECK(fake_out_has("plan|set KHZ"), "out of range: the usage line");
    fake_out_clear();
    nv_cmd("ram 0 set 2505000 stop 0");
    CHECK(fake_out_has("stop K"), "stop 0: usage");
}

static void set_fault(int which, const char *want, const char *what) {
    board(1, 99);
    nv_cmd("ram 0 init");
    if (which == 0) fake_clk.vram_forget = 1;
    if (which == 1) {
        fake.flip_addr = (60ull << 20) - 0x100000u + 8;   /* a word in the top MB gpu ram writes */
        fake.flip_mask = 0x100;
    }
    if (which == 2) fake_clk.mem_coef_drop = 1;
    fake_out_clear();
    nv_cmd("ram 0 set 2505000");
    CHECK(fake_out_has(want) && fake_out_has("ram: FAILED: back to 324.0 MHz"), what);
    fake_clk.vram_forget = fake_clk.mem_coef_drop = 0;
    fake.flip_addr = 0;
}

static void test_reclock_all(void) {
    board(1, 99);
    fake_out_clear();
    nv_cmd("reclock 0");
    CHECK(fake_out_has("ram: done") && fake_out_has("memory now 2504.9 MHz") && fake_out_has("no clock step"),
          "reclock: init, memory to the P-state's 2505 MHz, then its core (refused here: no voltage tables)");
    fake_out_clear();
    nv_cmd("reclock 0");
    CHECK(!fake_out_has("ram: done"), "again: the memory is there already, not switched twice");
}

static void test_faults(void) {
    set_fault(0, "VRAM kept: 255 of 256", "VRAM changed by the switch: back to the clock before");
    set_fault(1, "4095 of 4096 words", "a VRAM word that does not hold at the new clock: back");
    set_fault(2, "NOT the clock asked for", "a PLL write that did not take: back");
}

int main(void) {
    test_tables();
    test_plan();
    test_exec();
    test_cmd();
    test_faults();
    test_reclock_all();
    printf("nv ram tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
