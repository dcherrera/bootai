/*
 * fake_chip.h — host-side fake of UEFI boot services, PCI IO and a Realtek chip
 *
 * Lets the rtl8111 driver run unmodified on the host: register reads and
 * writes land in a simulated register file with the chip's side effects.
 */

#pragma once

#include "../../../rtl8111/rtl8111_internal.h"

#define FAKE_MAX_EVENTS 64

enum fake_event { EV_DECODE_ON = 1, EV_BUSMASTER_ON, EV_RESET_WRITTEN, EV_IMR_WRITTEN };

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
} fake_chip;

/* Reset the fake world: one chip with the given IDs and TxConfig */
void fake_init(fake_chip *c, uint16_t vendor, uint16_t device, uint32_t txcfg,
               const uint8_t mac[6]);
void fake_set_bars(fake_chip *c, uint32_t bar0, uint32_t bar1, uint32_t bar2, uint32_t bar2_hi);
/* Install n chips as the PCI handles gBS returns (n <= 4) */
void fake_install(fake_chip **chips, int n);

int  fake_event_index(const fake_chip *c, int ev);   /* first index, -1 if absent */

/* Console capture */
void        fake_console_clear(void);
const char *fake_console(void);
