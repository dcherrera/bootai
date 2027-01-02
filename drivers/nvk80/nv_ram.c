/*
 * nv_ram.c — the GDDR5 memory reclock (K80 Phase 7): the VBIOS's memory configs, the switch planned as
 * a script (nv_ram_gddr5.c) and run by the host over BAR0 (see nv_ram.h)
 *
 * A port of nouveau's drivers/gpu/drm/nouveau/nvkm/subdev/fb/ramgk104.c (gk104_ram_new_,
 * gk104_ram_ctor_data, gk104_ram_init, gk104_ram_train_init_0, gk104_ram_calc, gk104_ram_calc_data,
 * gk104_pll_calc_hiclk, gk104_ram_calc_xits, gk104_ram_prog_0, gk104_ram_prog, gk104_ram_nuts),
 * ramfuc.h (the register cache), clk/pllgt215.c (gt215_pll_calc with fN) and pmu/fuc/memx.fuc
 * (what ENTER and LEAVE do, done here from the host). Those files' notice:
 *
 * Copyright 2013 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Ben Skeggs
 */

#include "nv_ram.h"

#define PMU_OUTPUT     0x10a7c0u   /* the PMU falcon's I/O NV_PPWR_OUTPUT, _SET, _CLR from BAR0 */
#define PMU_OUTPUT_SET 0x10a7e0u
#define PMU_OUTPUT_CLR 0x10a7e4u
#define FB_PAUSE       0x00000004u

/* ---- the register cache and the script (ramfuc.h) ---- */

nv_rf_reg *nv_rf(nv_ram *r, uint32_t addr) {
    for (int i = 0; i < r->nrf; i++)
        if (r->rf[i].addr == addr) return &r->rf[i];
    if (r->nrf >= NV_RF_MAX) {
        r->overflow = 1;
        return &r->rf[0];
    }
    nv_rf_reg *x = &r->rf[r->nrf++];
    x->addr = addr;
    x->stride = 0;
    x->mask = 1;
    x->data = 0xdeadbeefu;
    x->seq = 0;   /* sequences start at 1: the first read goes to the die */
    x->force = 0;
    return x;
}

uint32_t nv_rf_rd(nv_ram *r, nv_rf_reg *x) {
    if (x->seq != r->seq) {
        x->data = nv_rd32(r->g, x->addr);
        x->seq = r->seq;
    }
    return x->data;
}

void nv_mx(nv_ram *r, uint8_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (r->nops >= NV_MX_MAX) {
        r->overflow = 1;
        return;
    }
    nv_mx_op *o = &r->ops[r->nops++];
    o->op = op;
    o->a = a;
    o->b = b;
    o->c = c;
    o->d = d;
}

void nv_rf_wr(nv_ram *r, nv_rf_reg *x, uint32_t v) {
    x->seq = r->seq;
    x->data = v;
    uint32_t off = 0;
    for (uint32_t m = x->mask; m > 0; m = (m & ~1u) >> 1) {
        if (m & 1) nv_mx(r, NV_MX_WR, x->addr + off, v, 0, 0);
        off += x->stride;
    }
}

uint32_t nv_rf_mask(nv_ram *r, nv_rf_reg *x, uint32_t m, uint32_t v) {
    uint32_t t = nv_rf_rd(r, x);
    if (t != ((t & ~m) | v) || x->force) {
        nv_rf_wr(r, x, (t & ~m) | v);
        x->force = 0;
    }
    return t;
}

/* gk104_ram_nuts: the partitions configured otherwise get the register's per-partition copy */
void nv_ram_nuts(nv_ram *r, uint32_t raddr, uint32_t mask_, uint32_t data_, uint32_t copy) {
    nv_rf_reg *x = nv_rf(r, raddr);
    uint32_t addr = 0x110000u + (x->addr & 0xfffu), mask = mask_ | copy, data = (data_ & mask_) | (x->data & copy);
    for (uint32_t i = 0; i < 16; i++, addr += 0x1000u) {
        if (!(r->pnuts & (1u << i))) continue;
        uint32_t prev = nv_rd32(r->g, addr);
        nv_mx(r, NV_MX_WR, addr, (prev & ~mask) | data, 0, 0);
    }
}

/* ---- the board's memory configs (gk104_ram_new_, gk104_ram_ctor_data) ---- */

static void diff_of(nv_ramcfg *d, const nv_ramcfg *p, const nv_ramcfg *n) {
#define D(f) d->f |= p->f != n->f
    D(rammap_11_0a_03fe); D(rammap_11_09_01ff); D(rammap_11_0a_0400); D(rammap_11_0a_0800); D(rammap_11_0b_01f0);
    D(rammap_11_0b_0200); D(rammap_11_0d); D(rammap_11_0f); D(rammap_11_0e); D(rammap_11_0b_0800);
    D(rammap_11_0b_0400); D(ramcfg_11_01_01); D(ramcfg_11_01_02); D(ramcfg_11_01_10); D(ramcfg_11_02_03);
    D(ramcfg_11_08_20); D(timing_20_30_07);
#undef D
}

/* the DCB GPIO line for function func: its register and drive bits for logic state 0/1 */
static int gpio_of(const nv_vbios *vb, uint8_t func, uint32_t *reg, uint32_t f[2]) {
    uint16_t dcb = nv_vb_rd16(vb, 0x36);
    if (!dcb || nv_vb_rd08(vb, dcb) < 0x30) return -1;
    uint16_t t = nv_vb_rd16(vb, dcb + 0x0a);
    if (!t || nv_vb_rd08(vb, t) != 0x41) return -1;
    uint8_t hdr = nv_vb_rd08(vb, t + 1), cnt = nv_vb_rd08(vb, t + 2), len = nv_vb_rd08(vb, t + 3);
    for (int i = 0; i < cnt; i++) {
        uint32_t e = t + hdr + (uint32_t)i * len, info = nv_vb_rd32(vb, e);
        uint8_t i1 = nv_vb_rd08(vb, e + 4);
        if (((info >> 8) & 0xff) != func) continue;
        *reg = 0x00d610u + (info & 0x3f) * 4u;
        f[0] = (uint32_t)(((i1 >> 4) & 3) ^ 2) << 12;
        f[1] = (uint32_t)(((i1 >> 6) & 3) ^ 2) << 12;
        return 0;
    }
    return -1;
}

int nv_ram_ctor(nv_ram *r, const nv_gpu *g, const nv_vbios *vb, uint32_t crystal, const char **why) {
    uint8_t *z = (uint8_t *)r;
    for (uint32_t k = 0; k < sizeof *r; k++) z[k] = 0;
    r->g = g;
    r->vb = vb;
    r->crystal = crystal;
    uint8_t strap = (uint8_t)((nv_rd32(g, NV_PSTRAPS) & 0x3c) >> 2), ramcfg = nv_ramcfg_index(vb, strap);
    r->parts = nv_rd32(g, 0x022438);
    r->pmask = nv_rd32(g, 0x022554);
    if (r->parts > 16) {
        *why = "partition count unreadable";
        return -1;
    }
    for (uint32_t i = 0, tmp = 0; i < r->parts; i++) {
        if (r->pmask & (1u << i)) continue;
        uint32_t cfg1 = nv_rd32(g, 0x110204 + i * 0x1000);
        if (tmp && tmp != cfg1) {
            r->pnuts |= 1u << i;
            continue;
        }
        tmp = cfg1;
    }
    for (int i = 0; i < NV_RAM_CFGS; i++) {
        int rc = nv_ramcfg_read(vb, i, ramcfg, &r->cfg[i].bios);
        if (rc == -1) break;
        if (rc) {
            *why = "a rammap/ramcfg/timing entry in a form the gk104 path refuses";
            return -1;
        }
        if (i > 0) diff_of(&r->diff, &r->cfg[i - 1].bios, &r->cfg[i].bios);
        r->ncfg = i + 1;
    }
    if (!r->ncfg) {
        *why = "no rammap in the VBIOS";
        return -1;
    }
    if (nv_pll_limits_read(vb, 0x132020, &r->refpll) != 0 || nv_pll_limits_read(vb, 0x132000, &r->mempll) != 0) {
        *why = "no memory PLL limits in the VBIOS";
        return -1;
    }
    r->have_mv = gpio_of(vb, 0x18, &r->gpio_mv, r->func_mv) == 0;
    r->have_2e = gpio_of(vb, 0x2e, &r->gpio_2e, r->func_2e) == 0;
    return 0;
}

/* gk104_ram_init: the rammap's init scripts (each but the mode devinit left), then the link-training
 * patterns. Once a boot, before the first switch. */
static int init_rd_wr(nv_ram *r, int run_scripts, const char **why);

/* ---- PLLs ---- */

/* gt215_pll_calc with fN (nouveau: N rounded down, fN the remainder in 1/8192ths, less 4096) */
static uint32_t pll_calc_fn(const nv_pll_limits *l, uint32_t refclk, uint32_t freq, int *pN, int *pfN, int *pM, int *pP) {
    int P = (int)(l->vco_max / freq);
    if (P > l->p_max) P = l->p_max;
    if (P < l->p_min) P = l->p_min;
    int lM = (int)((refclk + l->in_max) / l->in_max), hM = (int)((refclk + l->in_min) / l->in_min);
    if (lM < l->m_min) lM = l->m_min;
    if (hM > l->m_max) hM = l->m_max;
    if (lM > hM) lM = hM;
    for (int M = lM; M <= hM; M++) {
        uint32_t tmp = freq * (uint32_t)P * (uint32_t)M;
        int N = (int)(tmp / refclk), fN = (int)(tmp % refclk);
        if (fN < (int)(refclk / 2)) N--;
        fN = (int)(tmp - (uint32_t)N * refclk);
        if (N < l->n_min) continue;
        if (N > l->n_max) break;
        *pN = N;
        *pM = M;
        *pP = P;
        *pfN = (int)((((uint32_t)fN << 13) + refclk / 2) / refclk);
        *pfN = (*pfN - 4096) & 0xffff;
        return freq;
    }
    return 0;
}

static int pll_output(int fN, int M, int N, int P, int clk) {
    return (int)(((int64_t)clk * N + (((uint16_t)(fN + 4096) * (int64_t)clk) >> 13)) / (M * P));
}

/* gk104_pll_calc_hiclk: refpll (M1 1, fN1) feeding mempll (M2 1, P2 1) */
static int pll_calc_hiclk(int target, int crystal, int *N1, int *fN1, int *M1, int *P1, int *N2, int *M2, int *P2) {
    int best_err = target, upper = 0;
    *M1 = 1; /* M has to be 1, otherwise it gets unstable */
    *M2 = 1;
    *P2 = 1; /* can be 1 or 2, sticking with 1 for simplicity */
    for (int p_ref = 0x7; p_ref >= 0x5; --p_ref) {
        for (int n_ref = 0x25; n_ref <= 0x2b; ++n_ref) {
            int cur_clk = pll_output(0, 1, n_ref, p_ref, crystal), cur_N = target / cur_clk;
            int cur_err = target - pll_output(0xf000, 1, cur_N, 1, cur_clk);
            if (cur_err < best_err) {
                best_err = cur_err;
                *N2 = cur_N;
                *N1 = n_ref;
                *P1 = p_ref;
                upper = 0;
            }
            cur_N += 1;
            cur_err = pll_output(0xf000, 1, cur_N, 1, cur_clk) - target;
            if (cur_err < best_err) {
                best_err = cur_err;
                *N2 = cur_N;
                *N1 = n_ref;
                *P1 = p_ref;
                upper = 1;
            }
        }
    }
    /* adjust fN to get closer to the target clock */
    *fN1 = (uint16_t)((((best_err / *N2 * *P2) * (*P1 * *M1)) << 13) / crystal);
    if (upper) *fN1 = (uint16_t)(1 - *fN1);
    return pll_output(*fN1, 1, *N1, *P1, crystal);
}

/* ---- the plan (gk104_ram_calc / _calc_data / _calc_xits) ---- */

static int calc_data(nv_ram *r, uint32_t khz, nv_ram_data *d) {
    uint32_t mhz = khz / 1000;
    for (int i = 0; i < r->ncfg; i++) {
        if (mhz >= r->cfg[i].bios.rammap_min && mhz <= r->cfg[i].bios.rammap_max) {
            *d = r->cfg[i];
            d->freq = khz;
            d->idx = i;
            return 0;
        }
    }
    return -1;
}

static uint32_t mr_reg(int i) {
    static const uint16_t lo[16] = { 0xf300, 0xf330, 0xf334, 0xf338, 0xf33c, 0xf340, 0xf344, 0xf348, 0xf354, 0, 0, 0,
                                     0, 0, 0, 0xf34c };
    return lo[i] ? 0x100000u | lo[i] : 0;
}

static int calc_xits(nv_ram *r, nv_ram_data *next) {
    r->seq++;   /* ram_init: a new script, registers read afresh */
    r->nops = 0;
    r->overflow = 0;
    r->mode = next->freq > r->refpll.vco_max ? 2 : 1;
    r->from = (int)(RD(0x1373f4) & 0x0000000f);
    if (r->mode == 2) {
        int ret = pll_calc_hiclk((int)next->freq, (int)r->crystal, &r->N1, &r->fN1, &r->M1, &r->P1, &r->N2, &r->M2, &r->P2);
        if (ret <= 0) return -1;
    } else {
        if (!pll_calc_fn(&r->refpll, r->refpll.refclk ? r->refpll.refclk : r->crystal, next->freq, &r->N1, &r->fN1,
                         &r->M1, &r->P1))
            return -1;
    }
    for (int i = 0; i < 16; i++)
        if (mr_reg(i)) r->mr[i] = RD(mr_reg(i));
    r->freq = next->freq;
    if (nv_gddr5_mr(r, r->pnuts != 0) != 0) return -1;
    return nv_ram_calc_gddr5(r);
}

static int ramcfg_eq(const nv_ramcfg *a, const nv_ramcfg *b) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (uint32_t i = 0; i < sizeof *a; i++)
        if (x[i] != y[i]) return 0;
    return 1;
}

/* the next script toward khz (from the die's current memory clock cur_khz); a transition step may come
 * first (ram->next = &xition), then the target. -1 = no config for a clock, or the plan failed. */
int nv_ram_calc(nv_ram *r, uint32_t cur_khz, uint32_t khz) {
    if (!r->next) {
        if (calc_data(r, cur_khz, &r->former) != 0 || calc_data(r, khz, &r->target) != 0) return -1;
        nv_ram_data *copy;
        if (r->target.freq < r->former.freq) {
            r->xition = r->target;
            copy = &r->former;
        } else {
            r->xition = r->former;
            copy = &r->target;
        }
        r->xition.bios.ramcfg_11_02_04 = copy->bios.ramcfg_11_02_04;
        r->xition.bios.ramcfg_11_02_03 = copy->bios.ramcfg_11_02_03;
        r->xition.bios.timing_20_30_07 = copy->bios.timing_20_30_07;
        r->next = &r->target;
        /* nouveau memcmp()s from the list head: the same rammap entry and the same fields */
        if (r->xition.idx != r->former.idx || !ramcfg_eq(&r->xition.bios, &r->former.bios)) r->next = &r->xition;
    } else {
        r->next = &r->target;
    }
    return calc_xits(r, r->next);
}

/* gk104_ram_prog_0: the rammap fields that differ between entries, for the entry of freq (kHz) */
static void prog_0(nv_ram *r, uint32_t freq) {
    uint32_t mhz = freq / 1000, mask, data;
    const nv_ramcfg *c = 0;
    for (int i = 0; i < r->ncfg && !c; i++)
        if (mhz >= r->cfg[i].bios.rammap_min && mhz <= r->cfg[i].bios.rammap_max) c = &r->cfg[i].bios;
    if (!c) return;
    const nv_ramcfg *d = &r->diff;
    const nv_gpu *g = r->g;
#define HMASK(a, m, v) nv_wr32(g, (a), (nv_rd32(g, (a)) & ~(m)) | (v))
    mask = data = 0;
    if (d->rammap_11_0a_03fe) { data |= (uint32_t)c->rammap_11_0a_03fe << 12; mask |= 0x001ff000; }
    if (d->rammap_11_09_01ff) { data |= c->rammap_11_09_01ff; mask |= 0x000001ff; }
    HMASK(0x10f468, mask, data);
    mask = data = 0;
    if (d->rammap_11_0a_0400) { data |= c->rammap_11_0a_0400; mask |= 0x00000001; }
    HMASK(0x10f420, mask, data);
    mask = data = 0;
    if (d->rammap_11_0a_0800) { data |= c->rammap_11_0a_0800; mask |= 0x00000001; }
    HMASK(0x10f430, mask, data);
    mask = data = 0;
    if (d->rammap_11_0b_01f0) { data |= c->rammap_11_0b_01f0; mask |= 0x0000001f; }
    HMASK(0x10f400, mask, data);
    mask = data = 0;
    if (d->rammap_11_0b_0200) { data |= (uint32_t)c->rammap_11_0b_0200 << 9; mask |= 0x00000200; }
    HMASK(0x10f410, mask, data);
    mask = data = 0;
    if (d->rammap_11_0d) { data |= (uint32_t)c->rammap_11_0d << 16; mask |= 0x00ff0000; }
    if (d->rammap_11_0f) { data |= (uint32_t)c->rammap_11_0f << 8; mask |= 0x0000ff00; }
    HMASK(0x10f440, mask, data);
    mask = data = 0;
    if (d->rammap_11_0e) { data |= (uint32_t)c->rammap_11_0e << 8; mask |= 0x0000ff00; }
    if (d->rammap_11_0b_0800) { data |= (uint32_t)c->rammap_11_0b_0800 << 7; mask |= 0x00000080; }
    if (d->rammap_11_0b_0400) { data |= (uint32_t)c->rammap_11_0b_0400 << 5; mask |= 0x00000020; }
    HMASK(0x10f444, mask, data);
#undef HMASK
}

/* ---- running the script: nouveau's PMU memx, from the host ---- */

static uint64_t g_exec_pause_us;   /* the last run's time between ENTER and LEAVE (stalls counted) */
int nv_ram_stop_at;                /* bring-up: run ops [0, K) then only the LEAVE (0 = all); gpu ram N set KHZ stop K */

/* each op in order; a WAIT that times out is counted (memx carries on past one too). 0 = every wait met */
int nv_ram_exec(nv_ram *r, int *timeouts) {
    const nv_gpu *g = r->g;
    int to = 0, paused = 0;
    uint64_t us = 0;
    /* every write checked first: a refusal half way would leave the memory paused */
    for (int i = 0; i < r->nops; i++)
        if (r->ops[i].op == NV_MX_WR && (!nv_wr_allowed(r->ops[i].a) || (r->ops[i].a & 3))) return -1;
    if (r->overflow || !nv_chip_ok(g, 0)) return -1;
    for (int i = 0; i < r->nops; i++) {
        const nv_mx_op *o = &r->ops[i];
        if (nv_ram_stop_at && i >= nv_ram_stop_at && o->op != NV_MX_LEAVE) continue;
        switch (o->op) {
        case NV_MX_WR:
            nv_wr32(g, o->a, o->b);
            break;
        case NV_MX_WAIT: {
            uint32_t n = (o->d + 999) / 1000, k = 0;
            while ((nv_rd32(g, o->a) & o->b) != o->c && k < n) {
                nv_stall_us(1);
                k++;
            }
            if ((nv_rd32(g, o->a) & o->b) != o->c) to++;
            us += k;
            break;
        }
        case NV_MX_NSEC:
            nv_stall_us((o->a + 999) / 1000);
            us += (o->a + 999) / 1000;
            break;
        case NV_MX_ENTER:
            /* memx_func_enter (GF119+) first clears host access (0x1620 bits 0xaa2 then 0, 0x26f0 bit 0):
             * from the PMU that is harmless, but on the test board it cut BAR0 itself, so a host-run script could not
             * even reach its LEAVE (every read 0xffffffff after). The host touches no VRAM while the
             * script runs, so only the FB pause is taken here. */
            nv_wr32(g, PMU_OUTPUT_SET, FB_PAUSE);
            for (int k = 0; k < 1000 && !(nv_rd32(g, PMU_OUTPUT) & FB_PAUSE); k++) nv_stall_us(1);
            if (!(nv_rd32(g, PMU_OUTPUT) & FB_PAUSE)) to++;
            paused = 1;
            us = 0;
            break;
        default:            /* memx_func_leave */
            nv_wr32(g, PMU_OUTPUT_CLR, FB_PAUSE);
            for (int k = 0; k < 1000 && (nv_rd32(g, PMU_OUTPUT) & FB_PAUSE); k++) nv_stall_us(1);
            if (nv_rd32(g, PMU_OUTPUT) & FB_PAUSE) to++;
            paused = 0;
            g_exec_pause_us = us;
            break;
        }
    }
    if (paused) return -1;   /* a script always leaves; one that did not is not ours */
    *timeouts = to;
    return to ? 1 : 0;
}

/* gk104_ram_prog: rammap fields for 1000 MHz, the script, then the fields for the new clock.
 * exec 0 = plan only. Returns 1 if a transition step ran and the target comes next. */
int nv_ram_prog(nv_ram *r, int exec, int *timeouts) {
    *timeouts = 0;
    if (exec) {
        prog_0(r, 1000);
        int rc = nv_ram_exec(r, timeouts);
        if (rc < 0) return -1;
        prog_0(r, r->next->freq);
    }
    return r->next == &r->xition;
}

void nv_ram_tidy(nv_ram *r) {
    r->next = 0;
    r->nops = 0;
}

uint64_t nv_ram_last_pause_us(void) { return g_exec_pause_us; }

/* ---- gk104_ram_init ---- */

typedef struct { const nv_gpu *g; uint32_t refused; } init_ctx;
static uint32_t ini_rd(void *c, uint32_t reg) { return nv_rd32(((init_ctx *)c)->g, reg); }
static void ini_wr(void *c, uint32_t reg, uint32_t v) {
    init_ctx *x = c;
    if (!nv_devinit_wr_ok(reg) || !nv_chip_ok(x->g, 0)) {
        x->refused++;
        return;
    }
    nv_phys_wr32(x->g->bar[0].base + reg, v);
}
static void ini_delay(void *c, uint32_t us) { (void)c; nv_stall_us(us); }

static int init_rd_wr(nv_ram *r, int run_scripts, const char **why) {
    const nv_gpu *g = r->g;
    if (run_scripts) {
        uint32_t first = 0;
        int cnt = nv_rammap_scripts(r->vb, &first);
        if (!cnt) {
            *why = "no rammap init scripts";
            return -1;
        }
        uint32_t save = nv_rd32(g, 0x10f65c) & 0x000000f0;
        init_ctx x = { g, 0 };
        /* one store per pointer, as nv_devinit.c: paired stores become a table of absolute addresses */
        nv_init_ops ops = { .ctx = &x };
        ops.rd32 = ini_rd;
        __asm__ volatile("" ::: "memory");
        ops.wr32 = ini_wr;
        __asm__ volatile("" ::: "memory");
        ops.delay_us = ini_delay;
        static nv_init in;
        for (int i = 0; i < cnt; i++) {
            if ((uint32_t)i == save >> 4) continue;   /* the mode devinit set up */
            uint32_t s = nv_rammap_script(r->vb, first, i);
            if (s > 0xffff) {
                *why = "a rammap script past 64 KB";
                return -1;
            }
            nv_wr32(g, 0x10f65c, (nv_rd32(g, 0x10f65c) & ~0xf0u) | ((uint32_t)i << 4));
            nv_init_begin(&in, r->vb, &ops, 1);
            int rc = nv_init_exec_at(&in, (uint16_t)s);
            if (rc != NV_INIT_OK || x.refused) {
                *why = x.refused ? "a rammap script write was refused" : "a rammap script failed";
                return -1;
            }
        }
        nv_wr32(g, 0x10f65c, (nv_rd32(g, 0x10f65c) & ~0xf0u) | save);
        nv_wr32(g, 0x10f584, nv_rd32(g, 0x10f584) & ~0x11000000u);
        nv_wr32(g, 0x10ecc0, 0xffffffff);
        nv_wr32(g, 0x10f160, nv_rd32(g, 0x10f160) | 0x00000010u);
    }
    /* gk104_ram_train_init(_0) */
    static nv_ram_train t;
    uint8_t strap = (uint8_t)((nv_rd32(g, NV_PSTRAPS) & 0x3c) >> 2);
    if (nv_ram_train_read(r->vb, nv_ramcfg_index(r->vb, strap), &t) != 0 || (t.mask & 0x03d3) != 0x03d3) {
        *why = "missing link training data";
        return -1;
    }
    for (uint32_t i = 0; i < 0x30; i++) {
        for (uint32_t j = 0; j < 8; j += 4) {
            nv_wr32(g, 0x10f968 + j, 0x00000000 | (i << 8));
            nv_wr32(g, 0x10f920 + j, 0x00000000 | t.type08[i] << 4 | t.type06[i]);
            nv_wr32(g, 0x10f918 + j, t.type00[i]);
            nv_wr32(g, 0x10f920 + j, 0x00000100 | t.type09[i] << 4 | t.type07[i]);
            nv_wr32(g, 0x10f918 + j, t.type01[i]);
        }
    }
    for (uint32_t j = 0; j < 8; j += 4) {
        for (uint32_t i = 0; i < 0x100; i++) {
            nv_wr32(g, 0x10f968 + j, i);
            nv_wr32(g, 0x10f900 + j, t.type04[i]);
        }
    }
    return 0;
}

/* once a boot, at the boot clock: with the memory already on the mempll (a switch ran, then this image was
 * reloaded) the init was done before that switch, and its scripts must not run again under it: 1 */
int nv_ram_init(nv_ram *r, const char **why) {
    if ((nv_rd32(r->g, 0x1373f4) & 3) == 2) return 1;
    return init_rd_wr(r, 1, why);
}

/* nv_wr_allowed: the FB controller and partitions, the memory PLLs and their selects, the PMU's output
 * register (the FB pause). Not 0x1620/0x26f0: clearing them cut BAR0 (see NV_MX_ENTER). */
int nv_ram_reg(uint32_t off) {
    if ((off >= 0x100700u && off < 0x100800u) || (off >= 0x10e000u && off < 0x120000u))
        return 1;                                                  /* PFB (not its straps), the FBPA partitions */
    if (off >= 0x132000u && off < 0x132100u) return 1;            /* refpll, mempll */
    if (off == 0x1373ecu || off == 0x1373f0u || off == 0x1373f4u || off == 0x137320u) return 1;
    return off == PMU_OUTPUT_SET || off == PMU_OUTPUT_CLR;
}
