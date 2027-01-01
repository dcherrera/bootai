/*
 * test_devinit.c — `gpu devinit` (nv_devinit.c) and `gpu vram` (nv_vram.c) on the fake board. devinit: the die's PROM holds a VBIOS with
 * BIT 'I' and a script; the writes land, the die's PCI identity and PROM are refused, POSTed once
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

static uint8_t rom[0x8000];

static void put16(uint8_t *p, uint32_t o, uint32_t v) { p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t o, uint32_t v) { put16(p, o, v); put16(p, o + 2, v >> 16); }

/* One x86 image (32 KB, last) with BIT 'i' + 'I', a script table of one script at 0x1000. */
static uint32_t make_rom(void) {
    memset(rom, 0, sizeof(rom));
    put16(rom, 0, 0xAA55);
    put16(rom, 0x18, 0x40);
    put32(rom, 0x40, 0x52494350u);
    put16(rom, 0x44, 0x10de);
    put16(rom, 0x46, 0x102d);
    put16(rom, 0x4A, 0x18);
    put16(rom, 0x50, 0x40);            /* 32 KB */
    rom[0x55] = 0x80;                  /* last */
    const uint8_t bit[] = { 0xFF, 0xB8, 'B', 'I', 'T', 0, 0x00, 0x01, 12, 6, 2, 0 };
    memcpy(rom + 0x100, bit, sizeof(bit));
    const uint8_t ent[] = { 'i', 2, 5, 0, 0x80, 0x01, 'I', 1, 18, 0, 0xa0, 0x01 };
    memcpy(rom + 0x10C, ent, sizeof(ent));
    put32(rom, 0x180, 0x80211f00u);
    rom[0x184] = 0x01;
    put16(rom, 0x1a0, 0x0200);         /* 'I': script table */
    put16(rom, 0x0200, 0x1000);
    return 0x1000;
}

static uint32_t sp;
static void b(uint32_t v) { rom[sp++] = (uint8_t)v; }
static void d(uint32_t v) { put32(rom, sp, v); sp += 4; }

static void board(void) {
    fake_k80_board();
    fake.die[0].prom = rom;
    fake.die[0].prom_size = sizeof(rom);
    nv_scan();
}

static uint32_t die_reg(uint32_t off) {
    const fake_die *x = &fake.die[0];
    for (int i = 0; i < x->nregs; i++) if (x->reg_off[i] == off) return x->reg_val[i];
    return 0;
}

static void test_policy(void) {
    CHECK(nv_devinit_wr_ok(0x10f000) && nv_devinit_wr_ok(0x137000) && nv_devinit_wr_ok(0x088610),
          "PFB, clocks, the PCIe caps in the mirror allowed");
    CHECK(!nv_devinit_wr_ok(0x088004) && !nv_devinit_wr_ok(0x088010) && !nv_devinit_wr_ok(0x088024) &&
          !nv_devinit_wr_ok(0x088030), "command, BARs, ROM BAR refused");
    CHECK(nv_devinit_wr_ok(0x088028), "subsystem id (past BAR5) allowed");
    CHECK(!nv_devinit_wr_ok(NV_PROM) && !nv_devinit_wr_ok(NV_PROM + 0xffffc), "PROM refused");
    CHECK(!nv_devinit_wr_ok(0x01000000) && !nv_devinit_wr_ok(0x10f002), "outside BAR0, unaligned refused");
}

static void test_run(void) {
    sp = make_rom();
    b(0x7a); d(0x10f000); d(0x1234);                 /* ZM_REG into PFB */
    b(0x7a); d(0x088010); d(0xdead0000);             /* would move BAR0 (the mirror) */
    b(0x6e); d(0x02240c); d(0xfffffffd); d(0x2);     /* POSTed bit */
    b(0x56); b(0x00); b(0x01);                       /* CONDITION_TIME, no condition table: waits 2 s */
    b(0x71);
    board();
    uint32_t bar0 = fake_find(3, 0, 0)->cfg[4];

    fake_out_clear();
    nv_cmd("devinit 0 parse");
    CHECK(fake_out_has("result ok: steps 5") && fake_out_has("POSTed no"), "parse walks the script");
    CHECK(die_reg(0x10f000) == 0, "parse writes nothing");

    fake_out_clear();
    fake.stalled_us = 0;
    nv_cmd("devinit 0 run");
    CHECK(fake_out_has("VBIOS 80.21.1f.00.01"), "the die's own VBIOS, from its PROM");
    CHECK(die_reg(0x10f000) == 0x1234, "a script write reaches the die");
    CHECK(fake_find(3, 0, 0)->cfg[4] == bar0 && die_reg(0x088010) == 0, "BAR0 in the mirror untouched");
    CHECK(fake_out_has("(refused 1, first 0x088010)"), "the refusal is reported");
    CHECK(fake.stalled_us == 50u * 20000u, "retry 1: 50 polls of 20 ms, real time (nv_stall_us)");
    CHECK(fake_out_has("POSTed yes"), "POSTed after the run");

    fake_out_clear();
    int w = fake.phys_writes;
    nv_cmd("devinit 0 run");
    CHECK(fake_out_has("already POSTed") && fake.phys_writes == w, "a second run is refused");

    fake_out_clear();
    nv_cmd("devinit 0 run trace");
    CHECK(fake_out_has("already POSTed"), "run trace parses as run");
    fake_out_clear();
    nv_cmd("devinit 0 go");
    CHECK(fake_out_has("usage"), "unknown word: usage");
}

static void test_trace(void) {
    sp = make_rom();
    b(0x7a); d(0x10f004); d(0x5);
    b(0x71);
    board();
    fake_out_clear();
    nv_cmd("devinit 0 run trace");
    CHECK(fake_out_has("0x1000 [x] ZM_REG") && fake_out_has("wr R[0x10f004] 0x00000005"), "trace lines");
}

static void test_no_table(void) {
    make_rom();
    rom[0x112] = 'X';                  /* no 'I' entry */
    board();
    fake_out_clear();
    int w = fake.phys_writes;
    nv_cmd("devinit 0 run");
    CHECK(fake_out_has("no BIT 'I' init table") && fake.phys_writes == w, "no init table: nothing runs");
    fake_k80_unassigned();
    nv_scan();
    fake_out_clear();
    nv_cmd("devinit 0 run");
    CHECK(fake_out_has("gpu map first"), "no BAR0: says so");
}

/* VRAM (nv_vram.c): 4 MiB on two FBPs behind PRAMIN */
static void vram_board(void) {
    make_rom();
    board();
    fake.vram_mb = 4;
    fake_set_reg(0, 0x022438, 3);            /* 3 FBPs, FBP 1 disabled */
    fake_set_reg(0, 0x022554, 2);
    fake_set_reg(0, 0x11020c, 2);
    fake_set_reg(0, 0x11120c, 7);            /* disabled: not counted */
    fake_set_reg(0, 0x11220c, 2);
    fake_set_reg(0, 0x001700, 0x1234);
}

static void test_vram(void) {
    vram_board();
    uint32_t fbp[NV_MAX_FBP];
    int n;
    CHECK(nv_vram_mb(&g_nv.gpu[0], fbp, &n) == 4 && n == 3 && fbp[1] == 0, "size: enabled FBPs only");
    CHECK(!nv_wr_allowed(0x6ffffc) && nv_wr_allowed(0x700000) && nv_wr_allowed(0x7ffffc) &&
          !nv_wr_allowed(0x800000) && nv_wr_allowed(0x001700), "PRAMIN window and 0x1700 allowed, no more");

    nv_vram_result r;
    CHECK(nv_vram_test(&g_nv.gpu[0], 2, &r) == 0 && r.errors == 0 && r.mb == 4 && r.dense_mb == 2,
          "good VRAM passes");
    CHECK(die_reg(0x001700) == 0x1234, "the window is put back");
    fake_out_clear();
    nv_cmd("vram 0 test 1");
    CHECK(fake_out_has("VRAM 4 MiB: FBP0 2 FBP1 0 FBP2 2") && fake_out_has("VRAM OK"), "gpu vram test reports");

    vram_board();
    fake.flip_addr = 0x300010;               /* in MB 3's sparse block */
    fake.flip_mask = 0x00000100;
    CHECK(nv_vram_test(&g_nv.gpu[0], 1, &r) == -2 && r.errors == 1 && r.bad_addr[0] == 0x300010 &&
          (r.bad_want[0] ^ r.bad_got[0]) == 0x100, "one flipped bit: found, where, which");

    vram_board();
    fake.flip_addr = 0x0a0000;               /* only the dense pass reaches it */
    fake.flip_mask = 1;
    CHECK(nv_vram_test(&g_nv.gpu[0], 1, &r) == -2 && r.errors == 2 && r.bad_addr[0] == 0x0a0000,
          "dense pass: pattern and inverse both catch it");

    vram_board();
    fake.vram_alias = 2u << 20;              /* the top 2 MB are the bottom 2 again */
    CHECK(nv_vram_test(&g_nv.gpu[0], 0, &r) == -2 && r.errors >= 1024 && r.bad_addr[0] == 0,
          "aliasing: the low MBs read what the high ones wrote");
    fake_out_clear();
    nv_cmd("vram 0 test 0");
    CHECK(fake_out_has("VRAM FAILED") && fake_out_has("BAD at 0x0000000000"), "failure printed");

    vram_board();
    fake_set_reg(0, 0x022438, 0);
    fake_out_clear();
    nv_cmd("vram 0 test");
    CHECK(fake_out_has("none: run gpu devinit first") && !fake_out_has("sparse"), "no VRAM: no test");
}

int main(void) {
    test_policy();
    test_run();
    test_trace();
    test_no_table();
    test_vram();
    printf("nv devinit tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
