/*
 * fake_chip.c — host fake of gBS, EFI_PCI_IO_PROTOCOL and a Realtek register file
 */

#include "fake_chip.h"
#include "../../../efi/ns_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Globals the driver links against ---- */

EFI_GUID gEfiPciIoProtocolGuid = { 0x4cf5b200, 0x68b8, 0x4ca5,
                                   { 0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a } };
static EFI_BOOT_SERVICES fake_bs;
EFI_BOOT_SERVICES *gBS = &fake_bs;

static char console[16384];
static size_t console_len;

void efi_print_ascii(const char *s) {
    size_t n = strlen(s);
    if (console_len + n >= sizeof(console)) n = sizeof(console) - 1 - console_len;
    memcpy(console + console_len, s, n);
    console_len += n;
    console[console_len] = '\0';
}

void print_hex8(uint8_t v) {
    char b[3] = { "0123456789abcdef"[v >> 4], "0123456789abcdef"[v & 15], 0 };
    efi_print_ascii(b);
}

EFI_STATUS efi_read_key(EFI_INPUT_KEY *key) { (void)key; return EFI_SUCCESS; }

/* ns_* stack stubs (status shows the IP when the stack runs over this NIC) */
ns_state fake_ns;
ns_state *ns_get_state(void) { return &fake_ns; }
int ns_is_ready(void) { return fake_ns.ip_ready; }
void ns_get_ip(uint8_t *ip) { memcpy(ip, fake_ns.ip, 4); }

void fake_console_clear(void) { console_len = 0; console[0] = '\0'; }
const char *fake_console(void) { return console; }

/* ---- Chip register model ---- */

static fake_chip *as_chip(EFI_PCI_IO_PROTOCOL *p) { return (fake_chip *)p; }

static void log_event(fake_chip *c, int ev) {
    if (c->n_events < FAKE_MAX_EVENTS) c->events[c->n_events++] = ev;
}

int fake_event_index(const fake_chip *c, int ev) {
    for (int i = 0; i < c->n_events; i++)
        if (c->events[i] == ev) return i;
    return -1;
}

static int width_bytes(EFI_PCI_IO_PROTOCOL_WIDTH w) { return 1 << (int)w; }

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put32(uint8_t *p, uint32_t v);

/* ---- PHYAR: write op (flag set) or read op (flag clear); flag flips later ---- */

static void phyar_write(fake_chip *c, uint32_t v) {
    uint32_t reg = (v >> 16) & 0x1F;
    if (v & RTL_PHYAR_FLAG) {
        uint16_t val = (uint16_t)v;
        if (c->n_phy_log < 64) {
            c->phy_log[c->n_phy_log][0] = (uint16_t)reg;
            c->phy_log[c->n_phy_log][1] = val;
            c->n_phy_log++;
        }
        c->phy[reg] = val;
        if (reg == 0 && (val & BMCR_RESET)) c->bmcr_reset_reads = 2;
    }
    c->phy_pending = c->phy_busy_reads;
}

static uint32_t phyar_read(fake_chip *c) {
    uint32_t v = get32(&c->regs[RTL_PHYAR]);
    if (c->phy_busy_reads < 0) return v;           /* never completes */
    if (c->phy_pending > 0) { c->phy_pending--; return v; }
    uint32_t reg = (v >> 16) & 0x1F;
    if (v & RTL_PHYAR_FLAG) {
        v &= ~RTL_PHYAR_FLAG;                        /* write done */
    } else {
        if (reg == 0 && (c->phy[0] & BMCR_RESET) && --c->bmcr_reset_reads <= 0)
            c->phy[0] &= (uint16_t)~BMCR_RESET;
        v = RTL_PHYAR_FLAG | (reg << 16) | c->phy[reg];  /* read data ready */
    }
    put32(&c->regs[RTL_PHYAR], v);
    return v;
}

/* ---- DMA ---- */

static void *dma_ptr(uint32_t lo, uint32_t hi) {
    return (void *)(uintptr_t)(((uint64_t)hi << 32) | lo);
}

rtl_desc *fake_rx_ring(fake_chip *c) {
    return dma_ptr(get32(&c->regs[RTL_RXDESC_LO]), get32(&c->regs[RTL_RXDESC_HI]));
}

rtl_desc *fake_tx_ring(fake_chip *c) {
    return dma_ptr(get32(&c->regs[RTL_TXDESC_LO]), get32(&c->regs[RTL_TXDESC_HI]));
}

int fake_rx_inject(fake_chip *c, const uint8_t *frame, int len, uint32_t stat_8139, int sofeof) {
    if (!(c->regs[RTL_CMD] & RTL_CMD_RX_EN) || (get32(&c->regs[RTL_RXCFG]) & RTL_RXCFG_ACCEPT_MASK) == 0)
        return -1;
    if (c->gig && (get32(&c->regs[RTL_MISC]) & RTL_MISC_RXDV_GATE))   /* 8168G: RX DMA gated off */
        return -1;
    rtl_desc *d = &fake_rx_ring(c)[c->rx_idx];
    uint32_t st = d->cmdstat;
    if (!(st & RTL_DESC_OWN)) { c->rx_missed++; return -1; }
    uint32_t buflen = st & RTL_RXD_BUFLEN_MASK;
    int total = len + 4;
    if ((uint32_t)total > buflen) total = (int)buflen;
    uint8_t *buf = dma_ptr(d->addr_lo, d->addr_hi);
    memcpy(buf, frame, (size_t)(total < len ? total : len));
    if (total > len) memset(buf + len, 0xC5, (size_t)(total - len));   /* CRC bytes */
    uint32_t out = (st & RTL_DESC_EOR) | (uint32_t)total;
    if (sofeof) out |= RTL_DESC_SOF | RTL_DESC_EOF;
    out |= c->gig ? (stat_8139 << 1) : stat_8139;
    d->cmdstat = out;                                   /* OWN cleared */
    c->rx_idx = (st & RTL_DESC_EOR) ? 0 : c->rx_idx + 1;
    return 0;
}

void fake_tx_run(fake_chip *c) {
    if (c->tx_paused || !(c->regs[RTL_CMD] & RTL_CMD_TX_EN)) return;
    rtl_desc *ring = fake_tx_ring(c);
    for (int n = 0; n < 1024; n++) {
        rtl_desc *d = &ring[c->tx_idx];
        uint32_t st = d->cmdstat;
        if (!(st & RTL_DESC_OWN)) break;
        int len = (int)(st & RTL_TXD_LEN_MASK);
        if (c->n_tx < 160 && len <= 2048) {
            memcpy(c->tx_frames[c->n_tx], dma_ptr(d->addr_lo, d->addr_hi), (size_t)len);
            c->tx_len[c->n_tx] = len;
            c->n_tx++;
        }
        d->cmdstat = st & ~RTL_DESC_OWN;
        c->tx_idx = (st & RTL_DESC_EOR) ? 0 : c->tx_idx + 1;
    }
}

static void reg_read(fake_chip *c, uint64_t off, int n, void *buf) {
    if (off == RTL_PHYAR && n == 4) { uint32_t v = phyar_read(c); memcpy(buf, &v, 4); return; }
    if (off == RTL_CMD && n == 1 && (c->regs[RTL_CMD] & RTL_CMD_RESET) && c->reset_reads >= 0) {
        if (c->reset_reads == 0) c->regs[RTL_CMD] &= (uint8_t)~RTL_CMD_RESET;
        else c->reset_reads--;
    }
    memcpy(buf, &c->regs[off], (size_t)n);
}

static void reg_write(fake_chip *c, uint64_t off, int n, const void *buf) {
    memcpy(&c->regs[off], buf, (size_t)n);
    if (off == RTL_PHYAR && n == 4) phyar_write(c, get32(&c->regs[RTL_PHYAR]));
    if (off == RTL_RXCFG && n == 4 && (get32(&c->regs[RTL_RXCFG]) & RTL_RXCFG_ACCEPT_MASK) == 0)
        log_event(c, EV_RX_IDLE);
    if (off == RTL_RXDESC_LO) c->rx_idx = 0;
    if (off == RTL_TXDESC_LO) c->tx_idx = 0;
    if (off == c->doorbell && n == 1 && (c->regs[off] & RTL_TXPOLL_NPQ)) {
        c->kicks++;
        c->regs[off] = 0;
        if (c->tx_ignore_kicks > 0) c->tx_ignore_kicks--;
        else fake_tx_run(c);
    }
    if (off == RTL_CMD && (c->regs[RTL_CMD] & RTL_CMD_STOPREQ))
        put32(&c->regs[RTL_TXCFG], get32(&c->regs[RTL_TXCFG]) | RTL_TXCFG_QUEUE_EMPTY);
    if (off == RTL_CMD && (c->regs[RTL_CMD] & RTL_CMD_RESET)) log_event(c, EV_RESET_WRITTEN);
    if (off == RTL_CMD && (c->regs[RTL_CMD] & (RTL_CMD_TX_EN | RTL_CMD_RX_EN))) log_event(c, EV_ENGINE_ON);
    if (off == RTL_MISC && n == 4 && (get32(&c->regs[RTL_MISC]) & RTL_MISC_RXDV_GATE)) log_event(c, EV_GATE_ON);
    if (off == RTL_IMR) log_event(c, EV_IMR_WRITTEN);
}

static EFI_STATUS EFIAPI access(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH w, uint8_t bar,
                                uint64_t off, UINTN count, void *buf, int write, int io) {
    fake_chip *c = as_chip(p);
    int n = width_bytes(w);
    c->reg_accesses++;
    c->bar_used = bar;
    c->io_used = io;
    if (off + (uint64_t)n * count > sizeof(c->regs)) return EFI_DEVICE_ERROR;
    for (UINTN i = 0; i < count; i++) {
        uint8_t *b = (uint8_t *)buf + i * (UINTN)n;
        if (write) reg_write(c, off + i * (uint64_t)n, n, b);
        else reg_read(c, off + i * (uint64_t)n, n, b);
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mem_read(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH w, uint8_t bar,
                                  uint64_t off, UINTN n, void *b) { return access(p, w, bar, off, n, b, 0, 0); }
static EFI_STATUS EFIAPI mem_write(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH w, uint8_t bar,
                                   uint64_t off, UINTN n, void *b) { return access(p, w, bar, off, n, b, 1, 0); }
static EFI_STATUS EFIAPI io_read(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH w, uint8_t bar,
                                 uint64_t off, UINTN n, void *b) { return access(p, w, bar, off, n, b, 0, 1); }
static EFI_STATUS EFIAPI io_write(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH w, uint8_t bar,
                                  uint64_t off, UINTN n, void *b) { return access(p, w, bar, off, n, b, 1, 1); }

static EFI_STATUS EFIAPI cfg_read(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH w, uint32_t off,
                                  UINTN count, void *buf) {
    fake_chip *c = as_chip(p);
    size_t n = (size_t)width_bytes(w) * count;
    if (off + n > sizeof(c->cfg)) return EFI_DEVICE_ERROR;
    memcpy(buf, &c->cfg[off], n);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI cfg_write(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH w, uint32_t off,
                                   UINTN count, void *buf) {
    fake_chip *c = as_chip(p);
    size_t n = (size_t)width_bytes(w) * count;
    if (off + n > sizeof(c->cfg)) return EFI_DEVICE_ERROR;
    memcpy(&c->cfg[off], buf, n);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI get_location(EFI_PCI_IO_PROTOCOL *p, UINTN *seg, UINTN *bus, UINTN *dev,
                                      UINTN *func) {
    (void)p;
    *seg = 0; *bus = 5; *dev = 0; *func = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI attributes(EFI_PCI_IO_PROTOCOL *p, uint32_t op, uint64_t attrs, uint64_t *res) {
    fake_chip *c = as_chip(p);
    (void)res;
    if (op == 2) {
        if (attrs & 0x0300) log_event(c, EV_DECODE_ON);
        if (attrs & 0x0400) log_event(c, EV_BUSMASTER_ON);
    }
    if (op == 3 && (attrs & 0x0400)) log_event(c, EV_BUSMASTER_OFF);
    return EFI_SUCCESS;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

void fake_init(fake_chip *c, uint16_t vendor, uint16_t device, uint32_t txcfg, const uint8_t mac[6]) {
    memset(c, 0, sizeof(*c));
    c->proto.Mem.Read = mem_read;
    c->proto.Mem.Write = mem_write;
    c->proto.Io.Read = io_read;
    c->proto.Io.Write = io_write;
    c->proto.Pci.Read = cfg_read;
    c->proto.Pci.Write = cfg_write;
    c->proto.GetLocation = get_location;
    c->proto.Attributes = attributes;
    put16(&c->cfg[0x00], vendor);
    put16(&c->cfg[0x02], device);
    put32(&c->regs[RTL_TXCFG], txcfg);
    memcpy(&c->regs[RTL_IDR0], mac, 6);
    put16(&c->regs[RTL_IMR], 0x003F);   /* left on by a boot ROM */
    c->reset_reads = 3;
    c->bar_used = -1;
    c->gig = (device == 0x8168);
    c->doorbell = c->gig ? RTL_TXPOLL_GIG : RTL_TXPOLL_CP;
    c->phy_busy_reads = 1;
    c->phy[1] = 0x7949;                                 /* BMSR: capabilities */
    if (c->gig) {   /* PCIe: PM cap at 0x40, PCIe cap at 0x70, LnkCtl with ASPM L0s|L1 + clock PM on */
        c->cfg[0x06] |= 0x10;
        c->cfg[0x34] = 0x40;
        c->cfg[0x40] = 0x01; c->cfg[0x41] = 0x70;
        c->cfg[0x70] = 0x10; c->cfg[0x71] = 0x00;
        put16(&c->cfg[0x80], 0x0143);
    }
    if ((txcfg & RTL_TXCFG_HWREV_MASK) == RTL_HWREV_8168G)
        put32(&c->regs[RTL_MISC], RTL_MISC_RXDV_GATE | 0x00000401u);   /* gate on at power-up, other bits kept */
    if (!c->gig) put16(&c->regs[RTL_BMSR_8139], 0x782D); /* link up */
    /* typical 8168 BARs: I/O at 0x10, 64-bit MMIO at 0x18 */
    fake_set_bars(c, 0x0000E001, 0, 0xF7C00004, 0);
}

void fake_set_bars(fake_chip *c, uint32_t bar0, uint32_t bar1, uint32_t bar2, uint32_t bar2_hi) {
    put32(&c->cfg[0x10], bar0);
    put32(&c->cfg[0x14], bar1);
    put32(&c->cfg[0x18], bar2);
    put32(&c->cfg[0x1C], bar2_hi);
}

/* ---- Boot services ---- */

static fake_chip *installed[4];
static int n_installed;

void fake_install(fake_chip **chips, int n) {
    n_installed = n;
    for (int i = 0; i < n; i++) installed[i] = chips[i];
}

static EFI_STATUS EFIAPI bs_locate_handle_buffer(int type, EFI_GUID *proto, void *key, UINTN *count,
                                                 EFI_HANDLE **buf) {
    (void)type; (void)proto; (void)key;
    if (n_installed == 0) { *count = 0; return EFI_NOT_FOUND; }
    EFI_HANDLE *h = malloc(sizeof(EFI_HANDLE) * (size_t)n_installed);
    for (int i = 0; i < n_installed; i++) h[i] = installed[i];
    *count = (UINTN)n_installed;
    *buf = h;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI bs_handle_protocol(EFI_HANDLE h, EFI_GUID *proto, void **iface) {
    (void)proto;
    *iface = &((fake_chip *)h)->proto;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI bs_free_pool(void *p) { free(p); return EFI_SUCCESS; }

static EFI_STATUS EFIAPI bs_allocate_pages(int type, EFI_MEMORY_TYPE mt, UINTN pages, uint64_t *mem) {
    (void)type; (void)mt;
    void *p = aligned_alloc(4096, pages * 4096);
    if (!p) return EFI_DEVICE_ERROR;
    memset(p, 0x5A, pages * 4096);                      /* driver must clear it */
    *mem = (uint64_t)(uintptr_t)p;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI bs_free_pages(uint64_t mem, UINTN pages) {
    (void)pages;
    free((void *)(uintptr_t)mem);
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI bs_stall(UINTN us) { (void)us; return EFI_SUCCESS; }

typedef struct { EFI_HANDLE agent, controller; uint32_t attrs, count; } open_info;

static EFI_STATUS EFIAPI bs_open_protocol_information(EFI_HANDLE h, EFI_GUID *proto, open_info **e,
                                                      UINTN *n) {
    (void)proto;
    fake_chip *c = (fake_chip *)h;
    open_info *buf = malloc(sizeof(open_info) * 2);
    buf[0] = (open_info){ 0, 0, 0x01 /* BY_HANDLE_PROTOCOL */, 1 };
    buf[1] = (open_info){ 0, 0, 0x10 /* BY_DRIVER */, 1 };
    *e = buf;
    *n = c->owned ? 2 : 1;
    return EFI_SUCCESS;
}

__attribute__((constructor)) static void fake_bs_setup(void) {
    fake_bs.LocateHandleBuffer = bs_locate_handle_buffer;
    fake_bs.HandleProtocol = bs_handle_protocol;
    fake_bs.FreePool = bs_free_pool;
    fake_bs.Stall = bs_stall;
    fake_bs.AllocatePages = bs_allocate_pages;
    fake_bs.FreePages = bs_free_pages;
    fake_bs.OpenProtocolInformation = (void *)bs_open_protocol_information;
}
