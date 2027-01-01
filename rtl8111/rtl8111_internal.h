/*
 * rtl8111_internal.h — state and helpers shared by the rtl8111 driver files
 */

#pragma once

#include "rtl8111.h"
#include "rtl8111_regs.h"

/* One row per supported chip. Inline name, no pointers: the PE image has no
 * base relocations, so pointers in static data are wrong at runtime. */
typedef struct {
    uint32_t hwrev;          /* TxConfig & RTL_TXCFG_HWREV_MASK */
    char     name[20];
    uint8_t  gig;            /* 1 = 8168 register set (PHYAR, PHYSTAT) */
    uint8_t  txpoll;         /* doorbell register */
    uint16_t cpcmd;          /* C+ command value at init */
    uint32_t rx_len_mask;    /* returned RX length bits */
    uint8_t  rx_stat_shift;  /* shift RX status right before error bits */
    uint8_t  pad_[3];
    uint32_t rxcfg_extra;    /* extra RXCFG bits (early-off) */
} rtl8111_chip;

typedef struct {
    EFI_PCI_IO_PROTOCOL *pci_io;
    uint16_t device_id;
    uint8_t  bar;            /* PciIo BAR index of the register window */
    uint8_t  bar_is_io;      /* 1 = I/O space, 0 = MMIO */
    uint32_t txcfg;          /* raw TxConfig at probe */
    rtl8111_chip chip;       /* copy of the matched row */
    uint8_t  mac[6];
} rtl8111_dev;

extern rtl8111_dev g_rtl8111;
extern int g_rtl8111_found;

/* Register access through EFI_PCI_IO_PROTOCOL (Mem or Io on g_rtl8111.bar) */
uint8_t  rtl_rd8(uint32_t reg);
uint16_t rtl_rd16(uint32_t reg);
uint32_t rtl_rd32(uint32_t reg);
void     rtl_wr8(uint32_t reg, uint8_t val);
void     rtl_wr16(uint32_t reg, uint16_t val);
void     rtl_wr32(uint32_t reg, uint32_t val);

/* Chip table lookup: 0 = found (row copied to *out), -1 = unsupported */
int rtl8111_chip_lookup(uint32_t txcfg, rtl8111_chip *out);

/* Pick the register BAR from the three BAR dwords (config 0x10, 0x14, 0x18)
 * and the high dword at 0x1C. Sets *bar / *is_io. -1 if none usable. */
int rtl8111_pick_bar(uint32_t bar0, uint32_t bar1, uint32_t bar2, uint32_t bar2_hi,
                     uint8_t *bar, uint8_t *is_io);

/* Chip reset: 0 = done, -1 = RESET bit never cleared */
int rtl8111_reset(void);
