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
    uint8_t  rxdv_gated;     /* 1 = clear MISC RXDV gate before enabling RX (8168G) */
    uint8_t  pad_[2];
    uint32_t rxcfg_extra;    /* extra RXCFG bits (early-off) */
} rtl8111_chip;

/* ---- DMA rings ---- */

#define RTL8111_RX_COUNT    64
#define RTL8111_TX_COUNT    64
#define RTL8111_BUF_SIZE    2048

typedef struct {
    uint64_t paddr;
    void    *vaddr;
    uint32_t size;
} rtl8111_dma;

typedef struct {
    rtl8111_dma desc_dma;    /* RX_COUNT descriptors */
    rtl8111_dma buf_dma;     /* RX_COUNT x BUF_SIZE */
    rtl_desc   *descs;
    uint32_t    cur;         /* next slot the chip fills */
} rtl8111_rx_ring;

typedef struct {
    rtl8111_dma desc_dma;    /* TX_COUNT descriptors */
    rtl8111_dma buf_dma;     /* TX_COUNT x BUF_SIZE, one buffer per slot */
    rtl_desc   *descs;
    uint32_t    prod;        /* next slot to fill */
    uint32_t    cons;        /* oldest slot not yet reclaimed */
    uint32_t    used;        /* slots given to the chip */
} rtl8111_tx_ring;

typedef struct {
    uint32_t rx_ok, rx_drop_err, rx_drop_frag;
    uint32_t tx_ok, tx_err, tx_full;
} rtl8111_counters;

typedef struct {
    EFI_PCI_IO_PROTOCOL *pci_io;
    uint16_t device_id;
    uint8_t  bar;            /* PciIo BAR index of the register window */
    uint8_t  bar_is_io;      /* 1 = I/O space, 0 = MMIO */
    uint32_t txcfg;          /* raw TxConfig at probe */
    uint16_t lnkctl_before;  /* PCIe Link Control at probe, 0xFFFF = no PCIe capability */
    uint16_t lnkctl_after;   /* after ASPM + clock PM were turned off */
    rtl8111_chip chip;       /* copy of the matched row */
    uint8_t  mac[6];
    int      rings_up;       /* 1 after rtl8111_rings_start() */
    int      link_up;
    uint16_t link_speed;     /* 10, 100, 1000 */
    uint8_t  link_fdx;
    uint32_t polls;          /* rx_poll calls, paces the stuck-TX kick */
    rtl8111_rx_ring  rx;
    rtl8111_tx_ring  tx;
    rtl8111_counters cnt;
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
/* Turn off PCIe ASPM L0s/L1 and clock PM on the NIC (re(4) does at attach); 0 = done */
int rtl8111_aspm_off(EFI_PCI_IO_PROTOCOL *pci_io, uint16_t *before, uint16_t *after);
int rtl8111_pick_bar(uint32_t bar0, uint32_t bar1, uint32_t bar2, uint32_t bar2_hi,
                     uint8_t *bar, uint8_t *is_io);

/* Chip reset: 0 = done, -1 = RESET bit never cleared */
int rtl8111_reset(void);

/* PHY (8168: through PHYAR). 0 = ok, -1 = timeout */
int  rtl8111_phy_read(uint32_t reg, uint16_t *val);
int  rtl8111_phy_write(uint32_t reg, uint16_t val);
/* Wake the PHY and start autonegotiation (both chips) */
void rtl8111_phy_start(void);
/* Read link state into g_rtl8111.link_*; returns link_up */
int  rtl8111_link_check(void);

/* Rings (rtl8111_ring.c). rings_start: 0 = ok, -1 = allocation failed */
int  rtl8111_rings_start(void);
void rtl8111_stop(void);
void rtl8111_tx_reclaim(void);

/* Print helpers (rtl8111_hw.c) */
void rtl_print_dec(UINTN val);
void rtl_print_hex(uint32_t val, int digits);
void rtl_print_mac(const uint8_t *mac);
void rtl_print_loc(EFI_PCI_IO_PROTOCOL *pci_io);
