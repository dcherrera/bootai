/*
 * nv_pstate.h — the VBIOS's performance tables (BIT 'P', 'C', the DCB GPIO table) and what they
 * mean: P-states, clock steps (cstates), boost limits, the voltage regulator and its VID lines, the
 * voltage map, PLL limits (nv_pstate.c). Pure: no platform calls, so tools/nvperf.c reads a ROM file.
 *
 * Clock values are the VBIOS's own domains in kHz. On a GK210 the gpc, rop and hub domains are twice
 * the SM clock (gpc 648,000 = SMs at 324 MHz, measured with kernels/clock.kas); memory is the
 * GDDR5 clock nvidia-smi shows (2,505,000 = 5 Gb/s a pin).
 */

#pragma once

#include <stdint.h>
#include "nv_init.h"

#pragma GCC visibility push(hidden)

/* the perf table's per-domain entries (perf v0x40), nouveau's domain->bios numbers */
enum { NV_DOM_GPC, NV_DOM_HUBK07, NV_DOM_ROP, NV_DOM_MEM, NV_DOM_HUBK06, NV_DOM_HUBK01, NV_DOM_VDEC,
       NV_DOM_PMU, NV_DOMS = 9 };

#define NV_PS_MAX     8
#define NV_CSTEP_MAX  64
#define NV_VMAP_MAX   128
#define NV_BOOST_DOMS 4

typedef struct {
    uint8_t  id;              /* the P-state number (0x0f = P0, the fastest) */
    uint8_t  volt;            /* voltage map id */
    uint8_t  pcie;            /* perf byte 0xb & 3 (nouveau: 0 = 5 GT/s, 1/3 = 2.5, 2 = 8) */
    uint32_t khz[NV_DOMS];
} nv_perf;

typedef struct { uint8_t pstate, index; } nv_cstep_e;   /* a P-state's highest clock step */
typedef struct { uint32_t khz; uint8_t volt; } nv_cstep_x;
typedef struct { uint8_t domain, percent; uint32_t min, max; } nv_boost_s;
typedef struct {
    uint8_t    pstate;
    uint32_t   min, max;
    int        ns;
    nv_boost_s s[NV_BOOST_DOMS];
} nv_boost_e;

enum { NV_VOLT_NONE, NV_VOLT_GPIO, NV_VOLT_PWM };
typedef struct {
    int      type;
    uint32_t min_uv, max_uv, base_uv;
    int32_t  step_uv;         /* per VID step (the K80's is -12,500) */
    uint8_t  vidmask, ranged;
} nv_volt;

typedef struct { uint8_t mode, link; uint32_t min, max; int32_t arg[6]; } nv_vmap;
typedef struct { uint8_t line, log0, log1, def; } nv_vid_gpio;   /* DCB GPIO: VID bit i's line, logic, power-on state */

typedef struct {
    int         nperf;
    nv_perf     perf[NV_PS_MAX];
    int         ncse, ncsx;
    nv_cstep_e  cse[NV_PS_MAX];
    nv_cstep_x  csx[NV_CSTEP_MAX];
    int         nboost;
    nv_boost_e  boost[NV_PS_MAX];
    nv_volt     volt;
    int         nvmap;
    uint8_t     vmap_max0, vmap_max1;
    nv_vmap     vmap[NV_VMAP_MAX];
    int         nvid;         /* VID bits with a GPIO line */
    nv_vid_gpio vid[8];
} nv_pstates;

typedef struct {
    uint32_t reg, refclk;     /* refclk 0 = the caller's (gk104 reads it from the dividers) */
    uint32_t vco_min, vco_max, in_min, in_max;   /* kHz */
    uint8_t  m_min, m_max, n_min, n_max, p_min, p_max;
} nv_pll_limits;

/* One clock step of a P-state, the way nouveau builds its cstates (nvkm_pstate_new/_cstate_new). */
typedef struct {
    uint8_t  volt;
    uint32_t khz[NV_DOMS];    /* 0 = leave that domain */
} nv_cstate;

int nv_pstates_read(const nv_vbios *vb, nv_pstates *ps);          /* 0 = a perf table was found */
const nv_perf *nv_pstate_find(const nv_pstates *ps, uint8_t id);
/* cstate i (0 = the lowest) of P-state id; -1 = none. Count: nv_cstate_count. */
int nv_cstate_count(const nv_pstates *ps, uint8_t id);
int nv_cstate_get(const nv_pstates *ps, uint8_t id, int i, nv_cstate *cs);
int nv_pll_limits_read(const nv_vbios *vb, uint32_t reg, nv_pll_limits *l);   /* 0 = found */

/* A voltage map id to microvolts for this chip's speedo and temperature (C); < 0 = no map.
 * nouveau nvkm_volt_map. */
int32_t nv_volt_map(const nv_pstates *ps, uint8_t id, int32_t speedo, int32_t temp);
/* The lowest VID whose voltage is >= uv (ranged GPIO regulators); -1 = none. uv_out: its voltage. */
int     nv_volt_vid(const nv_volt *v, uint32_t uv, uint32_t *uv_out);
uint32_t nv_volt_of_vid(const nv_volt *v, int vid);

/* gt215_pll_calc without fN: N, M, P for freq from refclk; the result never exceeds freq (nouveau
 * rounds N to nearest, which can land above a VBIOS limit). Returns the frequency, 0 = none. */
uint32_t nv_pll_calc(const nv_pll_limits *l, uint32_t refclk, uint32_t freq, int *N, int *M, int *P);

#pragma GCC visibility pop
