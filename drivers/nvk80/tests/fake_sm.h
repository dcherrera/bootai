/*
 * fake_sm.h — a functional GK110 SM for the host tests: runs a launched kernel's words.
 *
 * It decodes the words itself (value/mask pairs and bitfields read from envytools' gk110.c, a second
 * transcription, not kepas's tables) for the instruction forms kepas emits, and runs every CTA of the
 * grid: warps of 32 in lockstep, predicates, uniform branches, bar sync, shfl, global memory through
 * the channel's VM, shared memory sized by the QMD, constant bank 0 from the QMD. Floats are IEEE
 * single, round to nearest, no FMA. It checks the kernel's logic, not the encoding (the envyas corpus
 * does) and not timing (none). Anything it does not model stops the launch with an error:
 * a divergent branch, a register at or past the QMD's count, memory outside what is mapped, an
 * unknown word.
 */

#pragma once

#include <stdint.h>

enum { FSM_OK, FSM_FETCH, FSM_ILLEGAL, FSM_REG, FSM_GLOBAL, FSM_SHARED, FSM_CONST, FSM_DIVERGE,
       FSM_RUNAWAY, FSM_UNMODELED, FSM_BARRIER };

typedef struct {
    uint64_t inst;              /* the channel's instance block (its VM) */
    uint64_t code_va;           /* CODE_ADDRESS + PROGRAM_OFFSET */
    uint32_t grid[3], block[3], regs, shared, barriers;
    uint64_t cb0_va;
    uint32_t cb0_size;
} fake_sm_launch;

typedef struct {
    int      err;
    uint64_t err_pc;            /* byte offset from the kernel's start */
    uint32_t err_word_lo, err_word_hi;
    uint64_t insns;             /* warp instructions run */
    uint64_t threads;           /* threads started */
    int      max_reg;           /* highest GPR touched */
} fake_sm_result;

typedef struct {
    int      bad_store;         /* >= 0: the global store with this index (in run order) gets bit 8 flipped */
    int      no_writes;         /* global stores dropped */
    uint64_t stores;            /* global store words so far */
    /* the clock registers: 0 = unmodeled (s2r of them stops the launch); else $clocklo counts one
     * cycle per warp instruction (across launches) and $globaltimerlo the ns those cycles take at
     * sm_khz, so a kernel timing itself reads sm_khz back */
    uint32_t sm_khz;
    uint64_t cycles;
} fake_sm_hooks;

extern fake_sm_hooks fake_sm_hook;

int fake_sm_run(const fake_sm_launch *l, fake_sm_result *r);   /* FSM_* */
const char *fake_sm_why(int err);
