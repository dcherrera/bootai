/*
 * test_nv.c — host tests for the nv/ GPU probe core against fake_nv
 *
 *   make test-nv
 */

#include "fake_nv.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

/* ---- scan ---- */

static void test_scan(void) {
    fake_k80_board();
    nv_scan();
    CHECK(g_nv.n == 11, "11 functions found");
    CHECK(g_nv.ngpu == 2, "both dies found, the NIC is not a GPU");
    nv_gpu *g0 = &g_nv.gpu[0], *g1 = &g_nv.gpu[1];
    CHECK(g_nv.d[g0->dev].bus == 3 && g_nv.d[g1->dev].bus == 4, "dies on buses 3 and 4");
    CHECK(g0->npath == 3, "three bridges above die 0");
    CHECK(g_nv.d[g0->path[0]].dev == 0x1c && g_nv.d[g0->path[1]].bus == 1 && g_nv.d[g0->path[2]].dev == 8,
          "path root port -> PLX up -> PLX down 02:08.0");
    CHECK(g_nv.d[g1->path[2]].dev == 0x10, "die 1 under 02:10.0");

    const nv_pcidev *rp = &g_nv.d[g0->path[0]];
    CHECK(rp->mem_base == 0xF0000000u && rp->mem_limit == 0xF1FFFFFFu, "root port mem window");
    CHECK(rp->pf_base == 0xE0000000u && rp->pf_limit == 0xE3FFFFFFu, "root port pref window");
    CHECK(rp->sec == 1 && rp->sub == 4, "root port buses");

    CHECK(g0->bar[0].valid && !g0->bar[0].is_64 && g0->bar[0].base == 0xF0000000u, "BAR0 mem32");
    CHECK(g0->bar[1].valid && g0->bar[1].is_64 && g0->bar[1].prefetch && g0->bar[1].base == 0, "BAR1 mem64 pref unassigned");
    CHECK(!g0->bar[2].valid, "BAR2 is BAR1's upper half");
    CHECK(g0->bar[3].is_64 && g0->bar[3].base == 0xE0000000u && !g0->bar[4].valid, "BAR3 mem64");
    CHECK(g0->bar[5].is_io && g0->bar[5].base == 0xE000, "BAR5 io");

    fake_out_clear();
    nv_cmd("");
    CHECK(fake_out_has("2 NVIDIA GPU(s)"), "list: count");
    CHECK(fake_out_has("gpu 1: 04:00.0 [10de:102d] Tesla K80 (GK210)"), "list: die 1 named");
    CHECK(fake_out_has("handle: NO"), "list: die without a firmware handle flagged");
    CHECK(fake_out_has("path: 00:1c.0 -> 01:00.0 -> 02:08.0"), "list: path");
    CHECK(fake_out_has("BAR0 0xf0000000 reachable"), "list: BAR0 reachable");

    fake_out_clear();
    nv_cmd("pci");
    CHECK(fake_out_has("00:1c.0 [8086:1e10] class 060400 cmd 0x0006 bridge bus 01-04\r\n"), "pci: root port");
    CHECK(fake_out_has("05:00.0 [10ec:8168] class 020000"), "pci: the NIC too");
    CHECK(fake_out_has("04:00.0 [10de:102d] class 030200 cmd 0x0006 (no handle)"), "pci: handle flag");
    CHECK(fake_out_has("11 PCI functions"), "pci: count");
    CHECK(fake_out_has("      BAR2 pref 0xe0000000\r\n"), "pci: iGPU aperture as programmed");
    CHECK(fake_out_has("      fw[1] mem 0xe0000000 len 256 MB\r\n"), "pci: iGPU aperture, firmware index 1");
    CHECK(fake_out_has("      fw[2] io  0x0000f000 len 64 B\r\n"), "pci: firmware I/O resource");
    CHECK(fake_out_has("      BAR2 mem  0xf2000000\r\n"), "pci: NIC BAR without a handle");
    CHECK(fake_out_has("        mem 0xf0000000-0xf1ffffff") || fake_out_has("      mem 0xf0000000-0xf1ffffff"),
          "pci: bridge window");
}

static void test_scan_one_child(void) {
    fake_k80_board();
    fake.ghost_bus = 3;                 /* the die answers every device number */
    nv_scan();
    CHECK(g_nv.ngpu == 2, "ghost die counted once");
    CHECK(fake.ghost_reads == 0, "below a downstream port only device 0 is read");
    fake.ghost_bus = 0;
}

/* ---- BAR sizing ---- */

static void test_barsize(void) {
    fake_k80_board();
    nv_scan();
    fake_fn *f = fake_find(3, 0, 0);
    uint32_t before[64];
    memcpy(before, f->cfg, sizeof(before));
    fake_out_clear();
    nv_cmd("barsize 0");
    nv_gpu *g = &g_nv.gpu[0];
    CHECK(g->bar[0].size == 16ull << 20, "BAR0 16 MB");
    CHECK(g->bar[1].size == 16ull << 30, "BAR1 16 GB");
    CHECK(g->bar[3].size == 32ull << 20, "BAR3 32 MB");
    CHECK(g->bar[5].size == 128, "BAR5 128 B");
    CHECK(memcmp(before, f->cfg, sizeof(before)) == 0, "config space restored (BARs + command)");
    int sizing = 0;
    for (int i = 0; i < 6; i++) sizing |= f->sizing[i];
    CHECK(!sizing, "no BAR left in the all-ones state");
    CHECK(fake_out_has("BAR1 mem64 pref 0x000000000000 (unassigned)  size 16 GB (read 0xfffffffc_0000000c, settled in 0 us)"),
          "barsize: printed with the raw read-back");
    CHECK(fake_find(4, 0, 0)->cfg_writes == 0, "barsize 0 leaves die 1 alone");
    CHECK(fake.phys_reads == 0, "sizing never touches BAR0");
}

/* ---- reachability: never read through a closed path ---- */

static void test_reach(void) {
    fake_k80_board();
    nv_scan();
    const char *why = 0;
    CHECK(nv_chip_ok(&g_nv.gpu[0], &why), "die 0 reachable");

    fake_k80_board();
    fake_find(2, 8, 0)->cfg[0x20 / 4] = 0x0000FFF0u;   /* window closed (base > limit) */
    nv_scan();
    fake_out_clear();
    nv_cmd("probe 0");
    CHECK(fake_out_has("BAR0 NOT reachable: a bridge window above the die does not cover it"), "closed window refused");
    CHECK(fake.phys_reads == 0, "no MMIO read through a closed window");

    fake_k80_board();
    fake_find(1, 0, 0)->cfg[1] &= ~2u;                  /* PLX upstream: mem decode off */
    nv_scan();
    CHECK(!nv_chip_ok(&g_nv.gpu[1], &why) && strstr(why, "bridge above"), "bridge decode off refused");

    fake_k80_board();
    fake_find(3, 0, 0)->cfg[1] &= ~2u;
    fake_find(3, 0, 0)->cfg[0x10 / 4] = 0;
    nv_scan();
    CHECK(!nv_chip_ok(&g_nv.gpu[0], &why) && strstr(why, "not assigned"), "unassigned BAR0 refused");
    fake_find(3, 0, 0)->cfg[0x10 / 4] = 0xF0000000u;
    nv_scan();
    CHECK(!nv_chip_ok(&g_nv.gpu[0], &why) && strstr(why, "decode is off"), "die decode off refused");
    CHECK(fake.phys_reads == 0, "still no MMIO read");
    fake_out_clear();
    nv_cmd("decode 0 on");
    CHECK(fake_out_has("-> 0x0006"), "decode on: command 0x0004 -> 0x0006");
    CHECK(nv_chip_ok(&g_nv.gpu[0], &why), "reachable after decode on");
    fake_out_clear();
    nv_cmd("decode 0 on");
    CHECK(fake_out_has("already on"), "decode on twice: no write");
    CHECK(fake.stray_reads == 0, "no stray reads");
}

/* ---- chip id, straps, POST ---- */

static void test_chip(void) {
    CHECK(nv_crystal_khz(0) == 13500 && nv_crystal_khz(0x40) == 14318 &&
          nv_crystal_khz(0x00400000u) == 27000 && nv_crystal_khz(0x00400040u) == 25000, "crystal straps");

    fake_k80_board();
    nv_scan();
    fake_out_clear();
    nv_cmd("probe 1");
    CHECK(fake_out_has("PMC_BOOT_0 0x0f22d0a1 (GK210)  chipset 0x0f2"), "boot0 decoded");
    CHECK(fake_out_has("crystal 25000 kHz, BAR1 strap [17:14] = 8, no override"), "straps decoded");
    CHECK(fake_out_has("devinit NOT run (not POSTed)"), "not POSTed");
    CHECK(fake_out_has("link x1 gen1 (cap x16 gen2)"), "link status");
    CHECK(!fake_out_has("gpu 0:"), "probe 1 prints die 1 only");

    fake_set_reg(1, NV_POSTED_REG, 2);
    fake_set_reg(1, NV_PSTRAPS, 0x80000000u | (2u << 14));
    fake_out_clear();
    nv_cmd("probe 1");
    CHECK(fake_out_has("devinit has run (POSTed)"), "POSTed");
    CHECK(fake_out_has("= 2 (256 MB), override set"), "256 MB strap + override");
    CHECK(fake_out_has("crystal 13500 kHz"), "crystal follows the straps");
}

/* ---- clocks (expected values worked by hand from nouveau clk/gk104.c) ---- */

static void test_clocks(void) {
    fake_k80_board();
    nv_scan();
    fake_set_reg(0, NV_PSTRAPS, 0x00400000u);          /* 27 MHz */
    /* gpc: 0x137100 bit 0 -> PLL 0x137000, fed by read_div(0x137120) = crystal; N 52, M 1, P 2 */
    fake_set_reg(0, 0x137100, 1);
    fake_set_reg(0, 0x137000, 1);
    fake_set_reg(0, 0x137004, (2u << 16) | (52u << 8) | 1);
    /* mem: 0x1373f4 = 2 -> PLL 0x132000 (N 1 M 1, P=1) <- PLL 0x132020 (N 46, M 1, fN 0) <- crystal */
    fake_set_reg(0, 0x1373f4, 2);
    fake_set_reg(0, 0x132000, 1);
    fake_set_reg(0, 0x132004, (1u << 8) | 1);
    fake_set_reg(0, 0x132020, 1);
    fake_set_reg(0, 0x132024, (46u << 8) | 1);
    fake_set_reg(0, 0x132030, 0);
    /* rop: divider path with a /2+... : 0x137164 = 3 (VCO), 0x1371d4 = 0x80000002 -> (vco*2)/4 */
    fake_set_reg(0, 0x137164, 3);
    fake_set_reg(0, 0x1371d4, 0x80000002u);
    fake_set_reg(0, 0xe800, 1);
    fake_set_reg(0, 0xe804, (60u << 8) | 1);          /* VCO = 27 MHz * 60 = 1620 MHz */

    nv_clocks c;
    nv_clk_read(&g_nv.gpu[0], 27000, &c);
    CHECK(c.gpc == 702000, "gpc 702 MHz");
    CHECK(c.mem == 1255500, "mem 1255.5 MHz (fractional N 4096/8192)");
    CHECK(c.rop == 810000, "rop 1620 MHz * 2 / 4 = 810 MHz");
    CHECK(c.hubk07 == 27000, "hubk07 on the crystal");

    fake_set_reg(0, 0x137000, 0);                      /* PLL off */
    nv_clk_read(&g_nv.gpu[0], 27000, &c);
    CHECK(c.gpc == 0, "PLL off reads 0");
    fake_set_reg(0, 0x137000, 1);
    fake_set_reg(0, 0x137004, (2u << 16) | (52u << 8) | 0);   /* M = 0: no divide by zero */
    nv_clk_read(&g_nv.gpu[0], 27000, &c);
    CHECK(c.gpc == 0, "M = 0 reads 0");

    fake_out_clear();
    nv_cmd("clocks 0");
    CHECK(fake_out_has("mem     1255.5 MHz"), "clocks: mem printed");
    CHECK(fake_out_has("crystal 27.0 MHz"), "clocks: crystal printed");
    CHECK(fake_out_has("1373f4=00000002"), "clocks: raw registers printed");
}

/* ---- VBIOS ---- */

static uint8_t rom[0x20000];

static void put16(uint8_t *p, uint32_t o, uint32_t v) { p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t o, uint32_t v) { put16(p, o, v); put16(p, o + 2, v >> 16); }

static void make_rom(void) {
    memset(rom, 0xFF, sizeof(rom));
    memset(rom, 0, 0xC000);
    /* image 0: x86, 32 KB by NPDE (PCIR says 16 KB), not last */
    put16(rom, 0, 0xAA55);
    rom[2] = 0x40;
    put16(rom, 0x18, 0x40);
    put32(rom, 0x40, 0x52494350u);
    put16(rom, 0x44, 0x10de);
    put16(rom, 0x46, 0x102d);
    put16(rom, 0x4A, 0x18);
    put16(rom, 0x50, 0x20);            /* PCIR: 16 KB */
    rom[0x54] = 0x00;
    rom[0x55] = 0x80;                  /* PCIR says last; NPDE overrides */
    put32(rom, 0x60, 0x4544504eu);     /* NPDE at (0x40 + 0x18 + 0xf) & ~0xf */
    put16(rom, 0x68, 0x40);            /* 32 KB */
    rom[0x6A] = 0x00;                  /* not last */
    /* BIT with an 'i' entry: version 80.21.1b.00.01 */
    const uint8_t bit[] = { 0xFF, 0xB8, 'B', 'I', 'T', 0, 0x00, 0x01, 12, 6, 2, 0 };
    memcpy(rom + 0x100, bit, sizeof(bit));
    const uint8_t ent[] = { 'B', 1, 4, 0, 0x00, 0x02, 'i', 2, 0x20, 0, 0x80, 0x01 };
    memcpy(rom + 0x10C, ent, sizeof(ent));
    put32(rom, 0x180, 0x80211b00u);
    rom[0x184] = 0x01;
    uint8_t s = 0;
    for (int i = 0; i < 0x7FFF; i++) s = (uint8_t)(s + rom[i]);
    rom[0x7FFF] = (uint8_t)(0 - s);
    /* image 1: EFI, 16 KB, last */
    put16(rom, 0x8000, 0xAA55);
    put16(rom, 0x8018, 0x1C);
    put32(rom, 0x801C, 0x52494350u);
    put16(rom, 0x8020, 0x10de);
    put16(rom, 0x8022, 0x102d);
    put16(rom, 0x8026, 0x18);
    put16(rom, 0x802C, 0x20);
    rom[0x8030] = 0x03;
    rom[0x8031] = 0x80;
}

static void test_vbios(void) {
    make_rom();
    nv_rom r;
    r.source = "t";
    CHECK(nv_rom_parse(rom, sizeof(rom), &r) == 0, "chain parsed");
    CHECK(r.nimg == 2 && r.img[0].size == 0x8000 && !r.img[0].last, "image 0: NPDE size, not last");
    CHECK(r.img[1].base == 0x8000 && r.img[1].type == 3 && r.img[1].last, "image 1: EFI, last");
    CHECK(r.used == 0xC000, "chain ends at 48 KB");
    CHECK(r.img[0].sum == 0, "image 0 checksum");
    CHECK(r.bit_off == 0x100 && r.have_version, "BIT found");
    CHECK(r.version[0] == 0x80 && r.version[1] == 0x21 && r.version[2] == 0x1b && r.version[4] == 1, "version");
    uint8_t want[32];
    fake_hash(rom, 0xC000, want);
    CHECK(memcmp(want, r.sha, 32) == 0, "sha256 over the chain only");

    uint8_t junk[64];
    memset(junk, 0xA5, sizeof(junk));
    CHECK(nv_rom_parse(junk, sizeof(junk), &r) != 0, "garbage: no chain");
    CHECK(nv_rom_parse(rom, 0x20, &r) != 0, "truncated header: no chain");
    CHECK(nv_rom_parse(rom, 0x9000, &r) == 0 && r.used == 0x9000, "truncated image clipped to the buffer");

    /* PROM path (die 1 has no handle) */
    fake_k80_board();
    fake.die[1].prom = rom;
    fake.die[1].prom_size = sizeof(rom);
    nv_scan();
    fake_out_clear();
    nv_cmd("vbios 1");
    CHECK(fake_out_has("source PROM (BAR0 + 0x300000), read 65536 bytes, chain 49152 bytes in 2 image(s)"),
          "PROM read, stops after the chain");
    CHECK(fake_out_has("VBIOS version 80.21.1b.00.01"), "version printed");
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", want[i]);
    CHECK(fake_out_has(hex), "sha256 printed");
    CHECK(fake_find(4, 0, 0)->cfg[0x50 / 4] == 1, "ROM shadow bit restored");

    fake_out_clear();
    nv_cmd("vbios 1 hex 0 4");
    CHECK(strcmp(fake.out, "55aa4000\n") == 0, "hex dump");
    fake_out_clear();
    nv_cmd("vbios 1 hex 49150 100");
    CHECK(strcmp(fake.out, "0000\n") == 0, "hex clipped to the chain");
    fake_out_clear();
    nv_cmd("vbios 0 hex 0 4");
    CHECK(fake_out_has("run 'gpu vbios N' first"), "hex needs a read of that die");

    /* handle path */
    fake_find(3, 0, 0)->rom = rom;
    fake_find(3, 0, 0)->rom_size = 0xC000;
    int reads = fake.phys_reads;
    fake_out_clear();
    nv_cmd("vbios 0");
    CHECK(fake_out_has("source firmware PCI IO RomImage"), "handle RomImage preferred");
    CHECK(fake.phys_reads == reads, "handle path reads no MMIO");
    fake_out_clear();
    nv_cmd("vbios 1 handle");
    CHECK(fake_out_has("no ROM image on the PCI IO handle"), "die 1: no handle image");
}

/* ---- the board as a CSM/DUET firmware leaves it: sizing, host, map ---- */

static void test_unassigned(void) {
    fake_k80_unassigned();
    nv_scan();
    fake_fn *f = fake_find(3, 0, 0);
    fake_out_clear();
    nv_cmd("barsize 0");
    nv_gpu *g = &g_nv.gpu[0];
    CHECK(!g->bar[0].mute && g->bar[0].size == 16ull << 20, "quiet die: BAR0 16 MB");
    CHECK(g->bar[1].size == 16ull << 30 && g->bar[3].size == 32ull << 20, "quiet die: BAR1 16 GB, BAR3 32 MB");
    CHECK(g->bar[0].settle_us > 0, "quiet die: the wait is measured");
    CHECK(f->dropped == 0, "quiet die: no write sent while it was quiet");
    CHECK(f->cfg[0x10 / 4] == 0 && f->cfg[0x1C / 4] == 0x0000000Cu && (f->cfg[1] & 0xFFFF) == 0, "quiet die: restored");
    CHECK(fake_out_has("size 16 GB (read 0xfffffffc_0000000c, settled in "), "quiet die: printed");


    fake.quiet_after_write = 1000000000;   /* never comes back within 5 s */
    uint64_t before = fake.stalled_us;
    f->cfg_writes = 0;
    nv_scan();
    fake_out_clear();
    nv_cmd("barsize 0");
    CHECK(g->bar[0].mute && g->bar[0].size == 0, "silent die: no size");
    CHECK(fake.stalled_us - before <= 2ull * NV_SETTLE_MAX_US + 100000, "silent die: gave up at the 5 s cap");
    CHECK(g->bar[0].stuck && f->sizing[0] && f->cfg_writes == 1, "silent die: one write landed, nothing after it");
    CHECK(fake_out_has("RESTORE FAILED"), "silent die: says a reboot is needed");
    f->sizing[0] = 0;
    f->quiet = 0;
    fake.quiet_after_write = 6;

    fake_out_clear();
    nv_cmd("host");
    CHECK(fake_out_has("TOLUD 0xd0000000"), "host: TOLUD");
    CHECK(fake_out_has("ECAM 0xf8000000 len 64 MB"), "host: ECAM");

    fake_k80_unassigned();
    nv_scan();
    f = fake_find(3, 0, 0);
    const char *why = 0;
    int writes = f->cfg_writes;
    CHECK(!nv_chip_ok(&g_nv.gpu[0], &why), "unassigned: not reachable");
    CHECK(nv_map_bar0(0, 0xF0800000u, &why) != 0 && strstr(why, "aligned"), "map: unaligned refused");
    CHECK(nv_map_bar0(0, 0xC0000000u, &why) != 0 && strstr(why, "TOLUD"), "map: RAM refused");
    CHECK(nv_map_bar0(0, 0xF8000000u, &why) != 0 && strstr(why, "ECAM"), "map: ECAM refused");
    CHECK(nv_map_bar0(0, 0xE1000000u, &why) != 0 && strstr(why, "device BAR"), "map: iGPU aperture refused");
    CHECK(nv_map_bar0(0, 0xF7000000u, &why) != 0 && strstr(why, "device BAR"), "map: iGPU GTT refused");
    CHECK(nv_map_bar0(0, 0xF3000000u, &why) != 0 && strstr(why, "programmed device BAR"), "map: handle-less BAR refused");
    CHECK(nv_map_bar0(0, 0xF2000000u, &why) != 0 && strstr(why, "another bridge's memory window"),
          "map: the NIC's root port window refused");
    CHECK(nv_map_bar0(0, 0xFF000000u, &why) != 0 && strstr(why, "APIC"), "map: flash region refused");
    CHECK(nv_map_bar0(0, 0xE0000000u + 0x0F000000u, &why) != 0 && strstr(why, "device BAR"),
          "map: end of the aperture refused (firmware length, not a guess)");
    CHECK(fake.phys_reads == 0 && f->cfg_writes == writes && fake_find(0, 0x1c, 0)->cfg_writes == 0,
          "refusals write nothing");

    fake_out_clear();
    nv_cmd("map 0 0xf0000000");
    CHECK(fake_out_has("BAR0 of die 0x00000000 at 0xf0000000, reachable"), "map 0: reachable");
    CHECK(f->cfg[0x10 / 4] == 0xF0000000u && (f->cfg[1] & 2) && !(f->cfg[1] & 4), "map 0: BAR0 + decode, no bus master");
    CHECK(fake_find(0, 0x1c, 0)->cfg[0x20 / 4] == 0xF0F0F000u && fake_find(2, 8, 0)->cfg[0x20 / 4] == 0xF0F0F000u,
          "map 0: root port + PLX down windows");
    CHECK(fake_find(2, 0x10, 0)->cfg[0x20 / 4] == 0x0000FFF0u, "map 0: the sibling's window stays closed");
    fake_out_clear();
    nv_cmd("probe 0");
    CHECK(fake_out_has("PMC_BOOT_0 0x0f22d0a1 (GK210)"), "map 0: chip id read");
    CHECK(nv_map_bar0(0, 0xF1000000u, &why) != 0 && strstr(why, "already"), "map 0 twice refused");

    CHECK(nv_map_bar0(1, 0xF1000000u, &why) == 0, "map 1");
    CHECK(fake_find(0, 0x1c, 0)->cfg[0x20 / 4] == 0xF1F0F000u && fake_find(1, 0, 0)->cfg[0x20 / 4] == 0xF1F0F000u,
          "map 1: shared windows widened to both dies");
    CHECK(nv_chip_ok(&g_nv.gpu[0], &why) && nv_chip_ok(&g_nv.gpu[1], &why), "both dies reachable");
    CHECK(fake.stray_reads == 0, "no stray reads");
}

/* ---- commands ---- */

static void test_cmds(void) {
    fake_k80_board();
    nv_scan();
    fake_out_clear();
    nv_cmd("rd 0 0x0 2");
    CHECK(fake_out_has("000000=0f22d0a1  000004=00000000"), "rd two dwords");
    fake_out_clear();
    nv_cmd("rd 0 0x2");
    CHECK(fake_out_has("dword-aligned"), "rd unaligned refused");
    fake_out_clear();
    nv_cmd("cfg 0");
    CHECK(fake_out_has("    00: 102d10de 00100006 030200a1 00000000\r\n"), "cfg dump first row");
    CHECK(fake_out_has("    50: 00000001"), "cfg dump: shadow dword");
    fake_out_clear();
    nv_cmd("probe 7");
    CHECK(fake_out_has("no such die"), "bad die refused");
    fake_out_clear();
    CHECK(nv_cmd("frobnicate") == -1 && fake_out_has("usage"), "unknown verb: usage");
    fake_out_clear();
    nv_cmd("probe");
    CHECK(fake_out_has("gpu 0:") && fake_out_has("gpu 1:"), "probe: all dies");
}

int main(void) {
    test_scan();
    test_scan_one_child();
    test_barsize();
    test_reach();
    test_chip();
    test_clocks();
    test_vbios();
    test_cmds();
    test_unassigned();
    printf("nv host tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
