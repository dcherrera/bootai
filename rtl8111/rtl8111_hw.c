/*
 * rtl8111_hw.c — Realtek RTL8111/8168 Ethernet driver for BootAI
 *
 * Phase 0: PCI probe (skips a NIC a firmware driver already owns), register
 * BAR pick, reset before bus mastering, chip ID from TxConfig, MAC read.
 * Phase 1: PHY access (PHYAR), PHY wake + autonegotiation, link state.
 * Phase 4: re-init (rtl8111 reset).
 *
 * Reference: OpenBSD sys/dev/ic/re.c (init order, per-chip flags).
 * Drives the 8168E-VL (PCIe gigabit, the tested target) and the 8139C+ (QEMU rtl8139).
 */

#include "rtl8111_internal.h"

/* PCI IO Protocol GUID: defined in iwn_pci.c, declared extern in efi.h */

rtl8111_dev g_rtl8111;
int g_rtl8111_found = 0;

/* ---- Chip table ---- */

static const rtl8111_chip rtl8111_chips[] = {
    { RTL_HWREV_8168E_VL, "RTL8168E-VL", 1, RTL_TXPOLL_GIG,
      RTL_CPCMD_TX_EN | RTL_CPCMD_PCI_MRW | RTL_CPCMD_RX_CSUM | RTL_CPCMD_MACSTAT_DIS,
      RTL_RXD_LEN_GIG, 1, 0, {0}, RTL_RXCFG_EARLYOFF },
    { RTL_HWREV_8168G, "RTL8168G/8111G", 1, RTL_TXPOLL_GIG,
      RTL_CPCMD_TX_EN | RTL_CPCMD_PCI_MRW | RTL_CPCMD_RX_CSUM | RTL_CPCMD_MACSTAT_DIS,
      RTL_RXD_LEN_GIG, 1, 1, {0}, RTL_RXCFG_EARLYOFFV2 },
    { RTL_HWREV_8139CPLUS, "RTL8139C+", 0, RTL_TXPOLL_CP,
      RTL_CPCMD_TX_EN | RTL_CPCMD_RX_EN,
      RTL_RXD_LEN_CP, 0, 0, {0}, 0 },
    { 0, "", 0, 0, 0, 0, 0, 0, {0}, 0 }
};

int rtl8111_chip_lookup(uint32_t txcfg, rtl8111_chip *out) {
    uint32_t rev = txcfg & RTL_TXCFG_HWREV_MASK;
    for (const rtl8111_chip *c = rtl8111_chips; c->hwrev != 0; c++) {
        if (c->hwrev == rev) {
            *out = *c;
            return 0;
        }
    }
    return -1;
}

/* ---- BAR pick: 64-bit MMIO at 0x18, else MMIO at 0x14, else I/O at 0x10 ---- */

int rtl8111_pick_bar(uint32_t bar0, uint32_t bar1, uint32_t bar2, uint32_t bar2_hi,
                     uint8_t *bar, uint8_t *is_io) {
    /* bit 0 = I/O space; bits 2:1 = memory type (2 = 64-bit) */
    if (!(bar2 & 1) && (((bar2 & ~0xFu) != 0) || (((bar2 >> 1) & 3) == 2 && bar2_hi != 0))) {
        *bar = 2;
        *is_io = 0;
        return 0;
    }
    if (!(bar1 & 1) && (bar1 & ~0xFu) != 0) {
        *bar = 1;
        *is_io = 0;
        return 0;
    }
    if ((bar0 & 1) && (bar0 & ~0x3u) != 0) {
        *bar = 0;
        *is_io = 1;
        return 0;
    }
    return -1;
}

/* ---- Register access (PCI IO Protocol) ---- */

static void rtl_access(int write, EFI_PCI_IO_PROTOCOL_WIDTH w, uint32_t reg, void *val) {
    EFI_PCI_IO_PROTOCOL *p = g_rtl8111.pci_io;
    EFI_PCI_IO_PROTOCOL_ACCESS *a = g_rtl8111.bar_is_io ? &p->Io : &p->Mem;
    if (write)
        a->Write(p, w, g_rtl8111.bar, reg, 1, val);
    else
        a->Read(p, w, g_rtl8111.bar, reg, 1, val);
}

uint8_t  rtl_rd8(uint32_t reg)  { uint8_t v = 0;  rtl_access(0, EfiPciIoWidthUint8,  reg, &v); return v; }
uint16_t rtl_rd16(uint32_t reg) { uint16_t v = 0; rtl_access(0, EfiPciIoWidthUint16, reg, &v); return v; }
uint32_t rtl_rd32(uint32_t reg) { uint32_t v = 0; rtl_access(0, EfiPciIoWidthUint32, reg, &v); return v; }
void rtl_wr8(uint32_t reg, uint8_t val)   { rtl_access(1, EfiPciIoWidthUint8,  reg, &val); }
void rtl_wr16(uint32_t reg, uint16_t val) { rtl_access(1, EfiPciIoWidthUint16, reg, &val); }
void rtl_wr32(uint32_t reg, uint32_t val) { rtl_access(1, EfiPciIoWidthUint32, reg, &val); }

/* ---- Print helpers (print_hex8 from iwn_hw.c) ---- */

extern void print_hex8(uint8_t val);

void rtl_print_dec(UINTN val) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    do {
        buf[--i] = '0' + (int)(val % 10);
        val /= 10;
    } while (val > 0);
    efi_print_ascii(&buf[i]);
}

void rtl_print_hex(uint32_t val, int digits) {
    char buf[9];
    for (int i = digits - 1; i >= 0; i--) {
        int n = val & 0xF;
        buf[i] = n < 10 ? '0' + n : 'a' + n - 10;
        val >>= 4;
    }
    buf[digits] = '\0';
    efi_print_ascii(buf);
}

void rtl_print_mac(const uint8_t *mac) {
    for (int i = 0; i < 6; i++) {
        if (i > 0) efi_print_ascii(":");
        print_hex8(mac[i]);
    }
}

/* ---- Reset ---- */

int rtl8111_reset(void) {
    rtl_wr8(RTL_CMD, RTL_CMD_RESET);
    for (int i = 0; i < 1000; i++) {
        gBS->Stall(10);
        if (!(rtl_rd8(RTL_CMD) & RTL_CMD_RESET))
            return 0;
    }
    return -1;
}

/* ---- Ownership: a firmware driver (UNDI, BiosSnp16) that opened PciIo
 * BY_DRIVER owns the NIC; one owner per NIC, so we leave it alone. ---- */

typedef struct {
    EFI_HANDLE AgentHandle;
    EFI_HANDLE ControllerHandle;
    uint32_t   Attributes;
    uint32_t   OpenCount;
} rtl_open_info;

typedef EFI_STATUS (EFIAPI *rtl_open_info_fn)(EFI_HANDLE Handle, EFI_GUID *Protocol,
                                              rtl_open_info **Entries, UINTN *Count);

#define RTL_OPEN_BY_DRIVER  0x10
#define RTL_OPEN_EXCLUSIVE  0x20

static int rtl8111_owned_by_driver(EFI_HANDLE h) {
    rtl_open_info_fn fn = (rtl_open_info_fn)gBS->OpenProtocolInformation;
    rtl_open_info *e = 0;
    UINTN n = 0;
    if (!fn || fn(h, &gEfiPciIoProtocolGuid, &e, &n) != EFI_SUCCESS)
        return 0;
    int owned = 0;
    for (UINTN i = 0; i < n; i++)
        if (e[i].Attributes & (RTL_OPEN_BY_DRIVER | RTL_OPEN_EXCLUSIVE))
            owned = 1;
    if (e) gBS->FreePool(e);
    return owned;
}

/* ---- PHY access (8168: PHYAR at 0x60) ---- */

int rtl8111_phy_read(uint32_t reg, uint16_t *val) {
    rtl_wr32(RTL_PHYAR, reg << RTL_PHYAR_REG_SHIFT);
    for (int i = 0; i < 1000; i++) {
        uint32_t v = rtl_rd32(RTL_PHYAR);
        if (v & RTL_PHYAR_FLAG) {        /* read: flag set = data ready */
            gBS->Stall(20);
            *val = (uint16_t)(v & RTL_PHYAR_DATA_MASK);
            return 0;
        }
        gBS->Stall(25);
    }
    return -1;
}

int rtl8111_phy_write(uint32_t reg, uint16_t val) {
    rtl_wr32(RTL_PHYAR, RTL_PHYAR_FLAG | (reg << RTL_PHYAR_REG_SHIFT) | val);
    for (int i = 0; i < 1000; i++) {
        if (!(rtl_rd32(RTL_PHYAR) & RTL_PHYAR_FLAG)) {  /* write: flag clear = done */
            gBS->Stall(20);
            return 0;
        }
        gBS->Stall(25);
    }
    return -1;
}

/* Wake the PHY, reset it, advertise 10/100/1000 + pause, restart autoneg */
void rtl8111_phy_start(void) {
    if (!g_rtl8111.chip.gig) {
        rtl_wr16(RTL_BMCR_8139, BMCR_AUTOEN | BMCR_RESTART_AN);
        return;
    }
    int bad = 0;
    bad |= rtl8111_phy_write(MII_PAGE_SEL, 0);
    bad |= rtl8111_phy_write(MII_RTL_PWR, 0);
    bad |= rtl8111_phy_write(MII_BMCR, BMCR_RESET);
    uint16_t bmcr = BMCR_RESET;
    for (int i = 0; i < 100 && (bmcr & BMCR_RESET); i++) {
        gBS->Stall(1000);
        if (rtl8111_phy_read(MII_BMCR, &bmcr) != 0) { bad = -1; break; }
    }
    if (bmcr & BMCR_RESET) bad = -1;
    bad |= rtl8111_phy_write(MII_ANAR, ANAR_CSMA | ANAR_10_HD | ANAR_10_FD | ANAR_100_HD |
                                        ANAR_100_FD | ANAR_PAUSE | ANAR_PAUSE_ASYM);
    bad |= rtl8111_phy_write(MII_GTCR, GTCR_1000_HD | GTCR_1000_FD);
    bad |= rtl8111_phy_write(MII_BMCR, BMCR_AUTOEN | BMCR_RESTART_AN);
    if (bad)
        efi_print_ascii("  rtl8111: PHY access timed out\r\n");
}

int rtl8111_link_check(void) {
    rtl8111_dev *d = &g_rtl8111;
    if (d->chip.gig) {
        uint8_t st = rtl_rd8(RTL_PHYSTAT);
        d->link_up = (st & RTL_PHYSTAT_LINK) != 0;
        d->link_speed = (st & RTL_PHYSTAT_1000) ? 1000 : (st & RTL_PHYSTAT_100) ? 100 : 10;
        d->link_fdx = (st & RTL_PHYSTAT_FDX) != 0;
    } else {
        uint16_t bmsr = rtl_rd16(RTL_BMSR_8139);
        uint16_t bmcr = rtl_rd16(RTL_BMCR_8139);
        d->link_up = (bmsr & BMSR_LINK) != 0;
        d->link_speed = (rtl_rd8(RTL_MSR_8139) & RTL_MSR_SPEED10) ? 10 : 100;
        d->link_fdx = (bmcr & BMCR_FDX) != 0;
    }
    if (!d->link_up) d->link_speed = 0;
    return d->link_up;
}

void rtl8111_wait_link(void) {
    efi_print_ascii("  rtl8111: waiting for link");
    for (int i = 0; i < 50; i++) {
        if (rtl8111_link_check()) {
            efi_print_ascii(" UP ");
            rtl_print_dec(g_rtl8111.link_speed);
            efi_print_ascii(g_rtl8111.link_fdx ? " Mbps full-duplex\r\n" : " Mbps half-duplex\r\n");
            return;
        }
        gBS->Stall(100000);
        efi_print_ascii(".");
    }
    efi_print_ascii(" NO LINK (no cable?)\r\n");
}

/* ---- Probe ---- */

#define RTL_PCI_ATTR_IO          0x0100
#define RTL_PCI_ATTR_MEMORY      0x0200
#define RTL_PCI_ATTR_BUS_MASTER  0x0400

#define RTL_PCI_STATUS_CAPLIST   0x10     /* config 0x06 */
#define RTL_PCI_CAP_PTR          0x34
#define RTL_PCI_CAP_PCIE         0x10
#define RTL_PCIE_LNKCTL          0x10     /* from the PCIe capability */
#define RTL_PCIE_LNKCTL_ASPM     0x0003   /* L0s | L1 */
#define RTL_PCIE_LNKCTL_CLKPM    0x0100   /* enable clock power management */

int rtl8111_aspm_off(EFI_PCI_IO_PROTOCOL *pci_io, uint16_t *before, uint16_t *after) {
    uint16_t status = 0;
    uint8_t  ptr = 0;
    *before = *after = 0xFFFF;
    pci_io->Pci.Read(pci_io, EfiPciIoWidthUint16, 0x06, 1, &status);
    if (!(status & RTL_PCI_STATUS_CAPLIST))
        return -1;
    pci_io->Pci.Read(pci_io, EfiPciIoWidthUint8, RTL_PCI_CAP_PTR, 1, &ptr);
    for (int hops = 0; hops < 48 && ptr >= 0x40; hops++) {
        uint8_t id = 0, next = 0;
        ptr &= 0xFC;
        pci_io->Pci.Read(pci_io, EfiPciIoWidthUint8, ptr, 1, &id);
        pci_io->Pci.Read(pci_io, EfiPciIoWidthUint8, ptr + 1u, 1, &next);
        if (id == RTL_PCI_CAP_PCIE) {
            uint16_t v = 0;
            pci_io->Pci.Read(pci_io, EfiPciIoWidthUint16, ptr + RTL_PCIE_LNKCTL, 1, &v);
            *before = v;
            v = (uint16_t)(v & ~(RTL_PCIE_LNKCTL_ASPM | RTL_PCIE_LNKCTL_CLKPM));
            pci_io->Pci.Write(pci_io, EfiPciIoWidthUint16, ptr + RTL_PCIE_LNKCTL, 1, &v);
            pci_io->Pci.Read(pci_io, EfiPciIoWidthUint16, ptr + RTL_PCIE_LNKCTL, 1, after);
            return 0;
        }
        ptr = next;
    }
    return -1;
}

void rtl_print_loc(EFI_PCI_IO_PROTOCOL *pci_io) {
    UINTN seg = 0, bus = 0, dev = 0, func = 0;
    pci_io->GetLocation(pci_io, &seg, &bus, &dev, &func);
    rtl_print_dec(bus);
    efi_print_ascii(":");
    rtl_print_dec(dev);
    efi_print_ascii(".");
    rtl_print_dec(func);
}

/* Bring up one matched NIC. EFI_SUCCESS = usable. */
static EFI_STATUS rtl8111_attach(EFI_PCI_IO_PROTOCOL *pci_io, uint16_t device_id) {
    uint32_t bars[4] = {0, 0, 0, 0};
    pci_io->Pci.Read(pci_io, EfiPciIoWidthUint32, RTL_PCI_BAR0, 4, bars);

    rtl8111_dev *d = &g_rtl8111;
    d->pci_io = pci_io;
    d->device_id = device_id;
    if (rtl8111_pick_bar(bars[0], bars[1], bars[2], bars[3], &d->bar, &d->bar_is_io) != 0) {
        efi_print_ascii("  rtl8111: no usable register BAR\r\n");
        return EFI_UNSUPPORTED;
    }

    /* Decode on, idle + reset, THEN bus master: a legacy PXE ROM, iPXE or a
     * BootAI before a warm reset may have left the chip with live rings; it
     * is stopped and reset before we let it master the bus. */
    uint64_t decode = d->bar_is_io ? RTL_PCI_ATTR_IO : RTL_PCI_ATTR_MEMORY;
    if (pci_io->Attributes(pci_io, 2 /* Enable */, decode, 0) != EFI_SUCCESS) {
        efi_print_ascii("  rtl8111: failed to enable PCI decode\r\n");
        return EFI_DEVICE_ERROR;
    }

    /* TxConfig's revision bits read the same before a reset: know the chip
     * first, so the stop follows its rules and an unknown chip is left alone */
    d->txcfg = rtl_rd32(RTL_TXCFG);
    if (rtl8111_chip_lookup(d->txcfg, &d->chip) != 0) {
        efi_print_ascii("  rtl8111: unsupported chip, TxConfig 0x");
        rtl_print_hex(d->txcfg, 8);
        efi_print_ascii("\r\n");
        return EFI_UNSUPPORTED;
    }

    /* What the last owner left (in /api/log): engines, filter, rings */
    efi_print_ascii("  rtl8111: found CMD 0x");
    rtl_print_hex(rtl_rd8(RTL_CMD), 2);
    efi_print_ascii(" RXCFG 0x");
    rtl_print_hex(rtl_rd32(RTL_RXCFG), 8);
    efi_print_ascii(" ISR 0x");
    rtl_print_hex(rtl_rd16(RTL_ISR), 4);
    efi_print_ascii(" RX ring 0x");
    rtl_print_hex(rtl_rd32(RTL_RXDESC_LO), 8);
    efi_print_ascii(" TX ring 0x");
    rtl_print_hex(rtl_rd32(RTL_TXDESC_LO), 8);
    efi_print_ascii("\r\n");

    rtl8111_stop();
    if (rtl8111_reset() != 0) {
        efi_print_ascii("  rtl8111: reset never completed\r\n");
        return EFI_DEVICE_ERROR;
    }
    /* ASPM L0s/L1 stalls DMA on many 8168s: off before bus mastering */
    rtl8111_aspm_off(pci_io, &d->lnkctl_before, &d->lnkctl_after);
    if (pci_io->Attributes(pci_io, 2, RTL_PCI_ATTR_BUS_MASTER, 0) != EFI_SUCCESS) {
        efi_print_ascii("  rtl8111: failed to enable bus master\r\n");
        return EFI_DEVICE_ERROR;
    }

    int zero = 1, ones = 1;
    for (int i = 0; i < 6; i++) {
        d->mac[i] = rtl_rd8(RTL_IDR0 + i);
        if (d->mac[i] != 0x00) zero = 0;
        if (d->mac[i] != 0xFF) ones = 0;
    }
    if (zero || ones) {
        efi_print_ascii("  rtl8111: invalid MAC ");
        rtl_print_mac(d->mac);
        efi_print_ascii("\r\n");
        return EFI_DEVICE_ERROR;
    }

    /* Polled driver: no interrupts */
    rtl_wr16(RTL_IMR, 0);
    rtl_wr16(RTL_ISR, 0xFFFF);
    return EFI_SUCCESS;
}

EFI_STATUS rtl8111_probe(void) {
    UINTN count = 0;
    EFI_HANDLE *handles = 0;
    EFI_STATUS status = gBS->LocateHandleBuffer(2 /* ByProtocol */, &gEfiPciIoProtocolGuid,
                                                0, &count, &handles);
    if (status != EFI_SUCCESS || count == 0)
        return EFI_NOT_FOUND;

    EFI_STATUS result = EFI_NOT_FOUND;
    g_rtl8111_found = 0;

    for (UINTN i = 0; i < count && !g_rtl8111_found; i++) {
        EFI_PCI_IO_PROTOCOL *pci_io = 0;
        if (gBS->HandleProtocol(handles[i], &gEfiPciIoProtocolGuid, (void **)&pci_io) != EFI_SUCCESS)
            continue;

        uint16_t vendor = 0, device = 0;
        pci_io->Pci.Read(pci_io, EfiPciIoWidthUint16, 0x00, 1, &vendor);
        pci_io->Pci.Read(pci_io, EfiPciIoWidthUint16, 0x02, 1, &device);
        if (vendor != RTL_VENDOR_REALTEK ||
            (device != RTL_DEVICE_8168 && device != RTL_DEVICE_8139))
            continue;

        efi_print_ascii("  rtl8111: [10ec:");
        rtl_print_hex(device, 4);
        efi_print_ascii("] at ");
        rtl_print_loc(pci_io);

        if (rtl8111_owned_by_driver(handles[i])) {
            efi_print_ascii(" owned by a firmware driver, skipped\r\n");
            continue;
        }
        efi_print_ascii("\r\n");

        result = rtl8111_attach(pci_io, device);
        if (result != EFI_SUCCESS)
            continue;

        g_rtl8111_found = 1;
        efi_print_ascii("  rtl8111: ");
        efi_print_ascii(g_rtl8111.chip.name);
        efi_print_ascii(" XID ");
        rtl_print_hex((g_rtl8111.txcfg >> 20) & 0xFCF, 3);
        efi_print_ascii(g_rtl8111.bar_is_io ? ", I/O bar " : ", MMIO bar ");
        rtl_print_dec(g_rtl8111.bar);
        efi_print_ascii("\r\n  rtl8111: MAC ");
        rtl_print_mac(g_rtl8111.mac);
        efi_print_ascii("\r\n  rtl8111: reset OK\r\n");
        if (g_rtl8111.lnkctl_before != 0xFFFF) {
            efi_print_ascii("  rtl8111: PCIe ASPM off (LnkCtl 0x");
            rtl_print_hex(g_rtl8111.lnkctl_before, 4);
            efi_print_ascii(" -> 0x");
            rtl_print_hex(g_rtl8111.lnkctl_after, 4);
            efi_print_ascii(")\r\n");
        }

        rtl8111_phy_start();
        if (rtl8111_rings_start() != 0) {
            efi_print_ascii("  rtl8111: ring allocation failed\r\n");
        } else {
            efi_print_ascii("  rtl8111: RX/TX rings ready (64+64 descs, 2048B bufs)\r\n");
            rtl8111_wait_link();
        }
    }

    gBS->FreePool(handles);
    return g_rtl8111_found ? EFI_SUCCESS : result;
}


int rtl8111_is_found(void) {
    return g_rtl8111_found;
}

void rtl8111_get_mac(uint8_t *mac) {
    for (int i = 0; i < 6; i++)
        mac[i] = g_rtl8111.mac[i];
}

/* Stop, reset and bring the NIC up again on the same rings. 0 = up. */
int rtl8111_reinit(void) {
    if (!g_rtl8111_found)
        return -1;
    rtl8111_stop();
    if (rtl8111_reset() != 0) {
        efi_print_ascii("  rtl8111: reset never completed\r\n");
        return -1;
    }
    rtl_wr16(RTL_IMR, 0);
    rtl_wr16(RTL_ISR, 0xFFFF);
    rtl8111_phy_start();
    if (rtl8111_rings_start() != 0) {
        efi_print_ascii("  rtl8111: ring allocation failed\r\n");
        return -1;
    }
    rtl8111_wait_link();
    return 0;
}

/* Before ResetSystem: no DMA into memory the next boot owns. RX idle, engines
 * stopped, chip reset (rings and filter gone), interrupts off, bus master off. */
void rtl8111_shutdown(void) {
    if (!g_rtl8111_found)
        return;
    rtl8111_stop();
    rtl8111_reset();
    rtl_wr16(RTL_IMR, 0);
    rtl_wr16(RTL_ISR, 0xFFFF);
    g_rtl8111.pci_io->Attributes(g_rtl8111.pci_io, 3 /* Disable */, RTL_PCI_ATTR_BUS_MASTER, 0);
}
