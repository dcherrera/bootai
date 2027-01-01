/*
 * test_rtl8111.c — host tests for the rtl8111 driver against fake_chip
 *
 *   make test-rtl8111
 *
 * Phase 0 cases here (chip table, BAR pick, probe); rings in test_rtl8111_ring.c.
 */

#include "fake_chip.h"
#include "test_check.h"

#include <stdio.h>
#include <string.h>

int failures;
int checks;

void ring_tests(void);   /* test_rtl8111_ring.c */

static const uint8_t MAC_8168[6] = { 0x02, 0x00, 0x5e, 0x10, 0x20, 0x30 };
static const uint8_t MAC_QEMU[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const uint8_t MAC_FF[6]   = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

#define TXCFG_8168  0x2F900700u   /* 8168E-VL (XID 2c9) with IFG bits set */
#define TXCFG_QEMU  0x74800000u   /* QEMU rtl8139 C+ */
#define TXCFG_8168G 0x4F000F80u   /* 8168G (XID 4c0), as read on a board */

/* ---- chip table ---- */

static void test_chip_lookup(void) {
    rtl8111_chip c;
    CHECK(rtl8111_chip_lookup(TXCFG_8168, &c) == 0, "8168E-VL found");
    CHECK(strcmp(c.name, "RTL8168E-VL") == 0 && c.gig == 1, "8168E-VL row");
    CHECK(c.txpoll == RTL_TXPOLL_GIG && c.rx_len_mask == RTL_RXD_LEN_GIG && c.rx_stat_shift == 1,
          "8168E-VL doorbell/len/shift");
    CHECK((c.cpcmd & RTL_CPCMD_MACSTAT_DIS) && !(c.cpcmd & RTL_CPCMD_RX_EN), "8168E-VL MACSTAT, no RX_EN");
    CHECK(c.rxcfg_extra == RTL_RXCFG_EARLYOFF, "8168E-VL early-off");

    CHECK(rtl8111_chip_lookup(TXCFG_QEMU, &c) == 0, "8139C+ found");
    CHECK(c.gig == 0 && c.txpoll == RTL_TXPOLL_CP && c.rx_len_mask == RTL_RXD_LEN_CP &&
          c.rx_stat_shift == 0 && (c.cpcmd & RTL_CPCMD_RX_EN), "8139C+ row");
    CHECK(c.rxdv_gated == 0, "8139C+ no RXDV gate");

    CHECK(rtl8111_chip_lookup(TXCFG_8168G, &c) == 0, "8168G found (TxConfig read on hardware)");
    CHECK(strcmp(c.name, "RTL8168G/8111G") == 0 && c.gig == 1 && c.txpoll == RTL_TXPOLL_GIG &&
          c.rx_len_mask == RTL_RXD_LEN_GIG && c.rx_stat_shift == 1, "8168G row");
    CHECK(c.rxcfg_extra == RTL_RXCFG_EARLYOFFV2 && c.rxdv_gated == 1, "8168G early-off v2 + RXDV gate");
    CHECK(rtl8111_chip_lookup(TXCFG_8168, &c) == 0 && c.rxdv_gated == 0, "8168E-VL no RXDV gate");
    CHECK(rtl8111_chip_lookup(0x54000000u, &c) != 0, "8168H refused (not supported yet)");
    CHECK(rtl8111_chip_lookup(0x00000000u, &c) != 0, "hwrev 0 (8169) never matches the sentinel");
}

/* ---- BAR pick ---- */

static void test_pick_bar(void) {
    uint8_t bar = 9, io = 9;
    CHECK(rtl8111_pick_bar(0xE001, 0, 0xF7C00004, 0, &bar, &io) == 0 && bar == 2 && io == 0,
          "8168: 64-bit MMIO bar 2");
    CHECK(rtl8111_pick_bar(0xC001, 0xFEBD1000, 0, 0, &bar, &io) == 0 && bar == 1 && io == 0,
          "qemu: 32-bit MMIO bar 1");
    CHECK(rtl8111_pick_bar(0xE001, 0, 0, 0, &bar, &io) == 0 && bar == 0 && io == 1,
          "no MMIO: I/O bar 0");
    CHECK(rtl8111_pick_bar(0xE001, 0, 0x00000004, 0x6, &bar, &io) == 0 && bar == 2 && io == 0,
          "64-bit MMIO above 4 GiB");
    CHECK(rtl8111_pick_bar(0, 0, 0, 0, &bar, &io) != 0, "nothing usable");
    CHECK(rtl8111_pick_bar(0xE001, 0x0000D001, 0x0000E101, 0, &bar, &io) == 0 && bar == 0 && io == 1,
          "I/O-typed bar1/bar2 are not MMIO");
}

/* ---- probe ---- */

static fake_chip chip_a, chip_b;

static EFI_STATUS probe_one(fake_chip *c) {
    fake_chip *list[1] = { c };
    fake_install(list, 1);
    fake_console_clear();
    memset(&g_rtl8111, 0, sizeof(g_rtl8111));
    return rtl8111_probe();
}

static void test_probe_8168(void) {
    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_8168);
    CHECK(probe_one(&chip_a) == EFI_SUCCESS && rtl8111_is_found(), "8168 chip probes");
    uint8_t mac[6];
    rtl8111_get_mac(mac);
    CHECK(memcmp(mac, MAC_8168, 6) == 0, "MAC from IDR0-5");
    CHECK(chip_a.bar_used == 2 && chip_a.io_used == 0, "registers through MMIO bar 2");
    CHECK(strstr(fake_console(), "RTL8168E-VL XID 2c9, MMIO bar 2") != NULL, "probe line XID 2c9");

    int dec = fake_event_index(&chip_a, EV_DECODE_ON);
    int rst = fake_event_index(&chip_a, EV_RESET_WRITTEN);
    int bm = fake_event_index(&chip_a, EV_BUSMASTER_ON);
    CHECK(dec >= 0 && rst > dec && bm > rst, "decode on, then reset, then bus master");
    CHECK(!(chip_a.regs[RTL_CMD] & RTL_CMD_RESET), "reset completed");
    uint16_t imr, isr;
    memcpy(&imr, &chip_a.regs[RTL_IMR], 2);
    memcpy(&isr, &chip_a.regs[RTL_ISR], 2);
    CHECK(imr == 0 && isr == 0xFFFF, "IMR 0, ISR acked");
}

static void test_probe_qemu(void) {
    fake_init(&chip_a, 0x10EC, 0x8139, TXCFG_QEMU, MAC_QEMU);
    fake_set_bars(&chip_a, 0xC001, 0xFEBD1000, 0, 0);
    CHECK(probe_one(&chip_a) == EFI_SUCCESS, "qemu chip probes");
    CHECK(chip_a.bar_used == 1, "registers through bar 1");
    CHECK(strstr(fake_console(), "RTL8139C+ XID 748, MMIO bar 1") != NULL, "probe line XID 748");
}

/* PCIe ASPM L0s/L1 + clock PM off on the NIC, other Link Control bits kept; no capability list: untouched */
static void test_aspm(void) {
    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_8168);
    CHECK(probe_one(&chip_a) == EFI_SUCCESS, "8168 probes with a PCIe capability");
    uint16_t v;
    memcpy(&v, &chip_a.cfg[0x80], 2);
    CHECK(v == 0x0040, "LnkCtl: ASPM and clock PM cleared, common clock kept");
    CHECK(strstr(fake_console(), "PCIe ASPM off (LnkCtl 0x0143 -> 0x0040)") != NULL, "ASPM line");

    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_8168);
    chip_a.cfg[0x41] = 0x40;                    /* PM cap points at itself: a loop */
    CHECK(probe_one(&chip_a) == EFI_SUCCESS && strstr(fake_console(), "ASPM") == NULL,
          "looping capability list ends, nothing written");
    memcpy(&v, &chip_a.cfg[0x80], 2);
    CHECK(v == 0x0143, "looping list: LnkCtl untouched");

    fake_init(&chip_a, 0x10EC, 0x8139, TXCFG_QEMU, MAC_QEMU);
    fake_set_bars(&chip_a, 0xC001, 0xFEBD1000, 0, 0);
    CHECK(probe_one(&chip_a) == EFI_SUCCESS && strstr(fake_console(), "ASPM") == NULL,
          "no capability list (8139C+): no ASPM line");
}

static void test_probe_io_only(void) {
    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_8168);
    fake_set_bars(&chip_a, 0xE001, 0, 0, 0);
    CHECK(probe_one(&chip_a) == EFI_SUCCESS && chip_a.io_used == 1 && chip_a.bar_used == 0,
          "I/O fallback used");
}

static void test_probe_refusals(void) {
    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_8168);
    chip_a.owned = 1;
    CHECK(probe_one(&chip_a) != EFI_SUCCESS && !rtl8111_is_found(), "owned NIC skipped");
    CHECK(chip_a.reg_accesses == 0 && chip_a.n_events == 0, "owned NIC: no register access, no attributes");
    CHECK(strstr(fake_console(), "owned by a firmware driver, skipped") != NULL, "owned message");

    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_8168);
    chip_a.reset_reads = -1;
    CHECK(probe_one(&chip_a) != EFI_SUCCESS && !rtl8111_is_found(), "reset timeout refused");
    CHECK(fake_event_index(&chip_a, EV_BUSMASTER_ON) < 0, "no bus master after failed reset");
    CHECK(strstr(fake_console(), "reset never completed") != NULL, "reset timeout message");

    fake_init(&chip_a, 0x10EC, 0x8168, 0x54000000u, MAC_8168);
    CHECK(probe_one(&chip_a) != EFI_SUCCESS && strstr(fake_console(), "TxConfig 0x54000000") != NULL,
          "unknown chip refused with its TxConfig");

    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_FF);
    CHECK(probe_one(&chip_a) != EFI_SUCCESS && strstr(fake_console(), "invalid MAC") != NULL,
          "all-FF MAC refused");

    fake_init(&chip_a, 0x8086, 0x10EA, TXCFG_8168, MAC_8168);
    CHECK(probe_one(&chip_a) == EFI_NOT_FOUND && chip_a.reg_accesses == 0, "Intel NIC not touched");
}

static void test_probe_second_nic(void) {
    /* first Realtek owned by firmware, second free: the second is taken */
    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168, MAC_8168);
    chip_a.owned = 1;
    fake_init(&chip_b, 0x10EC, 0x8139, TXCFG_QEMU, MAC_QEMU);
    fake_set_bars(&chip_b, 0xC001, 0xFEBD1000, 0, 0);
    fake_chip *list[2] = { &chip_a, &chip_b };
    fake_install(list, 2);
    fake_console_clear();
    CHECK(rtl8111_probe() == EFI_SUCCESS && g_rtl8111.device_id == 0x8139, "second NIC taken");
    CHECK(chip_a.reg_accesses == 0, "owned first NIC untouched");
}

/* A NIC left running by its last owner (boot ROM, iPXE, a BootAI before a warm
 * reset): its state is printed, RX idled (8168G: DMA gated) and the engines
 * stopped before the chip reset, and all of that before bus master. */
static void test_probe_dirty(uint32_t txcfg, int gated) {
    fake_init(&chip_a, 0x10EC, 0x8168, txcfg, MAC_8168);
    chip_a.regs[RTL_CMD] = RTL_CMD_TX_EN | RTL_CMD_RX_EN;
    uint32_t rxcfg = 0x0000E70Eu, ring = 0x0009A000u, misc = 0x00000401u;
    memcpy(&chip_a.regs[RTL_RXCFG], &rxcfg, 4);
    memcpy(&chip_a.regs[RTL_RXDESC_LO], &ring, 4);
    if (gated) memcpy(&chip_a.regs[RTL_MISC], &misc, 4);   /* a last owner opened the gate */
    CHECK(probe_one(&chip_a) == EFI_SUCCESS, "dirty NIC probes");
    CHECK(strstr(fake_console(), "found CMD 0x0c RXCFG 0x0000e70e ISR 0x0000 RX ring 0x0009a000") != NULL,
          "last owner's state printed");
    int idle = fake_event_index(&chip_a, EV_RX_IDLE);
    int rst = fake_event_index(&chip_a, EV_RESET_WRITTEN);
    int bm = fake_event_index(&chip_a, EV_BUSMASTER_ON);
    CHECK(idle >= 0 && idle < rst && rst < bm, "dirty NIC: RX idle, then reset, then bus master");
    int stopreq = 0;
    for (int i = 0; i < rst; i++) stopreq |= chip_a.events[i] == EV_ENGINE_ON;
    CHECK(stopreq, "dirty NIC: stop request (engines as found) before the reset");
    int gate = fake_event_index(&chip_a, EV_GATE_ON);
    if (gated) CHECK(gate >= 0 && gate < rst, "8168G: RX DMA gated before the reset");
    else CHECK(gate < 0, "E-VL: MISC gate untouched");
}

/* A clean NIC: the stop must not turn the engines on before the reset */
static void test_probe_clean_no_engines(void) {
    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168G, MAC_8168);
    CHECK(probe_one(&chip_a) == EFI_SUCCESS, "clean 8168G probes");
    int on = fake_event_index(&chip_a, EV_ENGINE_ON);
    int rst = fake_event_index(&chip_a, EV_RESET_WRITTEN);
    CHECK(rst >= 0 && on > rst, "clean NIC: engines first turned on after the reset");

    fake_init(&chip_a, 0x10EC, 0x8168, 0x54000000u, MAC_8168);
    CHECK(probe_one(&chip_a) != EFI_SUCCESS && fake_event_index(&chip_a, EV_RESET_WRITTEN) < 0,
          "unknown chip: refused before any reset");
}

/* Before ResetSystem: stopped, reset, IMR 0, bus master off; a no-op with no NIC */
static void test_shutdown(void) {
    fake_init(&chip_a, 0x10EC, 0x8168, TXCFG_8168G, MAC_8168);
    chip_a.regs[RTL_PHYSTAT] = RTL_PHYSTAT_LINK | RTL_PHYSTAT_FDX | RTL_PHYSTAT_1000;
    CHECK(probe_one(&chip_a) == EFI_SUCCESS && g_rtl8111.rings_up, "8168G up");
    int n0 = chip_a.n_events;
    rtl8111_shutdown();
    int idle = -1, gate = -1, rst = -1, bm_off = -1;
    for (int i = n0; i < chip_a.n_events; i++) {
        if (chip_a.events[i] == EV_RX_IDLE && idle < 0) idle = i;
        if (chip_a.events[i] == EV_GATE_ON && gate < 0) gate = i;
        if (chip_a.events[i] == EV_RESET_WRITTEN && rst < 0) rst = i;
        if (chip_a.events[i] == EV_BUSMASTER_OFF) bm_off = i;
    }
    CHECK(idle >= 0 && gate > idle && rst > gate && bm_off > rst,
          "shutdown: RX idle, DMA gated, reset, then bus master off");
    uint16_t imr;
    memcpy(&imr, &chip_a.regs[RTL_IMR], 2);
    CHECK(imr == 0 && !(chip_a.regs[RTL_CMD] & (RTL_CMD_TX_EN | RTL_CMD_RX_EN)) && !g_rtl8111.rings_up,
          "shutdown: engines off, IMR 0, rings down");
    uint8_t f[64] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    CHECK(fake_rx_inject(&chip_a, f, 64, 0, 1) != 0, "shutdown: no frame lands");

    memset(&g_rtl8111, 0, sizeof(g_rtl8111));
    g_rtl8111_found = 0;
    int before = chip_a.reg_accesses;
    rtl8111_shutdown();
    CHECK(chip_a.reg_accesses == before, "shutdown without a NIC touches nothing");
}

int main(void) {
    test_chip_lookup();
    test_pick_bar();
    test_probe_8168();
    test_probe_qemu();
    test_aspm();
    test_probe_io_only();
    test_probe_refusals();
    test_probe_second_nic();
    test_probe_dirty(TXCFG_8168, 0);
    test_probe_dirty(TXCFG_8168G, 1);
    test_probe_clean_no_engines();
    test_shutdown();
    ring_tests();
    printf("rtl8111 host tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
