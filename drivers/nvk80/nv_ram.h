/*
 * nv_ram.h — the GDDR5 memory reclock's state, shared by nv_ram.c (tables, PLLs, the plan, running it)
 * and nv_ram_gddr5.c (the switch sequence). A port of nouveau's fb/ramgk104.c + ramfuc.h + gddr5.c.
 *
 * The switch is built as a script of ops, the way nouveau builds a PMU "memx" script: register
 * writes, waits, delays, and ENTER/LEAVE around the part where the memory is paused. nouveau sends
 * it to its PMU firmware; here the host runs it over BAR0 (nv_ram_exec), the same ops in the same
 * order, the FB pause set through the PMU's own output register. Register reads happen while the
 * script is built (ramfuc's cache), never inside it, except the waits.
 */

#pragma once

#include "nv_internal.h"
#include "nv_ramcfg.h"

#pragma GCC visibility push(hidden)

enum { NV_MX_WR, NV_MX_WAIT, NV_MX_NSEC, NV_MX_ENTER, NV_MX_LEAVE };
typedef struct { uint8_t op; uint32_t a, b, c, d; } nv_mx_op;   /* WR a=addr b=data; WAIT a b=mask c=data d=ns */

#define NV_MX_MAX   1024
#define NV_RF_MAX   128
#define NV_RAM_CFGS 16

/* ramfuc_reg: an address (stride/mask: the same write to several), its cached value for a sequence */
typedef struct { uint32_t addr, stride, mask, data; int seq, force; } nv_rf_reg;

typedef struct {
    nv_ramcfg bios;
    uint32_t  freq;   /* kHz */
    int       idx;    /* the rammap entry it came from */
} nv_ram_data;

typedef struct {
    const nv_gpu  *g;
    const nv_vbios *vb;
    uint32_t crystal;
    /* the board */
    uint32_t parts, pmask, pnuts;
    int      ncfg;
    nv_ram_data cfg[NV_RAM_CFGS];
    nv_ramcfg diff;                         /* 1 = that field differs between rammap entries */
    nv_pll_limits refpll, mempll;           /* 0x132020, 0x132000 */
    int      have_mv, have_2e;
    uint32_t gpio_mv, gpio_2e, func_mv[2], func_2e[2];
    /* nvkm_ram */
    uint32_t freq, mr[16], mr1_nuts;
    nv_ram_data *next, former, xition, target;
    /* the calc */
    int      from, mode;
    int      N1, fN1, M1, P1, N2, M2, P2;
    int      seq;                           /* ramfuc sequence: a new one reads registers afresh */
    int      nrf;
    nv_rf_reg rf[NV_RF_MAX];
    int      nops, overflow;
    nv_mx_op ops[NV_MX_MAX];
} nv_ram;

/* the register cache (ramfuc_rd32/_wr32/_mask/_nuke) and the script ops */
nv_rf_reg *nv_rf(nv_ram *r, uint32_t addr);                         /* a plain register */
uint32_t   nv_rf_rd(nv_ram *r, nv_rf_reg *x);
void       nv_rf_wr(nv_ram *r, nv_rf_reg *x, uint32_t v);
uint32_t   nv_rf_mask(nv_ram *r, nv_rf_reg *x, uint32_t m, uint32_t v);
void       nv_mx(nv_ram *r, uint8_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
void       nv_ram_nuts(nv_ram *r, uint32_t raddr, uint32_t mask, uint32_t data, uint32_t copy);

#define RD(a)          nv_rf_rd(r, nv_rf(r, (a)))
#define WR(a, v)       nv_rf_wr(r, nv_rf(r, (a)), (v))
#define MASK(a, m, v)  nv_rf_mask(r, nv_rf(r, (a)), (m), (v))
#define WAIT(a, m, v, n) nv_mx(r, NV_MX_WAIT, (a), (m), (v), (n))
#define NSEC(n)        nv_mx(r, NV_MX_NSEC, (n), 0, 0, 0)

/* nv_ram.c: the board's configs (gk104_ram_new_), the one-time init (gk104_ram_init), the plan toward khz
 * from cur_khz (gk104_ram_calc: -1 = no config), running it (gk104_ram_prog: 1 = a transition ran, the
 * target is next; -1 = the script was refused), the host memx (0 = every wait met, 1 = some timed out) */
int      nv_ram_ctor(nv_ram *r, const nv_gpu *g, const nv_vbios *vb, uint32_t crystal, const char **why);
int      nv_ram_init(nv_ram *r, const char **why);
int      nv_ram_calc(nv_ram *r, uint32_t cur_khz, uint32_t khz);
int      nv_ram_prog(nv_ram *r, int exec, int *timeouts);
void     nv_ram_tidy(nv_ram *r);
int      nv_ram_exec(nv_ram *r, int *timeouts);
uint64_t nv_ram_last_pause_us(void);
extern int nv_ram_stop_at;   /* bring-up bisect: ops [0, K) then the LEAVE */

/* the GDDR5 MR values (nvkm_gddr5_calc) and the sequence (gk104_ram_calc_gddr5); 0 ok */
int nv_gddr5_mr(nv_ram *r, int nuts);
int nv_ram_calc_gddr5(nv_ram *r);

#pragma GCC visibility pop
