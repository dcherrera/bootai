/*
 * fake_falcon.h — a fake graphics engine for the falcon tests: PMC_ENABLE bit 12, FECS, the
 * GPCCS broadcast window and each GPC's GPCCS, with IMEM/DMEM behind their PIO ports.
 *
 * The fake does not run falcon code. On start it checks what was loaded and acts out the
 * program's contract: the probe answers its mailboxes only if IMEM holds the probe exactly;
 * the hub "finishes init" only if FECS and every GPCCS hold the gk110 microcode exactly.
 */

#pragma once

#include <stdint.h>

#define FAKE_GPC      5
#define FAKE_IMEM_MAX (0x4000 / 4)
#define FAKE_DMEM_MAX (0x1000 / 4)

enum { FAKE_FAL_RUNS, FAKE_FAL_SILENT, FAKE_FAL_HANG_INIT };

typedef struct {
    uint32_t imem[FAKE_IMEM_MAX], dmem[FAKE_DMEM_MAX];
    uint32_t imem_bytes, dmem_bytes;
    uint32_t imemc, dmemc;             /* port control: byte address + auto-increment bits */
    uint32_t tag[FAKE_IMEM_MAX / 64];  /* IMEMT per 256-byte block */
    int      tagged[FAKE_IMEM_MAX / 64];
    uint32_t cpuctl, bootvec, dmactl, mbox0, mbox1, scratch[8];
    int      starts;
    /* FECS after init (ctx_ready): the host FIFO commands and the context switch (hub.fuc) */
    int      ctx_ready, set_chans, saves;
    uint32_t fifo_data, chan_addr, chan_next;
} fake_falcon;

typedef struct {
    int         on;               /* PMC_ENABLE bit 12 */
    int         ngpc;
    int         resets;           /* bit 12 went 1 -> 0 */
    int         behaviour;        /* FAKE_FAL_* */
    int         corrupt_word;     /* >= 0: this IMEM word of GPCCS corrupt_gpc is stored with bit 0 flipped */
    int         corrupt_gpc;
    int         writes;           /* MMIO writes seen */
    uint32_t    unk260;
    int         ring_up;          /* PRI ring started: GPC registers answer */
    int         ring_stuck;       /* the ring command never finishes */
    int         ring_busy;        /* reads of the command register left before it reads 0 */
    uint32_t    ring_cmd, ring_data, ring_decode, ring_60;
    /* power gating (nv_pgob.c): PGRAPH's units time out (0xbadf1002) until the 16 power steps are
     * written in order while PMC_ENABLE holds bit 27 and PGRAPH is in reset; the hub's init needs them */
    int         powered;
    int         pgob_step;
    int         pgob_hold;
    uint32_t    pgob_reg[5];      /* 0x020520..0x020530 as written */
    fake_falcon fecs, gpccs[FAKE_GPC];
} fake_gr_t;

extern fake_gr_t fake_gr;

/* Reset the fake engine: PGRAPH off, ngpc GPCs, every falcon empty. */
void fake_gr_init(int ngpc);
/* BAR0 offset hooks from fake_nv.c; return 1 if the offset is the engine's. */
int  fake_gr_rd(uint32_t off, uint32_t *v);
int  fake_gr_wr(uint32_t off, uint32_t v);
