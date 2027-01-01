/*
 * rtl8111_regs.h — Realtek RTL8111/8168 (and RTL8139C+) registers, bits, descriptors
 *
 * Covers the 8168E-VL (PCIe gigabit, the tested target) and the 8139C+
 * (QEMU rtl8139, same C+ descriptor format). Register facts from the
 * Realtek datasheets as used by OpenBSD re(4); names are BootAI's own.
 */

#pragma once

#include <stdint.h>

/* ---- PCI ---- */

#define RTL_VENDOR_REALTEK   0x10EC
#define RTL_DEVICE_8168      0x8168  /* RTL8111/8168 PCIe gigabit */
#define RTL_DEVICE_8139      0x8139  /* RTL8139 (QEMU: C+ mode) */

#define RTL_PCI_BAR0         0x10    /* I/O on both chips */
#define RTL_PCI_BAR1         0x14    /* 32-bit MMIO (8139C+) */
#define RTL_PCI_BAR2         0x18    /* 64-bit MMIO (8168) */

/* ---- Registers (offsets into the register BAR) ---- */

#define RTL_IDR0         0x00    /* station MAC, 6 bytes */
#define RTL_MAR0         0x08    /* multicast hash, low dword */
#define RTL_MAR4         0x0C    /* multicast hash, high dword */
#define RTL_TXDESC_LO    0x20    /* TX ring base (normal priority) */
#define RTL_TXDESC_HI    0x24
#define RTL_CMD          0x37    /* 8-bit command */
#define RTL_TXPOLL_GIG   0x38    /* 8-bit TX doorbell, 8168/8169 */
#define RTL_IMR          0x3C    /* 16-bit interrupt mask */
#define RTL_ISR          0x3E    /* 16-bit interrupt status, write-1-clear */
#define RTL_TXCFG        0x40
#define RTL_RXCFG        0x44
#define RTL_EECMD        0x50    /* 8-bit EEPROM / config lock */
#define RTL_CFG1         0x52
#define RTL_MSR_8139     0x58    /* 8139C+ media status (8-bit) */
#define RTL_PHYAR        0x60    /* 8168 PHY access */
#define RTL_BMCR_8139    0x62    /* 8139C+ PHY control (16-bit) */
#define RTL_BMSR_8139    0x64    /* 8139C+ PHY status (16-bit) */
#define RTL_PHYSTAT      0x6C    /* 8168 media status (8-bit) */
#define RTL_TXPOLL_CP    0xD9    /* 8-bit TX doorbell, 8139C+ */
#define RTL_RXMAXSIZE    0xDA    /* 16-bit max RX frame */
#define RTL_CPCMD        0xE0    /* 16-bit C+ command */
#define RTL_RXDESC_LO    0xE4    /* RX ring base */
#define RTL_RXDESC_HI    0xE8
#define RTL_ETTHR        0xEC    /* 8-bit early TX threshold */
#define RTL_MISC         0xF0    /* 32-bit misc (8168G and later) */

#define RTL_MISC_RXDV_GATE 0x00080000u  /* set: RX DMA gated off */

/* ---- RTL_CMD ---- */

#define RTL_CMD_TX_EN    0x04
#define RTL_CMD_RX_EN    0x08
#define RTL_CMD_RESET    0x10    /* self-clearing */
#define RTL_CMD_STOPREQ  0x80    /* 8168 */

/* ---- RTL_TXPOLL_* ---- */

#define RTL_TXPOLL_NPQ   0x40    /* normal-priority queue go */

/* ---- RTL_TXCFG ---- */

#define RTL_TXCFG_HWREV_MASK  0x7C800000u
#define RTL_TXCFG_QUEUE_EMPTY 0x00000800u  /* 8168E-VL and later */
#define RTL_TXCFG_IFG_STD     0x03000000u
#define RTL_TXCFG_DMA_UNLIM   0x00000700u

#define RTL_HWREV_8168E_VL    0x2C800000u
#define RTL_HWREV_8168G       0x4C000000u
#define RTL_HWREV_8139CPLUS   0x74800000u

/* ---- RTL_RXCFG ---- */

#define RTL_RXCFG_ALLPHYS     0x00000001u
#define RTL_RXCFG_OWN         0x00000002u
#define RTL_RXCFG_MULTI       0x00000004u
#define RTL_RXCFG_BCAST       0x00000008u
#define RTL_RXCFG_ACCEPT_MASK 0x0000000Fu
#define RTL_RXCFG_DMA_UNLIM   0x00000700u
#define RTL_RXCFG_EARLYOFF    0x00003800u  /* 8168E-VL */
#define RTL_RXCFG_EARLYOFFV2  0x00000800u  /* 8168G */
#define RTL_RXCFG_FIFO_NONE   0x0000E000u

/* ---- RTL_EECMD / RTL_CFG1 ---- */

#define RTL_EECMD_LOCK        0x00
#define RTL_EECMD_CFG_WRITE   0xC0
#define RTL_CFG1_DRVLOAD      0x20

/* ---- RTL_PHYAR (8168) ---- */

#define RTL_PHYAR_FLAG        0x80000000u  /* write: set to go; read: set when done */
#define RTL_PHYAR_REG_SHIFT   16
#define RTL_PHYAR_DATA_MASK   0x0000FFFFu

/* ---- RTL_PHYSTAT (8168) ---- */

#define RTL_PHYSTAT_FDX       0x01
#define RTL_PHYSTAT_LINK      0x02
#define RTL_PHYSTAT_10        0x04
#define RTL_PHYSTAT_100       0x08
#define RTL_PHYSTAT_1000      0x10

/* ---- RTL_MSR_8139 ---- */

#define RTL_MSR_SPEED10       0x08    /* set = 10 Mb/s, clear = 100 Mb/s */

/* ---- RTL_CPCMD ---- */

#define RTL_CPCMD_TX_EN       0x0001
#define RTL_CPCMD_RX_EN       0x0002
#define RTL_CPCMD_PCI_MRW     0x0008
#define RTL_CPCMD_RX_CSUM     0x0020
#define RTL_CPCMD_MACSTAT_DIS 0x0080  /* 8168B and later: replaces RX_EN */

/* ---- MII (PHY) registers and bits ---- */

#define MII_BMCR              0x00
#define MII_BMSR              0x01
#define MII_ANAR              0x04
#define MII_GTCR              0x09    /* 1000BASE-T control */
#define MII_PAGE_SEL          0x1F    /* Realtek PHY page select */
#define MII_RTL_PWR           0x0E    /* Realtek PHY power (wake = 0) */

#define BMCR_RESET            0x8000
#define BMCR_AUTOEN           0x1000
#define BMCR_RESTART_AN       0x0200
#define BMCR_SPEED100         0x2000
#define BMCR_FDX              0x0100
#define BMSR_LINK             0x0004
#define ANAR_CSMA             0x0001
#define ANAR_10_HD            0x0020
#define ANAR_10_FD            0x0040
#define ANAR_100_HD           0x0080
#define ANAR_100_FD           0x0100
#define ANAR_PAUSE            0x0400
#define ANAR_PAUSE_ASYM       0x0800
#define GTCR_1000_HD          0x0100
#define GTCR_1000_FD          0x0200

/* ---- Descriptors (C+ format, 16 bytes, little-endian) ---- */

typedef struct {
    volatile uint32_t cmdstat;
    volatile uint32_t vlanctl;
    volatile uint32_t addr_lo;
    volatile uint32_t addr_hi;
} rtl_desc;

#define RTL_DESC_OWN          0x80000000u  /* chip owns it */
#define RTL_DESC_EOR          0x40000000u  /* last slot, chip wraps */
#define RTL_DESC_SOF          0x20000000u
#define RTL_DESC_EOF          0x10000000u

#define RTL_TXD_LEN_MASK      0x0000FFFFu
#define RTL_TXD_ERRSUM        0x00800000u  /* after TX: error summary */

#define RTL_RXD_BUFLEN_MASK   0x00001FFFu  /* given to the chip */
#define RTL_RXD_LEN_GIG       0x00003FFFu  /* returned length, 8168 */
#define RTL_RXD_LEN_CP        0x00001FFFu  /* returned length, 8139C+ */
/* Error bits in 8139C+ positions; 8168 status is shifted right by 1 first */
#define RTL_RXD_ERRSUM        0x00100000u
#define RTL_RXD_GIANT         0x00200000u
#define RTL_RXD_RUNT          0x00080000u
#define RTL_RXD_CRCERR        0x00040000u

#define RTL_ETHER_CRC_LEN     4
#define RTL_RING_ALIGN        256
