/*
 * fake_pgraph.h — PGRAPH's own registers (hub units, GPC broadcast, each GPC's unicast window) for
 * die 0, and the graphics engine as the die behaved once GR init was in:
 *
 *   - the floorsweeping the driver reads: TPCs per GPC (GPCCS + 0x608) and PPC TPC masks
 *     (GPC + 0xc30/0xc34), settable per test; a PGRAPH reset (PMC_ENABLE bit 12) loses every
 *     register here;
 *   - the init-command port: 0x400208 bit 31 opens it, 0x400204 is the data, a write to 0x400200
 *     sends one bundle and keeps 0x400700 bit 2 busy for two reads; a bundle sent while busy or with
 *     the port closed is lost;
 *   - the method port: 0x40448c data, 0x404488 = 0x80000000 | class | method << 14;
 *   - the golden context is good only if, when FECS saves it, the gk110b mmio pack and PGRAPH
 *     enable held when FECS started, FECS's units were reset (0x409614) after ctxctl, and while the
 *     channel was current every context-list register, every icmd bundle and method default
 *     (with its data), the floorsweeping and the global-buffer registers were written and the FE
 *     idle timeout put back; the save then leaves a marker in the image (+0x200);
 *   - a channel on GR's runlist loads its context: compute-class writes (inline to memory, report
 *     semaphore) land only if the image carries the marker and its header points at an MMIO list
 *     whose pagepool, bundle and attribute buffers map in the channel's VM. Otherwise the methods
 *     are consumed with no effect, as on the die before 4.1.
 *   - LAUNCH (0x2bc = 3) with the compute channel's context good: the QMD at LAUNCH_DESC_ADDRESS << 8 is
 *     read through the channel's VM; code mapped at CODE_ADDRESS + PROGRAM_OFFSET, local memory (TEMP)
 *     set, constant buffer 0 valid and mapped, registers and a grid given, the shared memory within the
 *     QMD's L1 split; then the grid runs on the functional SM (fake_sm.c: the code's own words, with
 *     the QMD's registers, shared size, CTA shape and cb0) and release 0 writes its payload, or its
 *     four-word report (payload, 0, a timestamp that grows with the work). Anything missing or a fault
 *     in the grid: nothing is released (launch_err says why, sm the fault).
 */

#pragma once

#include <stdint.h>
#include "fake_sm.h"

#define FP_GPC 5

enum {   /* golden_missing bits */
    FP_NO_MMIO = 1, FP_NO_FE_RESET = 2, FP_NO_LISTS = 4, FP_NO_ICMD = 8, FP_NO_MTHD = 16,
    FP_NO_FLOORSWEEP = 32, FP_NO_PATCH = 64, FP_NO_IDLE_TIMEOUT = 128, FP_NO_CHAN = 256,
};

typedef struct {
    int      ngpc;
    uint8_t  tpcs[FP_GPC], ppc[FP_GPC][2];
    int      icmd_busy, icmd_lost, icmd_sent, mthd_sent, mthd_bad;
    uint32_t icmd_data, mthd_data;
    int      fe_reset;          /* 0x409614 = 0x70 seen (1), then with 0x700 set (2) */
    int      mmio_at_start;
    int      saves, golden_ok;
    uint32_t golden_missing;
    uint32_t idle_timeout;      /* 0x404154 when the channel became current */
    int      loads, ctx_ok[8];
    int      i2m, sems;
    uint32_t i2m_reg[5];
    /* the compute class's launch (nv_kernel.c): state methods, then LAUNCH reads the QMD */
    uint64_t code_va, temp_va, desc_va;
    uint32_t temp_size, fw_0248;
    int      launches, launch_err, ran_threads;
    fake_sm_result sm;          /* the last grid's run */
    uint64_t clock;             /* the timestamp four-word releases carry */
    int      bad_index;         /* >= 0: that global store (in run order, per launch) writes a wrong word */
    int      no_writes;         /* the grid runs and releases but writes nothing */
    int      hang;              /* LAUNCH never finishes (as a trapped grid): no release */
    /* SKED: the QMDs it launched lately (their VA and PA); each LAUNCH writes their words 48..51 again, as the
     * die wrote them into the last graph's QMDs when the next graph first ran, over whatever was there then */
    uint64_t sked_va[64], sked_pa[64];
    int      nsked;
} fake_pgraph_t;

extern fake_pgraph_t fake_pgraph;

void fake_pgraph_init(int ngpc);             /* 3 TPCs per GPC, PPC masks 0x5 / 0x2 */
void fake_pgraph_reset(void);                /* PGRAPH reset: every register lost */
int  fake_pgraph_rd(uint32_t off, uint32_t *v);
int  fake_pgraph_wr(uint32_t off, uint32_t v);
void fake_pgraph_fecs_wr(uint32_t reg, uint32_t v);   /* FECS window writes (reg = offset in it) */
void fake_pgraph_fecs_start(void);           /* the hub's init finished */
void fake_pgraph_save(uint64_t inst, uint64_t image_pa);   /* FECS saved the current channel */
void fake_pgraph_load(int c, uint64_t inst); /* GR's runlist runs channel c */
int  fake_pgraph_method(int c, uint64_t inst, uint32_t m, uint32_t d);   /* 1 = a compute-class method */
uint32_t fake_pgraph_reg(uint32_t off);        /* a register as PGRAPH holds it */
