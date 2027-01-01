/*
 * nv_clk.c — read the clocks a Kepler (GK104/GK110/GK210) GPU is running at
 *
 * Read-only: the PLL and divider registers, decoded the way nouveau's
 * drivers/gpu/drm/nouveau/nvkm/subdev/clk/gk104.c does (read_vco, read_pll,
 * read_div, read_mem, read_clk), ported to BootAI. That file's notice:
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
