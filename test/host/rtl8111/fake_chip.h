/*
 * fake_chip.h — host-side fake of UEFI boot services, PCI IO and a Realtek chip
 *
 * Lets the rtl8111 driver run unmodified on the host: register reads and
 * writes land in a simulated register file with the chip's side effects.
 */

#pragma once

#include "../../../rtl8111/rtl8111_internal.h"

#define FAKE_MAX_EVENTS 256

enum fake_event { EV_DECODE_ON = 1, EV_BUSMASTER_ON, EV_RESET_WRITTEN, EV_IMR_WRITTEN, EV_RX_IDLE,
                  EV_BUSMASTER_OFF, EV_ENGINE_ON, EV_GATE_ON };

typedef struct {
    EFI_PCI_IO_PROTOCOL proto;     /* first: the driver sees this */
    uint8_t  cfg[256];             /* PCI config space */
    uint8_t  regs[256];            /* register file */
    int      reset_reads;          /* RESET clears after this many CMD reads; -1 = never */
    int      owned;                /* OpenProtocolInformation reports BY_DRIVER */
    int      reg_accesses;         /* every Mem/Io read or write */
    int      bar_used;             /* last BarIndex seen */
    int      io_used;              /* 1 if Io.* was used */
    int      events[FAKE_MAX_EVENTS];
    int      n_events;

    /* PHY behind PHYAR (8168) */
    int      gig;                  /* 1 = 8168 register model, 0 = 8139C+ */
    uint16_t phy[32];
    int      phy_busy_reads;       /* PHYAR flag flips after this many reads; -1 = never */
    int      phy_pending;          /* reads left before the flag flips */
    uint16_t phy_log[64][2];       /* PHY writes: reg, value */
    int      n_phy_log;
    int      bmcr_reset_reads;     /* BMCR reset bit clears after this many PHY reads */

    /* DMA engine */
    uint8_t  doorbell;             /* register that starts TX for this chip */
    uint32_t rx_idx, tx_idx;       /* chip's ring positions */
    int      rx_missed;            /* frames dropped: slot not owned by the chip */
    int      tx_ignore_kicks;      /* doorbell writes to ignore (chip busy) */
    int      tx_paused;            /* do not consume TX slots */
    int      n_tx;                 /* frames captured */
    uint8_t  tx_frames[160][2048];
    int      tx_len[160];
    int      kicks;                /* doorbell writes seen */
} fake_chip;

/* Reset the fake world: one chip with the given IDs and TxConfig */
void fake_init(fake_chip *c, uint16_t vendor, uint16_t device, uint32_t txcfg,
               const uint8_t mac[6]);
void fake_set_bars(fake_chip *c, uint32_t bar0, uint32_t bar1, uint32_t bar2, uint32_t bar2_hi);
/* Install n chips as the PCI handles gBS returns (n <= 4) */
void fake_install(fake_chip **chips, int n);

int  fake_event_index(const fake_chip *c, int ev);   /* first index, -1 if absent */

/* DMA: put one frame (plus 4 CRC bytes) into the chip's current RX slot.
 * stat_8139 = extra status bits in 8139C+ positions (shifted for 8168);
 * sofeof = 0 drops the SOF/EOF bits. Returns 0, or -1 if the slot isn't
 * owned by the chip or RX is off. */
int  fake_rx_inject(fake_chip *c, const uint8_t *frame, int len, uint32_t stat_8139, int sofeof);
/* Walk and consume TX slots now (as a doorbell would) */
void fake_tx_run(fake_chip *c);
rtl_desc *fake_rx_ring(fake_chip *c);
rtl_desc *fake_tx_ring(fake_chip *c);

/* Console capture */
void        fake_console_clear(void);
const char *fake_console(void);
