/*
 * fake_nv.h — host fake of PCI config space, a K80 board's bridges and two
 * GK210 dies (BAR0 registers, PROM), for the nv/ probe core.
 */

#pragma once

#include "../nv_internal.h"
#include "fake_falcon.h"
#include "fake_fifo.h"

#define FAKE_FNS  16
#define FAKE_REGS 2048
#define FAKE_VRAM_MB 64

typedef struct {
    int      used;
    uint8_t  bus, dev, fn;
    uint32_t cfg[64];
    uint32_t bar_mask[6];     /* size mask per BAR dword (0 = not implemented) */
    int      sizing[6];       /* all ones written, not yet restored */
    int      handle;          /* firmware PCI IO handle exists */
    const uint8_t *rom;       /* handle RomImage */
    uint64_t rom_size;
    int      cfg_writes;
    uint64_t fw_base[6], fw_len[6];   /* firmware resources (GetBarAttributes, its numbering) */
    int      fw_io[6];
    int      quiet;           /* config reads left that answer all ones */
    int      dropped;         /* writes dropped while quiet */
} fake_fn;

typedef struct {
    uint64_t base;            /* BAR0 physical address this die answers at */
    int      fn;              /* index into fake.fns */
    uint32_t reg_off[FAKE_REGS], reg_val[FAKE_REGS];
    int      nregs;
    const uint8_t *prom;      /* PROM contents (BAR0 + 0x300000), shadow off */
    uint32_t prom_size;
} fake_die;

typedef struct {
    fake_fn  fns[FAKE_FNS];
    fake_die die[2];
    int      ndie;
    int      phys_reads;      /* every nv_phys_rd32 */
    int      stray_reads;     /* reads that hit no die */
    int      phys_writes;     /* every nv_phys_wr32 that hit a die */
    int      stray_writes;    /* writes that hit no die */
    int      quiet_after_write;  /* dies (10de) answer this many config reads with all ones after a
                                    write and drop writes meanwhile (a function that drops off the
                                    link; a real K80 does not do this) */
    uint64_t stalled_us;
    int      ghost_bus;       /* if set: every device number on this bus answers as device 0 */
    int      ghost_reads;     /* config reads that reached a device number != 0 on ghost_bus */
    /* die 0's VRAM behind PRAMIN (0x1700 + BAR0 0x700000), FAKE_VRAM_MB at most; 0 = none */
    uint32_t vram_mb;
    uint64_t vram_alias;      /* addresses wrap at this many bytes (a wrong size); 0 = no */
    uint64_t flip_addr;       /* a word that reads back with flip_mask flipped */
    uint32_t flip_mask;
    int      fifo;            /* die 0's MMU + PFIFO answer (fake_fifo.c) */
    int      clk;             /* die 0's clock tree, VID lines, fuses answer (fake_clk.c) */
    int      dma_fail;        /* nv_dma_alloc returns nothing */
    int      dma_allocs;
    char     out[256 * 1024];
    size_t   out_len;
} fake_world;

extern fake_world fake;

/* A K80 behind the board's root port: 00:1c.0 -> 01:00.0 (PLX up) -> 02:08.0 / 02:10.0 -> dies 03:00.0, 04:00.0 */
void fake_k80_board(void);
/* The same board as a CSM/DUET firmware leaves it: nothing assigned above or on the dies */
void fake_k80_unassigned(void);
fake_fn *fake_find(int bus, int dev, int fn);
void fake_set_reg(int die, uint32_t off, uint32_t val);
void fake_out_clear(void);
void fake_hash(const void *data, uint64_t n, uint8_t out[32]);
int  fake_out_has(const char *s);
uint8_t *fake_dma_ptr(uint64_t pa, uint64_t len);
int  fake_can_dma(int die);
