/*
 * nvk80_efi.c — BootAI's side of drivers/nvk80 (nvk80_platform.h) on UEFI
 *
 * Config space through the legacy 0xCF8/0xCFC ports (offsets < 256), so a die
 * the firmware gave no PCI IO handle is still visible. BAR0 is read by physical
 * address (BootAI runs identity-mapped in boot services).
 */

#include "efi.h"
#include "ba_sha256.h"
#include "drivers/nvk80/nvk80_platform.h"

static inline void outl(uint16_t port, uint32_t v) {
    __asm__ volatile ("outl %0, %1" : : "a"(v), "Nd"(port));
}

static inline uint32_t inl(uint16_t port) {
    uint32_t v;
    __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static uint32_t cf8(int bus, int dev, int fn, int off) {
    return 0x80000000u | ((uint32_t)(bus & 0xFF) << 16) | ((uint32_t)(dev & 0x1F) << 11) |
           ((uint32_t)(fn & 7) << 8) | ((uint32_t)off & 0xFC);
}

uint32_t nv_cfg_rd32(int bus, int dev, int fn, int off) {
    outl(0xCF8, cf8(bus, dev, fn, off));
    return inl(0xCFC);
}

void nv_cfg_wr32(int bus, int dev, int fn, int off, uint32_t v) {
    outl(0xCF8, cf8(bus, dev, fn, off));
    outl(0xCFC, v);
}

uint32_t nv_phys_rd32(uint64_t addr) {
    return *(volatile uint32_t *)(uintptr_t)addr;
}

void nv_phys_wr32(uint64_t addr, uint32_t v) {
    *(volatile uint32_t *)(uintptr_t)addr = v;
}

static EFI_PCI_IO_PROTOCOL *find_handle(int bus, int dev, int fn) {
    UINTN count = 0;
    EFI_HANDLE *handles = 0;
    if (gBS->LocateHandleBuffer(2 /* ByProtocol */, &gEfiPciIoProtocolGuid, 0, &count,
                                &handles) != EFI_SUCCESS || count == 0)
        return 0;
    EFI_PCI_IO_PROTOCOL *hit = 0;
    for (UINTN i = 0; i < count && !hit; i++) {
        EFI_PCI_IO_PROTOCOL *io = 0;
        if (gBS->HandleProtocol(handles[i], &gEfiPciIoProtocolGuid, (void **)&io) != EFI_SUCCESS)
            continue;
        UINTN seg, b, d, f;
        if (io->GetLocation(io, &seg, &b, &d, &f) != EFI_SUCCESS)
            continue;
        if (seg == 0 && (int)b == bus && (int)d == dev && (int)f == fn)
            hit = io;
    }
    gBS->FreePool(handles);
    return hit;
}

int nv_has_handle(int bus, int dev, int fn) {
    return find_handle(bus, dev, fn) != 0;
}

int nv_handle_rom(int bus, int dev, int fn, const uint8_t **rom, uint64_t *size) {
    EFI_PCI_IO_PROTOCOL *io = find_handle(bus, dev, fn);
    if (!io || !io->RomImage || io->RomSize == 0)
        return -1;
    *rom = (const uint8_t *)io->RomImage;
    *size = io->RomSize;
    return 0;
}

void *nv_alloc(size_t n) {
    void *p = 0;
    if (gBS->AllocatePool(EfiLoaderData, n, &p) != EFI_SUCCESS)
        return 0;
    return p;
}

void *nv_dma_alloc(size_t n, uint64_t *phys) {
    uint64_t a = 0;
    if (gBS->AllocatePages(0 /* AllocateAnyPages */, EfiLoaderData, (UINTN)((n + 4095) / 4096), &a) != EFI_SUCCESS)
        return 0;
    *phys = a;   /* boot services map memory 1:1 */
    return (void *)(uintptr_t)a;
}

void nv_puts(const char *s) {
    efi_print_ascii(s);
}

void nv_stall_us(uint32_t us) {
    if (us) gBS->Stall(us);
}

void nv_sha256(const void *data, uint64_t n, uint8_t out[32]) {
    ba_sha256(data, n, out);
}

/* EFI_PCI_IO_PROTOCOL.GetBarAttributes: an ACPI QWORD address space descriptor
 * (0x8A) for the BAR, as the firmware's PCI bus driver recorded it. */
typedef EFI_STATUS (EFIAPI *get_bar_attr_fn)(EFI_PCI_IO_PROTOCOL *This, uint8_t BarIndex,
                                             uint64_t *Supports, void **Resources);

int nv_handle_bar(int bus, int dev, int fn, int idx, uint64_t *base, uint64_t *len, int *io) {
    EFI_PCI_IO_PROTOCOL *pio = find_handle(bus, dev, fn);
    if (!pio || !pio->GetBarAttributes)
        return -1;
    void *res = 0;
    get_bar_attr_fn get = (get_bar_attr_fn)pio->GetBarAttributes;
    if (get(pio, (uint8_t)idx, 0, &res) != EFI_SUCCESS || !res)
        return -1;
    const uint8_t *d = (const uint8_t *)res;
    int rc = -1;
    if (d[0] == 0x8A) {
        uint64_t mn = 0, ln = 0;
        for (int i = 7; i >= 0; i--) {
            mn = (mn << 8) | d[14 + i];
            ln = (ln << 8) | d[38 + i];
        }
        *base = mn;
        *len = ln;
        *io = d[3] == 1;
        rc = 0;
    }
    gBS->FreePool(res);
    return rc;
}
