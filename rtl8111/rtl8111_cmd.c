/*
 * rtl8111_cmd.c — REPL commands for the rtl8111 driver
 *
 *   rtl8111        status (probes first if no NIC was found yet)
 *   rtl8111 poll   print received frames until a key is pressed
 *   rtl8111 arp    send one gratuitous ARP broadcast
 *   rtl8111 dump   chip registers, PHY registers, ring state, counters
 *   rtl8111 reset  stop, reset and bring the NIC up again
 */

#include "rtl8111_internal.h"
#include "../efi/ns_net.h"

static int need_nic(void) {
    if (g_rtl8111_found && g_rtl8111.rings_up)
        return 1;
    efi_print_ascii("  rtl8111: no Realtek NIC up. Run 'rtl8111' first.\r\n");
    return 0;
}

static void kv(const char *k, uint32_t v, int digits) {
    efi_print_ascii(k);
    efi_print_ascii("0x");
    rtl_print_hex(v, digits);
}

void rtl8111_status_cmd(void) {
    if (!g_rtl8111_found) {
        if (rtl8111_probe() != EFI_SUCCESS)
            efi_print_ascii("  rtl8111: no Realtek Ethernet found\r\n");
        return;
    }
    rtl8111_dev *d = &g_rtl8111;
    efi_print_ascii("  rtl8111: ");
    efi_print_ascii(d->chip.name);
    efi_print_ascii(" at ");
    rtl_print_loc(d->pci_io);
    efi_print_ascii(", MAC ");
    rtl_print_mac(d->mac);
    efi_print_ascii("\r\n  Link: ");
    if (d->rings_up && rtl8111_link_check()) {
        rtl_print_dec(d->link_speed);
        efi_print_ascii(d->link_fdx ? " Mbps full-duplex" : " Mbps half-duplex");
    } else {
        efi_print_ascii("down");
    }
    efi_print_ascii("\r\n  RX: ");
    rtl_print_dec(d->cnt.rx_ok);
    efi_print_ascii(" ok, ");
    rtl_print_dec(d->cnt.rx_drop_err + d->cnt.rx_drop_frag);
    efi_print_ascii(" dropped; TX: ");
    rtl_print_dec(d->cnt.tx_ok);
    efi_print_ascii(" ok, ");
    rtl_print_dec(d->cnt.tx_err + d->cnt.tx_full);
    efi_print_ascii(" failed\r\n");
    if (ns_get_state()->driver == NS_DRIVER_RTL8111 && ns_is_ready()) {
        uint8_t ip[4];
        ns_get_ip(ip);
        efi_print_ascii("  IP: ");
        for (int i = 0; i < 4; i++) {
            if (i) efi_print_ascii(".");
            rtl_print_dec(ip[i]);
        }
        efi_print_ascii(" (via DHCP)\r\n");
    }
}

void rtl8111_reset_cmd(void) {
    if (!g_rtl8111_found) {
        efi_print_ascii("  rtl8111: no Realtek NIC found\r\n");
        return;
    }
    efi_print_ascii("  rtl8111: resetting...\r\n");
    if (rtl8111_reinit() == 0)
        efi_print_ascii("  rtl8111: up again\r\n");
}

void rtl8111_poll_cmd(void) {
    if (!need_nic()) return;
    efi_print_ascii("  rtl8111: polling for frames (press any key to stop)...\r\n");
    uint8_t frame[RTL8111_BUF_SIZE];
    int len = 0;
    uint32_t count = 0;
    for (;;) {
        if (rtl8111_rx_poll(frame, (int)sizeof(frame), &len)) {
            count++;
            efi_print_ascii("  RX #");
            rtl_print_dec(count);
            efi_print_ascii(": ");
            rtl_print_dec((UINTN)len);
            efi_print_ascii(" bytes");
            if (len >= 14) {
                uint16_t et = (uint16_t)(((uint16_t)frame[12] << 8) | frame[13]);
                efi_print_ascii(", ethertype=0x");
                rtl_print_hex(et, 4);
                if (et == 0x0800) efi_print_ascii(" (IPv4)");
                else if (et == 0x0806) efi_print_ascii(" (ARP)");
                else if (et == 0x86DD) efi_print_ascii(" (IPv6)");
                efi_print_ascii(", src=");
                rtl_print_mac(&frame[6]);
            }
            efi_print_ascii("\r\n");
        }
        EFI_INPUT_KEY key;
        if (efi_read_key(&key) == EFI_SUCCESS)
            break;
        gBS->Stall(1000);
    }
    efi_print_ascii("  rtl8111: stopped. ");
    rtl_print_dec(count);
    efi_print_ascii(" frames received.\r\n");
}

void rtl8111_arp_cmd(void) {
    if (!need_nic()) return;
    /* ARP request, sender = our MAC, IPs 0.0.0.0 (no lease needed) */
    uint8_t arp[28];
    arp[0] = 0x00; arp[1] = 0x01;          /* Ethernet */
    arp[2] = 0x08; arp[3] = 0x00;          /* IPv4 */
    arp[4] = 6;    arp[5] = 4;
    arp[6] = 0x00; arp[7] = 0x01;          /* request */
    for (int i = 0; i < 6; i++) arp[8 + i] = g_rtl8111.mac[i];
    for (int i = 14; i < 28; i++) arp[i] = 0;
    uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    if (rtl8111_send(bcast, 0x0806, arp, 28) != 0) {
        efi_print_ascii("  rtl8111: ARP send failed (ring full or NIC down)\r\n");
        return;
    }
    /* Wait up to 10 ms for the chip to hand the slot back */
    for (int i = 0; i < 1000 && g_rtl8111.tx.used > 0; i++) {
        gBS->Stall(10);
        rtl8111_tx_reclaim();
    }
    efi_print_ascii(g_rtl8111.tx.used ? "  rtl8111: ARP queued, not yet sent\r\n"
                                      : "  rtl8111: ARP sent (28 bytes, src=");
    if (!g_rtl8111.tx.used) {
        rtl_print_mac(g_rtl8111.mac);
        efi_print_ascii(")\r\n");
    }
}

void rtl8111_dump_cmd(void) {
    if (!g_rtl8111_found) {
        efi_print_ascii("  rtl8111: no Realtek NIC found\r\n");
        return;
    }
    rtl8111_dev *d = &g_rtl8111;
    kv("  CMD=", rtl_rd8(RTL_CMD), 2);
    kv(" CPCMD=", rtl_rd16(RTL_CPCMD), 4);
    kv(" IMR=", rtl_rd16(RTL_IMR), 4);
    kv(" ISR=", rtl_rd16(RTL_ISR), 4);
    kv("\r\n  TXCFG=", rtl_rd32(RTL_TXCFG), 8);
    kv(" RXCFG=", rtl_rd32(RTL_RXCFG), 8);
    kv("\r\n  RXDESC=", rtl_rd32(RTL_RXDESC_LO), 8);
    kv(" TXDESC=", rtl_rd32(RTL_TXDESC_LO), 8);
    if (d->chip.gig) {
        kv("\r\n  PHYSTAT=", rtl_rd8(RTL_PHYSTAT), 2);
        uint16_t v = 0;
        static const uint8_t regs[4] = { MII_BMCR, MII_BMSR, MII_ANAR, MII_GTCR };
        static const char names[4][7] = { " BMCR=", " BMSR=", " ANAR=", " GTCR=" };
        for (int i = 0; i < 4; i++) {
            v = 0;
            int r = rtl8111_phy_read(regs[i], &v);
            kv(names[i], r == 0 ? v : 0xFFFF, 4);
        }
    } else {
        kv("\r\n  BMCR=", rtl_rd16(RTL_BMCR_8139), 4);
        kv(" BMSR=", rtl_rd16(RTL_BMSR_8139), 4);
    }
    efi_print_ascii("\r\n  rx.cur=");
    rtl_print_dec(d->rx.cur);
    efi_print_ascii(" tx.prod=");
    rtl_print_dec(d->tx.prod);
    efi_print_ascii(" tx.cons=");
    rtl_print_dec(d->tx.cons);
    efi_print_ascii(" tx.used=");
    rtl_print_dec(d->tx.used);
    efi_print_ascii("\r\n  rx ok/err/frag=");
    rtl_print_dec(d->cnt.rx_ok);
    efi_print_ascii("/");
    rtl_print_dec(d->cnt.rx_drop_err);
    efi_print_ascii("/");
    rtl_print_dec(d->cnt.rx_drop_frag);
    efi_print_ascii(" tx ok/err/full=");
    rtl_print_dec(d->cnt.tx_ok);
    efi_print_ascii("/");
    rtl_print_dec(d->cnt.tx_err);
    efi_print_ascii("/");
    rtl_print_dec(d->cnt.tx_full);
    efi_print_ascii("\r\n");
}
