/*
 * fake_chip.c — host fake of gBS, EFI_PCI_IO_PROTOCOL and a Realtek register file
 */

#include "fake_chip.h"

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

static void reg_read(fake_chip *c, uint64_t off, int n, void *buf) {
    if (off == RTL_CMD && n == 1 && (c->regs[RTL_CMD] & RTL_CMD_RESET) && c->reset_reads >= 0) {
        if (c->reset_reads == 0) c->regs[RTL_CMD] &= (uint8_t)~RTL_CMD_RESET;
        else c->reset_reads--;
    }
    memcpy(buf, &c->regs[off], (size_t)n);
}

static void reg_write(fake_chip *c, uint64_t off, int n, const void *buf) {
    memcpy(&c->regs[off], buf, (size_t)n);
    if (off == RTL_CMD && (c->regs[RTL_CMD] & RTL_CMD_RESET)) log_event(c, EV_RESET_WRITTEN);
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
    fake_bs.OpenProtocolInformation = (void *)bs_open_protocol_information;
}
