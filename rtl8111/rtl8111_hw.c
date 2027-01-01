/*
 * rtl8111_hw.c — Realtek RTL8111/8168 Ethernet driver for BootAI
 *
 * Phase 0: PCI probe (skips a NIC a firmware driver already owns), register
 * BAR pick, reset before bus mastering, chip ID from TxConfig, MAC read.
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
      RTL_RXD_LEN_GIG, 1, {0}, RTL_RXCFG_EARLYOFF },
    { RTL_HWREV_8139CPLUS, "RTL8139C+", 0, RTL_TXPOLL_CP,
      RTL_CPCMD_TX_EN | RTL_CPCMD_RX_EN,
      RTL_RXD_LEN_CP, 0, {0}, 0 },
    { 0, "", 0, 0, 0, 0, 0, {0}, 0 }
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

static void print_dec_rtl(UINTN val) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    do {
        buf[--i] = '0' + (int)(val % 10);
        val /= 10;
    } while (val > 0);
    efi_print_ascii(&buf[i]);
}

static void print_hex_n(uint32_t val, int digits) {
    char buf[9];
    for (int i = digits - 1; i >= 0; i--) {
        int n = val & 0xF;
        buf[i] = n < 10 ? '0' + n : 'a' + n - 10;
        val >>= 4;
    }
    buf[digits] = '\0';
    efi_print_ascii(buf);
}

static void print_mac_rtl(const uint8_t *mac) {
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

/* ---- Probe ---- */

#define RTL_PCI_ATTR_IO          0x0100
#define RTL_PCI_ATTR_MEMORY      0x0200
#define RTL_PCI_ATTR_BUS_MASTER  0x0400

static void print_loc(EFI_PCI_IO_PROTOCOL *pci_io) {
    UINTN seg = 0, bus = 0, dev = 0, func = 0;
    pci_io->GetLocation(pci_io, &seg, &bus, &dev, &func);
    print_dec_rtl(bus);
    efi_print_ascii(":");
    print_dec_rtl(dev);
    efi_print_ascii(".");
    print_dec_rtl(func);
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

    /* Decode on, reset, THEN bus master: a legacy PXE ROM may have left the
     * chip with live rings; the reset stops its DMA first. */
    uint64_t decode = d->bar_is_io ? RTL_PCI_ATTR_IO : RTL_PCI_ATTR_MEMORY;
    if (pci_io->Attributes(pci_io, 2 /* Enable */, decode, 0) != EFI_SUCCESS) {
        efi_print_ascii("  rtl8111: failed to enable PCI decode\r\n");
        return EFI_DEVICE_ERROR;
    }
    if (rtl8111_reset() != 0) {
        efi_print_ascii("  rtl8111: reset never completed\r\n");
        return EFI_DEVICE_ERROR;
    }
    if (pci_io->Attributes(pci_io, 2, RTL_PCI_ATTR_BUS_MASTER, 0) != EFI_SUCCESS) {
        efi_print_ascii("  rtl8111: failed to enable bus master\r\n");
        return EFI_DEVICE_ERROR;
    }

    d->txcfg = rtl_rd32(RTL_TXCFG);
    if (rtl8111_chip_lookup(d->txcfg, &d->chip) != 0) {
        efi_print_ascii("  rtl8111: unsupported chip, TxConfig 0x");
        print_hex_n(d->txcfg, 8);
        efi_print_ascii("\r\n");
        return EFI_UNSUPPORTED;
    }

    int zero = 1, ones = 1;
    for (int i = 0; i < 6; i++) {
        d->mac[i] = rtl_rd8(RTL_IDR0 + i);
        if (d->mac[i] != 0x00) zero = 0;
        if (d->mac[i] != 0xFF) ones = 0;
    }
    if (zero || ones) {
        efi_print_ascii("  rtl8111: invalid MAC ");
        print_mac_rtl(d->mac);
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
        print_hex_n(device, 4);
        efi_print_ascii("] at ");
        print_loc(pci_io);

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
        print_hex_n((g_rtl8111.txcfg >> 20) & 0xFCF, 3);
        efi_print_ascii(g_rtl8111.bar_is_io ? ", I/O bar " : ", MMIO bar ");
        print_dec_rtl(g_rtl8111.bar);
        efi_print_ascii("\r\n  rtl8111: MAC ");
        print_mac_rtl(g_rtl8111.mac);
        efi_print_ascii("\r\n  rtl8111: reset OK\r\n");
    }

    gBS->FreePool(handles);
    return g_rtl8111_found ? EFI_SUCCESS : result;
}

/* ---- Status ---- */

int rtl8111_is_found(void) {
    return g_rtl8111_found;
}

void rtl8111_get_mac(uint8_t *mac) {
    for (int i = 0; i < 6; i++)
        mac[i] = g_rtl8111.mac[i];
}

void rtl8111_status_cmd(void) {
    if (!g_rtl8111_found) {
        if (rtl8111_probe() != EFI_SUCCESS)
            efi_print_ascii("  rtl8111: no Realtek Ethernet found\r\n");
        return;
    }
    efi_print_ascii("  rtl8111: ");
    efi_print_ascii(g_rtl8111.chip.name);
    efi_print_ascii(" at ");
    print_loc(g_rtl8111.pci_io);
    efi_print_ascii(", MAC ");
    print_mac_rtl(g_rtl8111.mac);
    efi_print_ascii("\r\n");
}
