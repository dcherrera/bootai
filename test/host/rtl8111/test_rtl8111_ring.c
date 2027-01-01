/*
 * test_rtl8111_ring.c — host tests for PHY, link and the RX/TX rings
 */

#include "fake_chip.h"
#include "test_check.h"
#include "../../../efi/ns_net.h"

#include <string.h>

static fake_chip chip;

static const uint8_t MAC_A[6] = { 0x02, 0x00, 0x5e, 0x10, 0x20, 0x30 };

/* Probe one fake chip: 8168 (gig; E-VL unless txcfg says otherwise) or 8139C+ */
static uint32_t misc_preset;   /* nonzero: MISC value a gig chip starts with */

static int bring_up_rev(int gig, uint32_t txcfg) {
    if (gig) {
        fake_init(&chip, 0x10EC, 0x8168, txcfg ? txcfg : 0x2F900700u, MAC_A);
        if (misc_preset) memcpy(&chip.regs[RTL_MISC], &misc_preset, 4);
        chip.regs[RTL_PHYSTAT] = RTL_PHYSTAT_LINK | RTL_PHYSTAT_FDX | RTL_PHYSTAT_1000;
    } else {
        fake_init(&chip, 0x10EC, 0x8139, 0x74800000u, MAC_A);
        fake_set_bars(&chip, 0xC001, 0xFEBD1000, 0, 0);
    }
    fake_chip *list[1] = { &chip };
    fake_install(list, 1);
    fake_console_clear();
    memset(&g_rtl8111, 0, sizeof(g_rtl8111));
    return rtl8111_probe() == EFI_SUCCESS && g_rtl8111.rings_up;
}

static int bring_up(int gig) { return bring_up_rev(gig, 0); }

static void make_frame(uint8_t *f, int len, uint8_t seed) {
    for (int i = 0; i < len; i++) f[i] = (uint8_t)(seed + i * 7);
    for (int i = 0; i < 6; i++) f[i] = 0xFF;
}

static uint16_t rd16(const fake_chip *c, int off) { uint16_t v; memcpy(&v, &c->regs[off], 2); return v; }
static uint32_t rd32(const fake_chip *c, int off) { uint32_t v; memcpy(&v, &c->regs[off], 4); return v; }

/* ---- PHY ---- */

static void test_phy_sequence(void) {
    CHECK(bring_up(1), "8168 up");
    static const uint16_t want[6][2] = {
        { MII_PAGE_SEL, 0 }, { MII_RTL_PWR, 0 }, { MII_BMCR, BMCR_RESET },
        { MII_ANAR, 0x0DE1 }, { MII_GTCR, GTCR_1000_HD | GTCR_1000_FD },
        { MII_BMCR, BMCR_AUTOEN | BMCR_RESTART_AN },
    };
    CHECK(chip.n_phy_log == 6, "six PHY writes");
    int same = chip.n_phy_log == 6;
    for (int i = 0; same && i < 6; i++)
        same = chip.phy_log[i][0] == want[i][0] && chip.phy_log[i][1] == want[i][1];
    CHECK(same, "wake, reset, ANAR 10/100+pause, GTCR 1000, autoneg restart, in order");
    CHECK(strstr(fake_console(), "PHY access timed out") == NULL, "no PHY timeout");

    uint16_t v = 0;
    chip.phy[2] = 0x001C;
    CHECK(rtl8111_phy_read(2, &v) == 0 && v == 0x001C, "PHYAR read returns the PHY register");
    chip.phy_busy_reads = -1;
    CHECK(rtl8111_phy_read(2, &v) != 0, "PHYAR read times out when the flag never sets");
    CHECK(rtl8111_phy_write(2, 1) != 0, "PHYAR write times out when the flag never clears");
}

static void test_phy_timeout_reported(void) {
    fake_init(&chip, 0x10EC, 0x8168, 0x2F900700u, MAC_A);
    chip.phy_busy_reads = -1;
    fake_chip *list[1] = { &chip };
    fake_install(list, 1);
    fake_console_clear();
    memset(&g_rtl8111, 0, sizeof(g_rtl8111));
    rtl8111_probe();
    CHECK(strstr(fake_console(), "PHY access timed out") != NULL, "dead PHY reported");
}

static void test_link(void) {
    CHECK(bring_up(1), "8168 up");
    CHECK(rtl8111_link_check() && g_rtl8111.link_speed == 1000 && g_rtl8111.link_fdx, "1000 FD");
    CHECK(strstr(fake_console(), "UP 1000 Mbps full-duplex") != NULL, "link line");
    chip.regs[RTL_PHYSTAT] = RTL_PHYSTAT_LINK | RTL_PHYSTAT_100;
    CHECK(rtl8111_link_check() && g_rtl8111.link_speed == 100 && !g_rtl8111.link_fdx, "100 HD");
    chip.regs[RTL_PHYSTAT] = 0;
    CHECK(!rtl8111_link_check() && !rtl8111_is_up(), "link down");

    CHECK(bring_up(0), "8139C+ up");
    chip.regs[RTL_MSR_8139] = 0xD0;
    CHECK(rtl8111_link_check() && g_rtl8111.link_speed == 100, "8139C+ 100 from media status");
    uint16_t bmsr = 0x7809;
    memcpy(&chip.regs[RTL_BMSR_8139], &bmsr, 2);
    CHECK(!rtl8111_link_check(), "8139C+ link down from BMSR");
}

/* ---- ring setup ---- */

static void test_ring_setup(int gig) {
    CHECK(bring_up(gig), gig ? "8168 up" : "8139C+ up");
    uint16_t cp = rd16(&chip, RTL_CPCMD);
    CHECK(cp == g_rtl8111.chip.cpcmd, "CPCMD = chip value");
    CHECK(gig ? (cp & RTL_CPCMD_MACSTAT_DIS) && !(cp & RTL_CPCMD_RX_EN) : (cp & RTL_CPCMD_RX_EN) != 0,
          "CPCMD RX bit per chip");
    CHECK(fake_rx_ring(&chip) == g_rtl8111.rx.descs && fake_tx_ring(&chip) == g_rtl8111.tx.descs,
          "ring bases programmed (hi and lo)");
    uint32_t rxcfg = rd32(&chip, RTL_RXCFG);
    CHECK((rxcfg & RTL_RXCFG_ACCEPT_MASK) == (RTL_RXCFG_OWN | RTL_RXCFG_BCAST | RTL_RXCFG_MULTI),
          "accept own + bcast + multi, not promiscuous");
    CHECK(gig ? (rxcfg & RTL_RXCFG_EARLYOFF) == RTL_RXCFG_EARLYOFF : !(rxcfg & 0x1800), "early-off per chip");
    CHECK(rd32(&chip, RTL_MAR0) == 0xFFFFFFFF && rd32(&chip, RTL_MAR4) == 0xFFFFFFFF, "all multicast");
    CHECK(chip.regs[RTL_CMD] == (RTL_CMD_TX_EN | RTL_CMD_RX_EN), "TX + RX on");
    CHECK(rd16(&chip, RTL_RXMAXSIZE) == RTL8111_BUF_SIZE, "RX max size = buffer");
    int ok = 1;
    for (int i = 0; i < RTL8111_RX_COUNT; i++) {
        uint32_t want = RTL_DESC_OWN | RTL8111_BUF_SIZE | (i == RTL8111_RX_COUNT - 1 ? RTL_DESC_EOR : 0);
        if (g_rtl8111.rx.descs[i].cmdstat != want) ok = 0;
    }
    CHECK(ok, "every RX slot OWN|2048, EOR only on the last");
    ok = 1;
    for (int i = 0; i < RTL8111_TX_COUNT; i++)
        if (g_rtl8111.tx.descs[i].cmdstat != 0) ok = 0;
    CHECK(ok, "TX slots empty");
}

/* ---- RX ---- */

static void test_rx_wrap(int gig) {
    CHECK(bring_up(gig), "up");
    uint8_t f[300], out[2048];
    int len = 0, good = 1;
    for (int n = 0; n < 70; n++) {
        int L = 60 + n * 3;
        make_frame(f, L, (uint8_t)n);
        if (fake_rx_inject(&chip, f, L, 0, 1) != 0) { good = 0; break; }
        if (rtl8111_rx_poll(out, sizeof(out), &len) != 1 || len != L || memcmp(out, f, (size_t)L) != 0)
            good = 0;
    }
    CHECK(good, "70 frames across the 64-slot wrap, CRC stripped, bytes equal");
    CHECK(g_rtl8111.rx.cur == 70 % RTL8111_RX_COUNT && chip.rx_idx == 70 % RTL8111_RX_COUNT,
          "driver and chip agree on the slot after wrap");
    CHECK(rtl8111_rx_poll(out, sizeof(out), &len) == 0, "nothing more");

    /* fill the whole ring: the 65th frame has no slot */
    int filled = 0;
    for (int n = 0; n < RTL8111_RX_COUNT; n++)
        filled += fake_rx_inject(&chip, f, 100, 0, 1) == 0;
    CHECK(filled == RTL8111_RX_COUNT && fake_rx_inject(&chip, f, 100, 0, 1) != 0 && chip.rx_missed == 1,
          "ring full: chip misses the 65th");
    int got = 0;
    while (rtl8111_rx_poll(out, sizeof(out), &len) == 1) got++;
    CHECK(got == RTL8111_RX_COUNT, "all 64 drained");
    CHECK(fake_rx_inject(&chip, f, 100, 0, 1) == 0, "slots handed back");
}

static void test_rx_drops(int gig) {
    CHECK(bring_up(gig), "up");
    uint8_t f[200], out[2048];
    int len = 0;
    make_frame(f, 200, 1);

    fake_rx_inject(&chip, f, 200, RTL_RXD_ERRSUM | RTL_RXD_CRCERR, 1);
    fake_rx_inject(&chip, f, 200, 0, 0);                 /* not SOF+EOF */
    fake_rx_inject(&chip, f, 10, 0, 1);                  /* runt */
    f[20] = 0x42;
    fake_rx_inject(&chip, f, 200, 0, 1);                 /* good */
    CHECK(rtl8111_rx_poll(out, sizeof(out), &len) == 1 && len == 200 && out[20] == 0x42,
          "bad frames skipped, good one returned");
    CHECK(g_rtl8111.cnt.rx_drop_err == 2 && g_rtl8111.cnt.rx_drop_frag == 1, "drop counters");
    int owned = 1;
    for (int i = 0; i < 4; i++)
        if (!(g_rtl8111.rx.descs[i].cmdstat & RTL_DESC_OWN)) owned = 0;
    CHECK(owned, "dropped slots handed back");

    fake_rx_inject(&chip, f, 200, 0, 1);
    CHECK(rtl8111_rx_poll(out, 64, &len) == 1 && len == 64 && memcmp(out, f, 64) == 0, "truncated to buf");

    /* 8168 status bits sit one higher than the 8139C+'s: there the raw RUNT-position
     * bit is where an unshifted ERRSUM would be. Shifted right it is not an error. */
    fake_rx_inject(&chip, f, 200, RTL_RXD_RUNT, 1);
    CHECK(rtl8111_rx_poll(out, sizeof(out), &len) == 1, "status read in the chip's own bit positions");
}

static void test_rx_off(void) {
    memset(&g_rtl8111, 0, sizeof(g_rtl8111));
    uint8_t out[64];
    int len = 0;
    CHECK(rtl8111_rx_poll(out, sizeof(out), &len) == 0, "rx_poll before start");
    CHECK(rtl8111_transmit(out, 60) == -1, "transmit before start");
}

/* 8168G: early-off v2, RX DMA gate opened (other MISC bits kept), frames flow; E-VL's MISC untouched */
static void test_8168g(void) {
    CHECK(bring_up_rev(1, 0x4F000F80u), "8168G up");
    CHECK(strstr(fake_console(), "RTL8168G/8111G XID 4c0, MMIO bar 2") != NULL, "8168G probe line XID 4c0");
    uint32_t rxcfg = rd32(&chip, RTL_RXCFG);
    CHECK((rxcfg & 0x1800) == RTL_RXCFG_EARLYOFFV2, "8168G early-off v2 only (bit 13 is FIFO_NONE)");
    CHECK(rd32(&chip, RTL_MISC) == 0x00000401u, "8168G RXDV gate cleared, other MISC bits kept");
    uint8_t f[100], out[2048];
    int len = 0;
    make_frame(f, 100, 9);
    CHECK(fake_rx_inject(&chip, f, 100, 0, 1) == 0 && rtl8111_rx_poll(out, sizeof(out), &len) == 1 &&
          len == 100, "8168G frame received");
    misc_preset = RTL_MISC_RXDV_GATE;
    CHECK(bring_up(1) && rd32(&chip, RTL_MISC) == RTL_MISC_RXDV_GATE, "E-VL: MISC never written");
    misc_preset = 0;
}

/* ---- TX ---- */

static void test_tx_wrap(int gig) {
    CHECK(bring_up(gig), "up");
    uint8_t f[1600];
    int good = 1;
    for (int n = 0; n < 70; n++) {
        int L = 100 + n * 10;
        make_frame(f, L, (uint8_t)(n + 3));
        if (rtl8111_transmit(f, L) != 0) good = 0;
        if (chip.n_tx != n + 1 || chip.tx_len[n] != L || memcmp(chip.tx_frames[n], f, (size_t)L) != 0)
            good = 0;
    }
    CHECK(good, "70 frames sent across the wrap, bytes equal");
    rtl8111_tx_reclaim();
    CHECK(g_rtl8111.cnt.tx_ok == 70 && g_rtl8111.tx.used == 0, "all reclaimed as ok");
    CHECK((g_rtl8111.tx.descs[RTL8111_TX_COUNT - 1].cmdstat & RTL_DESC_EOR) &&
          !(g_rtl8111.tx.descs[RTL8111_TX_COUNT - 2].cmdstat & RTL_DESC_EOR), "EOR only on the last slot");
    CHECK(chip.kicks == 70, "one doorbell per frame on the chip's doorbell register");
}

static void test_tx_full_and_pad(void) {
    CHECK(bring_up(1), "up");
    uint8_t f[1000];
    memset(f, 0xAA, sizeof(f));
    chip.tx_paused = 1;
    int sent = 0;
    for (int n = 0; n < RTL8111_TX_COUNT; n++) sent += rtl8111_transmit(f, 1000) == 0;
    CHECK(sent == RTL8111_TX_COUNT, "64 queued while the chip is busy");
    CHECK(rtl8111_transmit(f, 1000) == -1 && g_rtl8111.cnt.tx_full == 1, "65th refused: ring full");
    chip.tx_paused = 0;
    fake_tx_run(&chip);
    uint8_t arp[42];
    make_frame(arp, 42, 9);
    CHECK(rtl8111_transmit(arp, 42) == 0, "room again after the chip drains");
    int last = chip.n_tx - 1;
    int zero = 1;
    for (int i = 42; i < 60; i++) if (chip.tx_frames[last][i] != 0) zero = 0;
    CHECK(chip.tx_len[last] == 60 && zero && memcmp(chip.tx_frames[last], arp, 42) == 0,
          "short frame padded to 60 with zeros (slot reused after 0xAA data)");
    CHECK(rtl8111_transmit(f, 1519) == -1 && rtl8111_transmit(f, 13) == -1, "length limits");
}

static void test_tx_kick(void) {
    CHECK(bring_up(1), "up");
    uint8_t f[100];
    make_frame(f, 100, 5);
    chip.tx_ignore_kicks = 1;
    CHECK(rtl8111_transmit(f, 100) == 0 && chip.n_tx == 0, "doorbell ignored by a busy chip");
    uint8_t out[64];
    int len;
    for (int i = 0; i < 1024; i++) rtl8111_rx_poll(out, sizeof(out), &len);
    CHECK(chip.n_tx == 1, "stuck frame re-kicked from rx_poll");
}

static void test_stop(void) {
    CHECK(bring_up(1), "up");
    rtl8111_stop();
    CHECK((rd32(&chip, RTL_RXCFG) & RTL_RXCFG_ACCEPT_MASK) == 0 && !g_rtl8111.rings_up, "RX idle, rings down");
    uint8_t f[100];
    make_frame(f, 100, 1);
    CHECK(fake_rx_inject(&chip, f, 100, 0, 1) != 0, "no frame lands after stop");
    CHECK(chip.regs[RTL_CMD] & RTL_CMD_STOPREQ, "8168 stop request");
    CHECK(rtl8111_rings_start() == 0 && g_rtl8111.rings_up && g_rtl8111.rx.cur == 0, "restart");
}

/* ---- ns_* wrappers ---- */

static void test_stack_wrappers(void) {
    CHECK(bring_up(1), "up");
    CHECK(rtl8111_snp_is_installed(), "installed while the link is up");
    uint8_t f[100], out[2048];
    int len = 0;
    CHECK(rtl8111_snp_direct_rx(out, sizeof(out), &len) == -1, "direct_rx: -1 = no frame");
    make_frame(f, 100, 2);
    fake_rx_inject(&chip, f, 100, 0, 1);
    CHECK(rtl8111_snp_direct_rx(out, sizeof(out), &len) == 0 && len == 100, "direct_rx: 0 = frame");
    uint8_t dst[6] = { 1, 2, 3, 4, 5, 6 };
    CHECK(rtl8111_snp_direct_tx(dst, 0x0800, f, 50) == 0 && chip.tx_len[chip.n_tx - 1] == 64 &&
          memcmp(chip.tx_frames[chip.n_tx - 1], dst, 6) == 0 &&
          memcmp(chip.tx_frames[chip.n_tx - 1] + 6, MAC_A, 6) == 0 &&
          chip.tx_frames[chip.n_tx - 1][12] == 0x08 && chip.tx_frames[chip.n_tx - 1][13] == 0x00,
          "direct_tx builds dst, our MAC, ethertype");
    chip.regs[RTL_PHYSTAT] = 0;
    CHECK(!rtl8111_snp_is_installed(), "not installed with the link down");
}

/* ---- Phase 4: status + reset ---- */

extern ns_state fake_ns;

static void test_status_and_reset(void) {
    CHECK(bring_up(1), "up");
    uint8_t f[100], out[2048];
    int len = 0;
    make_frame(f, 100, 4);
    fake_rx_inject(&chip, f, 100, 0, 1);
    rtl8111_rx_poll(out, sizeof(out), &len);
    memset(&fake_ns, 0, sizeof(fake_ns));
    fake_ns.driver = NS_DRIVER_RTL8111;
    fake_ns.ip_ready = 1;
    fake_ns.ip[0] = 10; fake_ns.ip[1] = 0; fake_ns.ip[2] = 2; fake_ns.ip[3] = 15;
    fake_console_clear();
    rtl8111_status_cmd();
    CHECK(strstr(fake_console(), "Link: 1000 Mbps full-duplex") != NULL, "status link");
    CHECK(strstr(fake_console(), "RX: 1 ok") != NULL, "status counters");
    CHECK(strstr(fake_console(), "IP: 10.0.2.15 (via DHCP)") != NULL, "status IP");
    fake_ns.driver = NS_DRIVER_E1000E;
    fake_console_clear();
    rtl8111_status_cmd();
    CHECK(strstr(fake_console(), "IP:") == NULL, "no IP line when the stack runs elsewhere");

    rtl_desc *rx_before = g_rtl8111.rx.descs;
    int resets_before = 0;
    for (int i = 0; i < chip.n_events; i++) resets_before += chip.events[i] == EV_RESET_WRITTEN;
    fake_console_clear();
    rtl8111_reset_cmd();
    int resets_after = 0;
    for (int i = 0; i < chip.n_events; i++) resets_after += chip.events[i] == EV_RESET_WRITTEN;
    CHECK(resets_after == resets_before + 1, "reset: chip reset once more");
    /* the reset idles RX (stop) first, then resets the chip */
    int last_reset = -1, prev_reset = -1;
    for (int i = 0; i < chip.n_events; i++)
        if (chip.events[i] == EV_RESET_WRITTEN) { prev_reset = last_reset; last_reset = i; }
    int idle = -1;
    for (int i = prev_reset + 1; i < last_reset; i++)
        if (chip.events[i] == EV_RX_IDLE) idle = i;
    CHECK(prev_reset >= 0 && idle > prev_reset && idle < last_reset,
          "reset: RX idled (stop) before the chip reset");
    CHECK(g_rtl8111.rings_up && g_rtl8111.rx.cur == 0 && g_rtl8111.rx.descs == rx_before,
          "reset: same rings, back at slot 0");
    CHECK(strstr(fake_console(), "up again") != NULL, "reset message");
    fake_rx_inject(&chip, f, 100, 0, 1);
    CHECK(rtl8111_rx_poll(out, sizeof(out), &len) == 1 && len == 100, "frames flow after reset");
}

void ring_tests(void) {
    test_status_and_reset();
    test_stack_wrappers();
    test_phy_sequence();
    test_phy_timeout_reported();
    test_link();
    test_ring_setup(1);
    test_ring_setup(0);
    test_rx_wrap(1);
    test_rx_wrap(0);
    test_rx_drops(1);
    test_rx_drops(0);
    test_rx_off();
    test_8168g();
    test_tx_wrap(1);
    test_tx_wrap(0);
    test_tx_full_and_pad();
    test_tx_kick();
    test_stop();
}
