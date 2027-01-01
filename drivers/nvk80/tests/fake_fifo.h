/*
 * fake_fifo.h — a fake MMU + PFIFO for die 0, acting as a K80's GK210 did when measured:
 *
 *   - the MMU walks the PD/PT the driver wrote (PDE span from 0x100c80 bit 0, like the die) and
 *     faults (0x2100 bit 28, 0x259c, 0x2800..) on a missing table or PTE, or on a table written
 *     after the last TLB invalidate of that PD (a stale TLB);
 *   - what the GPU reads (RAMFC, USERD, GPFIFO, push buffer, tables) must have been BAR-flushed
 *     (0x070000) after the host wrote it, else the PBDMA reports MEMREQ;
 *   - binding a channel reads USERD's GP_PUT and makes the channel pending if it is ahead of
 *     GP_GET; a GP_PUT written to USERD while bound is not seen (no BAR1 snoop through PRAMIN);
 *   - a pending, enabled channel on a committed runlist runs only if the runlist's engine is out of
 *     reset (PMC_ENABLE bit from PTOP): it fetches GPFIFO entries, runs the host methods
 *     (SET_OBJECT, SEMAPHOREA-D release) and writes GP_GET back to USERD and RAMFC;
 *   - KEPLER_DMA_COPY_A (0xa0b5) on CE0's runlist copies by physical address between VRAM and DMA
 *     buffers (nv_dma_alloc); a host side without bus mastering on the die and every bridge above
 *     it is a master abort (nothing copied), then the one-word semaphore release;
 *   - GR's runlist runs once FECS has finished init (fake_falcon.h): host methods as above, SET_OBJECT
 *     into the FE object table (0x404200 + subchannel * 4), compute-class methods consumed with no
 *     effect, which is what the die does before GR's init lists (plan 4.1);
 *   - a bind without BAR1's USERD snoop set up (0x1704, 0x2254) is a bind error
 *     (SNOOP_WITHOUT_BAR1, nouveau's enum name) [inferred: not provoked on the die].
 */

#pragma once

#include <stdint.h>

#define FAKE_CHAN 8

typedef struct {
    uint32_t mmu_ctrl, ltc_lpg, tlb_pdb;
    uint64_t tlb_gen, bar_gen;          /* VRAM write generation at the last invalidate / BAR flush */
    uint32_t tlb_pd;                    /* PD (>> 12) of the last invalidate */
    int      tlb_flushes, bar_flushes;
    uint32_t bar1_inst, bar1_userd, pbdma_en, intr, intren, bind_err, fault_id, fault[4];
    uint32_t runl_base;
    int      runl_commits, runl_count[16];
    uint32_t runl_chid[16][FAKE_CHAN];
    uint32_t ccsr_inst[FAKE_CHAN], ccsr_runl[FAKE_CHAN];
    int      enabled[FAKE_CHAN], pending[FAKE_CHAN], binds[FAKE_CHAN];
    uint32_t gp_put[FAKE_CHAN];         /* as loaded at bind */
    uint32_t klass[FAKE_CHAN][8];       /* SET_OBJECT per subchannel */
    int      releases, memreq, method_err, preempts, gpptr_err, gr_methods;
    int      ce_copies, ce_err, ce_aborts;   /* the copy engine (class 0xa0b5 on CE0's runlist) */
    uint64_t ce_bytes;
    uint64_t ce_flip_addr;                  /* a VRAM word the copy engine reads with bit 0 flipped (0 = none) */
    uint32_t last_mthd, last_data;
} fake_fifo_t;

extern fake_fifo_t fake_fifo;

void fake_fifo_init(void);           /* the die as devinit leaves it (0x100c80 64 KB pages, 3 PBDMAs) */
int  fake_fifo_rd(uint32_t off, uint32_t *v);
int  fake_fifo_wr(uint32_t off, uint32_t v);

/* die 0's VRAM (fake_nv.c): engine-side access, and the host write generation per 4 KB page */
uint32_t fake_vram_rd(uint64_t pa);
void     fake_vram_wr(uint64_t pa, uint32_t v);
uint64_t fake_vram_gen(void);
uint64_t fake_vram_page_gen(uint64_t pa);
uint64_t fake_vram_entry_gen(uint64_t pa);
uint32_t fake_get_reg(int die, uint32_t off);
int      fake_translate(uint64_t inst, uint64_t va, uint64_t *pa);   /* the MMU walk (faults like the PBDMA's) */
