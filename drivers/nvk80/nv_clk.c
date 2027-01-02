/*
 * nv_clk.c — the clocks a Kepler (GK104/GK110/GK210) GPU is running at, and setting them
 *
 * The PLL and divider registers, decoded the way nouveau's
 * drivers/gpu/drm/nouveau/nvkm/subdev/clk/gk104.c does (read_vco, read_pll,
 * read_div, read_mem, read_clk), ported to BootAI; and the way it sets them (calc_div, calc_src,
 * calc_pll, calc_clk, gk104_clk_prog and its stages): nv_clk_calc and nv_clk_prog. That file's notice:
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

#include "nv_internal.h"
#include "nv_pstate.h"

typedef struct {
    const nv_gpu *g;
    uint32_t crystal;
    int depth;            /* recursion guard: a PLL fed by itself reads 0 */
} clk_ctx;

static uint32_t read_div(clk_ctx *c, int doff, uint32_t dsrc, uint32_t dctl);
static uint32_t read_pll(clk_ctx *c, uint32_t pll);

static uint32_t rd(clk_ctx *c, uint32_t off) { return nv_rd32(c->g, off); }

static uint32_t read_vco(clk_ctx *c, uint32_t dsrc) {
    uint32_t ssrc = rd(c, dsrc);
    if (!(ssrc & 0x00000100))
        return read_pll(c, 0x00e800);
    return read_pll(c, 0x00e820);
}

static uint32_t read_pll(clk_ctx *c, uint32_t pll) {
    uint32_t ctrl = rd(c, pll + 0x00);
    uint32_t coef = rd(c, pll + 0x04);
    uint32_t P = (coef & 0x003f0000) >> 16;
    uint32_t N = (coef & 0x0000ff00) >> 8;
    uint32_t M = (coef & 0x000000ff) >> 0;
    uint32_t sclk;
    uint16_t fN = 0xf000;

    if (!(ctrl & 0x00000001) || ctrl == 0xFFFFFFFFu || c->depth > 4)
        return 0;
    c->depth++;

    switch (pll) {
    case 0x00e800:
    case 0x00e820:
        sclk = c->crystal;
        P = 1;
        break;
    case 0x132000:
        sclk = read_pll(c, 0x132020);
        P = (coef & 0x10000000) ? 2 : 1;
        break;
    case 0x132020:
        sclk = read_div(c, 0, 0x137320, 0x137330);
        fN   = (uint16_t)(rd(c, pll + 0x10) >> 16);
        break;
    case 0x137000:
    case 0x137020:
    case 0x137040:
    case 0x1370e0:
        sclk = read_div(c, (int)((pll & 0xff) / 0x20), 0x137120, 0x137140);
        break;
    default:
        c->depth--;
        return 0;
    }
    c->depth--;

    if (P == 0)
        P = 1;
    if (M == 0)
        return 0;   /* nouveau would divide by zero; an unprogrammed PLL reads 0 here */

    sclk = (sclk * N) + (((uint16_t)(fN + 4096) * sclk) >> 13);
    return sclk / (M * P);
}

static uint32_t read_div(clk_ctx *c, int doff, uint32_t dsrc, uint32_t dctl) {
    uint32_t ssrc = rd(c, dsrc + (uint32_t)(doff * 4));
    uint32_t sctl = rd(c, dctl + (uint32_t)(doff * 4));

    switch (ssrc & 0x00000003) {
    case 0:
        if ((ssrc & 0x00030000) != 0x00030000)
            return c->crystal;
        return 108000;
    case 2:
        return 100000;
    case 3:
        if (sctl & 0x80000000) {
            uint32_t sclk = read_vco(c, dsrc + (uint32_t)(doff * 4));
            uint32_t sdiv = (sctl & 0x0000003f) + 2;
            return (sclk * 2) / sdiv;
        }
        return read_vco(c, dsrc + (uint32_t)(doff * 4));
    default:
        return 0;
    }
}

static uint32_t read_mem(clk_ctx *c) {
    switch (rd(c, 0x1373f4) & 0x0000000f) {
    case 1: return read_pll(c, 0x132020);
    case 2: return read_pll(c, 0x132000);
    default: return 0;
    }
}

static uint32_t read_clk(clk_ctx *c, int idx) {
    uint32_t sctl = rd(c, 0x137250 + (uint32_t)(idx * 4));
    uint32_t sclk, sdiv;

    if (idx < 7) {
        uint32_t ssel = rd(c, 0x137100);
        if (ssel & (1u << idx)) {
            sclk = read_pll(c, 0x137000 + (uint32_t)(idx * 0x20));
            sdiv = 1;
        } else {
            sclk = read_div(c, idx, 0x137160, 0x1371d0);
            sdiv = 0;
        }
    } else {
        uint32_t ssrc = rd(c, 0x137160 + (uint32_t)(idx * 0x04));
        if ((ssrc & 0x00000003) == 0x00000003) {
            sclk = read_div(c, idx, 0x137160, 0x1371d0);
            if (ssrc & 0x00000100) {
                if (ssrc & 0x40000000)
                    sclk = read_pll(c, 0x1370e0);
                sdiv = 1;
            } else {
                sdiv = 0;
            }
        } else {
            sclk = read_div(c, idx, 0x137160, 0x1371d0);
            sdiv = 0;
        }
    }

    if (sctl & 0x80000000) {
        if (sdiv)
            sdiv = ((sctl & 0x00003f00) >> 8) + 2;
        else
            sdiv = ((sctl & 0x0000003f) >> 0) + 2;
        return (sclk * 2) / sdiv;
    }
    return sclk;
}

void nv_clk_read(const nv_gpu *g, uint32_t crystal_khz, nv_clocks *o) {
    clk_ctx c = { g, crystal_khz, 0 };
    o->mem    = read_mem(&c);
    o->gpc    = read_clk(&c, 0x00);
    o->rop    = read_clk(&c, 0x01);
    o->hubk07 = read_clk(&c, 0x02);
    o->hubk06 = read_clk(&c, 0x07);
    o->hubk01 = read_clk(&c, 0x08);
    o->pmu    = read_clk(&c, 0x0c);
    o->vdec   = read_clk(&c, 0x0e);
}

/* ---- setting them (gk104_clk_calc / gk104_clk_prog) ---- */

static uint32_t calc_div(uint32_t ref, uint32_t freq, uint32_t *ddiv) {
    uint32_t div = (ref * 2) / freq;
    if (div > 65) div = 65;
    if (div < 2) div = 2;
    *ddiv = div - 2;
    return (ref * 2) / div;
}

static uint32_t calc_src(clk_ctx *c, int idx, uint32_t freq, uint32_t *dsrc, uint32_t *ddiv) {
    *ddiv = 0;
    switch (freq) {   /* one of the fixed frequencies */
    case 27000:
    case 108000:
        *dsrc = freq == 108000 ? 0x00030000u : 0;
        return freq;
    case 100000:
        *dsrc = 0x00000002;
        return freq;
    default:
        *dsrc = 0x00000003;
        break;
    }
    uint32_t sclk = read_vco(c, 0x137160 + (uint32_t)(idx * 4));   /* the closest divider */
    if (idx < 7) sclk = calc_div(sclk, freq, ddiv);
    return sclk;
}

static uint32_t calc_pll(clk_ctx *c, const nv_vbios *vb, int idx, uint32_t freq, uint32_t *coef) {
    nv_pll_limits l;
    if (nv_pll_limits_read(vb, 0x137000u + (uint32_t)(idx * 0x20), &l) != 0) return 0;
    uint32_t refclk = read_div(c, idx, 0x137120, 0x137140);
    int N = 0, M = 0, P = 0;
    uint32_t f = nv_pll_calc(&l, refclk, freq, &N, &M, &P);
    if (!f) return 0;
    *coef = ((uint32_t)P << 16) | ((uint32_t)N << 8) | (uint32_t)M;
    return f;
}

static uint32_t udiff(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }

static void calc_clk(clk_ctx *c, const nv_vbios *vb, nv_clk_plan *p, int idx, uint32_t freq, uint32_t hubk06) {
    nv_clk_eng *e = &p->eng[idx];
    if (!freq) return;
    uint32_t src0, div0, div1D, div1P = 0, clk1 = 0;
    uint32_t clk0 = calc_src(c, idx, freq, &src0, &div0);   /* dividers only */
    clk0 = calc_div(clk0, freq, &div1D);
    if (clk0 != freq && (0x0000ff87u & (1u << idx))) {      /* closer through a PLL? */
        if (idx <= 7) clk1 = calc_pll(c, vb, idx, freq, &e->coef);
        else clk1 = hubk06;
        clk1 = clk1 ? calc_div(clk1, freq, &div1P) : 0;
    }
    if (udiff(freq, clk0) <= udiff(freq, clk1)) {
        e->dsrc = src0;
        if (div0) e->ddiv |= 0x80000000u | div0;
        if (div1D) e->mdiv |= 0x80000000u | div1D;
        e->ssel = 0;
        e->freq = clk0;
        e->coef = 0;
    } else {
        if (div1P) e->mdiv |= 0x80000000u | (div1P << 8);
        e->ssel = 1u << idx;
        e->dsrc = 0x40000100u;
        e->freq = clk1;
    }
}

int nv_clk_calc(const nv_gpu *g, uint32_t crystal_khz, const nv_vbios *vb, const uint32_t *khz,
                nv_clk_plan *p) {
    clk_ctx c = { g, crystal_khz, 0 };
    uint8_t *z = (uint8_t *)p;
    for (uint32_t i = 0; i < sizeof *p; i++) z[i] = 0;
    calc_clk(&c, vb, p, 0x00, khz[NV_DOM_GPC], 0);
    calc_clk(&c, vb, p, 0x01, khz[NV_DOM_ROP], 0);
    calc_clk(&c, vb, p, 0x02, khz[NV_DOM_HUBK07], 0);
    calc_clk(&c, vb, p, 0x07, khz[NV_DOM_HUBK06], 0);
    calc_clk(&c, vb, p, 0x08, khz[NV_DOM_HUBK01], khz[NV_DOM_HUBK06]);
    calc_clk(&c, vb, p, 0x0c, khz[NV_DOM_PMU], khz[NV_DOM_HUBK06]);
    calc_clk(&c, vb, p, 0x0e, khz[NV_DOM_VDEC], khz[NV_DOM_HUBK06]);
    for (int i = 0; i < 16; i++) {
        int d = nv_clk_dom_of(i);
        if (d >= 0 && khz[d] && !p->eng[i].freq) return -1;   /* asked for, and no path reaches it */
    }
    return 0;
}

int nv_clk_dom_of(int idx) {
    switch (idx) {
    case 0x00: return NV_DOM_GPC;
    case 0x01: return NV_DOM_ROP;
    case 0x02: return NV_DOM_HUBK07;
    case 0x07: return NV_DOM_HUBK06;
    case 0x08: return NV_DOM_HUBK01;
    case 0x0c: return NV_DOM_PMU;
    case 0x0e: return NV_DOM_VDEC;
    default: return -1;
    }
}

/* poll BAR0 off until (v & mask) == want, 2 s at most (nouveau's nvkm_msec(2000)); 0 = met */
static int wait_reg(const nv_gpu *g, uint32_t off, uint32_t mask, uint32_t want) {
    for (int i = 0; i < 2000; i++) {
        if ((nv_rd32(g, off) & mask) == want) return 0;
        nv_stall_us(1000);
    }
    return -1;
}

static int mask_reg(const nv_gpu *g, uint32_t off, uint32_t mask, uint32_t v) {
    return nv_wr32(g, off, (nv_rd32(g, off) & ~mask) | v);
}

/* gk104_clk_prog: its seven stages over the engines, each engine with a frequency. 0 = done; else
 * -(1 + the stage) whose write was refused or whose wait timed out (the engine: *bad) */
int nv_clk_prog(const nv_gpu *g, const nv_clk_plan *p, int *bad) {
    static const uint16_t stage_mask[7] = { 0x007f, 0x007f, 0xff80, 0x00ff, 0xff80, 0x007f, 0xff80 };
    for (int s = 0; s < 7; s++) {
        for (int j = 0; j < 16; j++) {
            const nv_clk_eng *e = &p->eng[j];
            if (!(stage_mask[s] & (1u << j)) || !e->freq) continue;
            uint32_t o4 = (uint32_t)(j * 4), pll = 0x137000u + (uint32_t)(j * 0x20);
            int rc = 0;
            switch (s) {
            case 0:   /* divider programming */
                if (!e->ssel)
                    rc = mask_reg(g, 0x1371d0 + o4, 0x8000003f, e->ddiv) || nv_wr32(g, 0x137160 + o4, e->dsrc);
                break;
            case 1:   /* select divider mode */
                rc = mask_reg(g, 0x137100, 1u << j, 0) || wait_reg(g, 0x137100, 1u << j, 0);
                break;
            case 2:
                rc = mask_reg(g, 0x137160 + o4, 0x00000100, 0);
                break;
            case 3:   /* (maybe) program the PLL */
                rc = mask_reg(g, pll, 0x00000004, 0) || mask_reg(g, pll, 0x00000001, 0);
                if (!rc && e->coef) {
                    rc = nv_wr32(g, pll + 0x04, e->coef) || mask_reg(g, pll, 0x00000001, 0x00000001) ||
                         mask_reg(g, pll, 0x00000010, 0) || wait_reg(g, pll, 0x00020000, 0x00020000) ||
                         mask_reg(g, pll, 0x00000010, 0x00000010) || mask_reg(g, pll, 0x00000004, 0x00000004);
                }
                break;
            case 4:   /* final divider */
                rc = mask_reg(g, 0x137250 + o4, e->ssel ? 0x00003f00u : 0x0000003fu, e->mdiv);
                break;
            case 5:   /* (maybe) select PLL mode */
                if (e->ssel)
                    rc = mask_reg(g, 0x137100, 1u << j, e->ssel) || wait_reg(g, 0x137100, 1u << j, e->ssel);
                break;
            default:
                if (e->ssel)
                    rc = mask_reg(g, 0x137160 + o4, 0x40000000, 0x40000000) ||
                         mask_reg(g, 0x137160 + o4, 0x00000100, 0x00000100);
                break;
            }
            if (rc) {
                if (bad) *bad = j;
                return -(1 + s);
            }
        }
    }
    return 0;
}
