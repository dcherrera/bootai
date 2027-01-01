/*
 * nvk80_platform.h — what the host program provides to nvk80
 *
 * A UEFI host implements these over the 0xCF8/0xCFC ports, identity-mapped
 * physical memory and EFI_PCI_IO_PROTOCOL; the host tests over a fake board.
 */

#pragma once

#include <stdint.h>
#include <stddef.h>

/* Config space, offsets 0..255, aligned dwords. All ones = no device. */
uint32_t nv_cfg_rd32(int bus, int dev, int fn, int off);
void     nv_cfg_wr32(int bus, int dev, int fn, int off, uint32_t v);
/* One 32-bit read / write of physical memory (an MMIO BAR). */
uint32_t nv_phys_rd32(uint64_t addr);
void     nv_phys_wr32(uint64_t addr, uint32_t v);
void     nv_stall_us(uint32_t us);
/* The firmware's view of a function: has it a handle, its ROM image, its
 * resource number idx (the firmware's own numbering: a 64-bit BAR is one
 * index) as base, length and type (0 memory, 1 I/O). Each returns 0 on success. */
int      nv_has_handle(int bus, int dev, int fn);
int      nv_handle_rom(int bus, int dev, int fn, const uint8_t **rom, uint64_t *size);
int      nv_handle_bar(int bus, int dev, int fn, int idx, uint64_t *base, uint64_t *len, int *io);
void    *nv_alloc(size_t n);
/* Memory the GPU may DMA to and from (bus mastering): page-aligned, physically contiguous, never
 * freed; *phys is the address the device uses (identity under UEFI). 0 = none. */
void    *nv_dma_alloc(size_t n, uint64_t *phys);
void     nv_puts(const char *s);
void     nv_sha256(const void *data, uint64_t n, uint8_t out[32]);
