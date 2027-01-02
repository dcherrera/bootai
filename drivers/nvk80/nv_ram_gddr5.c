/*
 * nv_ram_gddr5.c — the GDDR5 switch sequence as script ops (see nv_ram.h)
 *
 * A line-for-line port of nouveau's drivers/gpu/drm/nouveau/nvkm/subdev/fb/ramgk104.c
 * (gk104_ram_train, r1373f4_init, r1373f4_fini, gk104_ram_calc_gddr5) and fb/gddr5.c
 * (nvkm_gddr5_calc), its comments kept where they say why. Those files' notice:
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

static uint32_t mr_addr(int i) {
    switch (i) {
    case 0: return 0x10f300;
    case 1: return 0x10f330;
    case 2: return 0x10f334;
    case 3: return 0x10f338;
    case 4: return 0x10f33c;
    case 5: return 0x10f340;
    case 6: return 0x10f344;
    case 7: return 0x10f348;
    case 8: return 0x10f354;
    case 15: return 0x10f34c;
    default: return 0;
    }
}

int nv_gddr5_mr(nv_ram *r, int nuts) {
    const nv_ramcfg *b = &r->next->bios;
    int pd, lf, xd, vh, vr, vo, l3;
    int WL, CL, WR, at[2], dt, ds;
    int rq = r->freq < 1000000; /* XXX */

    xd = !b->ramcfg_DLLoff;
    if (b->ramcfg_ver != 0x11 || b->timing_ver != 0x20) return -1;
    pd = b->ramcfg_11_01_80;
    lf = b->ramcfg_11_01_40;
    vh = b->ramcfg_11_02_10;
    vr = b->ramcfg_11_02_04;
    vo = b->ramcfg_11_06;
    l3 = !b->ramcfg_11_07_02;

    WL = (int)((b->timing[1] & 0x00000f80) >> 7);
    CL = (int)(b->timing[1] & 0x0000001f);
    WR = (int)((b->timing[2] & 0x007f0000) >> 16);
    at[0] = b->timing_20_2e_c0;
    at[1] = b->timing_20_2e_30;
    dt = b->timing_20_2e_03;
    ds = b->timing_20_2f_03;

    if (WL < 1 || WL > 7 || CL < 5 || CL > 36 || WR < 4 || WR > 35) return -1;
    CL -= 5;
    WR -= 4;

    r->mr[0] &= ~0xf7fu;
    r->mr[0] |= (uint32_t)(WR & 0x0f) << 8;
    r->mr[0] |= (uint32_t)(CL & 0x0f) << 3;
    r->mr[0] |= (uint32_t)(WL & 0x07) << 0;

    r->mr[1] &= ~0x0bfu;
    r->mr[1] |= (uint32_t)(xd & 0x01) << 7;
    r->mr[1] |= (uint32_t)(at[0] & 0x03) << 4;
    r->mr[1] |= (uint32_t)(dt & 0x03) << 2;
    r->mr[1] |= (uint32_t)(ds & 0x03) << 0;

    /* this seems wrong, alternate field used for the broadcast on nuts vs non-nuts configs..
     * meh, it matches for now. */
    r->mr1_nuts = r->mr[1];
    if (nuts) {
        r->mr[1] &= ~0x030u;
        r->mr[1] |= (uint32_t)(at[1] & 0x03) << 4;
    }

    r->mr[3] &= ~0x020u;
    r->mr[3] |= (uint32_t)(rq & 0x01) << 5;

    r->mr[5] &= ~0x004u;
    r->mr[5] |= (uint32_t)l3 << 2;

    if (!vo) vo = (int)((r->mr[6] & 0xff0) >> 4);
    if (r->mr[6] & 0x001) pd = 1; /* binary driver does this.. bug? */
    r->mr[6] &= ~0xff1u;
    r->mr[6] |= (uint32_t)(vo & 0xff) << 4;
    r->mr[6] |= (uint32_t)(pd & 0x01) << 0;

    /* nouveau's NOTE00(vr): executed unconditionally */
    r->mr[7] &= ~0x300u;
    r->mr[7] |= (uint32_t)(vr & 0x03) << 8;
    r->mr[7] &= ~0x088u;
    r->mr[7] |= (uint32_t)(vh & 0x01) << 7;
    r->mr[7] |= (uint32_t)(lf & 0x01) << 3;

    r->mr[8] &= ~0x003u;
    r->mr[8] |= (uint32_t)(WR & 0x10) >> 3;
    r->mr[8] |= (uint32_t)(CL & 0x10) >> 4;
    return 0;
}

#define MR(i) mr_addr(i)

static void train(nv_ram *r, uint32_t mask, uint32_t data) {
    uint32_t addr = 0x110974;
    MASK(0x10f910, mask, data);
    MASK(0x10f914, mask, data);
    for (uint32_t i = 0; (data & 0x80000000u) && i < r->parts; addr += 0x1000, i++) {
        if (r->pmask & (1u << i)) continue;
        WAIT(addr, 0x0000000f, 0x00000000, 500000);
    }
}

static void r1373f4_init(nv_ram *r) {
    const uint32_t mcoef = ((uint32_t)(--r->P2) << 28) | ((uint32_t)r->N2 << 8) | (uint32_t)r->M2;
    const uint32_t rcoef = ((uint32_t)r->P1 << 16) | ((uint32_t)r->N1 << 8) | (uint32_t)r->M1;
    const uint32_t runk0 = (uint32_t)r->fN1 << 16;
    const uint32_t runk1 = (uint32_t)r->fN1;

    if (r->from == 2) {
        MASK(0x1373f4, 0x00000000, 0x00001100);
        MASK(0x1373f4, 0x00000000, 0x00000010);
    } else {
        MASK(0x1373f4, 0x00000000, 0x00010010);
    }
    MASK(0x1373f4, 0x00000003, 0x00000000);
    MASK(0x1373f4, 0x00000010, 0x00000000);

    /* (re)program refpll, if required */
    if ((RD(0x132024) & 0xffffffffu) != rcoef || (RD(0x132034) & 0x0000ffffu) != runk1) {
        MASK(0x132000, 0x00000001, 0x00000000);
        MASK(0x132020, 0x00000001, 0x00000000);
        WR(0x137320, 0x00000000);
        MASK(0x132030, 0xffff0000, runk0);
        MASK(0x132034, 0x0000ffff, runk1);
        WR(0x132024, rcoef);
        MASK(0x132028, 0x00080000, 0x00080000);
        MASK(0x132020, 0x00000001, 0x00000001);
        WAIT(0x137390, 0x00020000, 0x00020000, 64000);
        MASK(0x132028, 0x00080000, 0x00000000);
    }

    /* (re)program mempll, if required */
    if (r->mode == 2) {
        MASK(0x1373f4, 0x00010000, 0x00000000);
        MASK(0x132000, 0x80000000, 0x80000000);
        MASK(0x132000, 0x00000001, 0x00000000);
        MASK(0x132004, 0x103fffff, mcoef);
        MASK(0x132000, 0x00000001, 0x00000001);
        WAIT(0x137390, 0x00000002, 0x00000002, 64000);
        MASK(0x1373f4, 0x00000000, 0x00001100);
    } else {
        MASK(0x1373f4, 0x00000000, 0x00010100);
    }
    MASK(0x1373f4, 0x00000000, 0x00000010);
}

static void r1373f4_fini(nv_ram *r) {
    uint8_t v0 = r->next->bios.ramcfg_11_03_c0, v1 = r->next->bios.ramcfg_11_03_30;
    uint32_t tmp = RD(0x1373ec) & ~0x00030000u;
    WR(0x1373ec, tmp | ((uint32_t)v1 << 16));
    MASK(0x1373f0, (uint32_t)(~r->mode & 3), 0x00000000);
    if (r->mode == 2) {
        MASK(0x1373f4, 0x00000003, 0x00000002);
        MASK(0x1373f4, 0x00001100, 0x00000000);
    } else {
        MASK(0x1373f4, 0x00000003, 0x00000001);
        MASK(0x1373f4, 0x00010000, 0x00000000);
    }
    MASK(0x10f800, 0x00000030, (uint32_t)(v0 ^ v1) << 4);
}

/* a GPIO line's drive bits, then the trigger and a settle, if they changed */
static void gpio_func(nv_ram *r, uint32_t line_reg, uint32_t func, uint32_t nsec) {
    uint32_t temp = MASK(line_reg, 0x3000, func);
    if (temp != RD(line_reg)) {
        WR(0x00d604, 1);
        NSEC(nsec);
    }
}

int nv_ram_calc_gddr5(nv_ram *r) {
    const nv_ramcfg *n = &r->next->bios;
    int vc = !n->ramcfg_11_02_08;
    int mv = !n->ramcfg_11_02_04;
    uint32_t mask, data;

    MASK(0x10f808, 0x40000000, 0x40000000);
    nv_mx(r, NV_MX_ENTER, 0, 0, 0, 0);
    /* no display engine here: nouveau's 0x62c000 writes are skipped, as on a headless board */

    /* MR1: turn termination on early, for some reason.. */
    if ((r->mr[1] & 0x03c) != 0x030) {
        MASK(MR(1), 0x03c, r->mr[1] & 0x03c);
        nv_ram_nuts(r, MR(1), 0x03c, r->mr1_nuts & 0x03c, 0x000);
    }

    if (vc == 1 && r->have_2e) gpio_func(r, r->gpio_2e, r->func_2e[1], 20000);

    MASK(0x10f200, 0x00000800, 0x00000000);
    train(r, 0x01020000, 0x000c0000);

    WR(0x10f210, 0x00000000); /* REFRESH_AUTO = 0 */
    NSEC(1000);
    WR(0x10f310, 0x00000001); /* REFRESH */
    NSEC(1000);

    MASK(0x10f200, 0x80000000, 0x80000000);
    WR(0x10f314, 0x00000001); /* PRECHARGE */
    MASK(0x10f200, 0x80000000, 0x00000000);
    WR(0x10f090, 0x00000061);
    WR(0x10f090, 0xc000007f);
    NSEC(1000);

    WR(0x10f698, 0x00000000);
    WR(0x10f69c, 0x00000000);

    /* XXX (nouveau): there does appear to be some kind of condition here, simply modifying these bits
     * in the vbios from the default pl0 entries shows no change. however, the data does appear to be
     * correct and may be required for the transition back */
    mask = 0x800f07e0;
    data = 0x00030000;
    if (RD(0x10f978) & 0x00800000) data |= 0x00040000;
    data |= 0x800807e0;
    switch (n->ramcfg_11_03_c0) {
    case 3: data &= ~0x00000040u; break;
    case 2: data &= ~0x00000100u; break;
    case 1: data &= ~0x80000000u; break;
    case 0: data &= ~0x00000400u; break;
    }
    switch (n->ramcfg_11_03_30) {
    case 3: data &= ~0x00000020u; break;
    case 2: data &= ~0x00000080u; break;
    case 1: data &= ~0x00080000u; break;
    case 0: data &= ~0x00000200u; break;
    }
    if (n->ramcfg_11_02_80) mask |= 0x03000000;
    if (n->ramcfg_11_02_40) mask |= 0x00002000;
    if (n->ramcfg_11_07_10) mask |= 0x00004000;
    if (n->ramcfg_11_07_08) {
        mask |= 0x00000003;
    } else {
        mask |= 0x34000000;
        if (RD(0x10f978) & 0x00800000) mask |= 0x40000000;
    }
    MASK(0x10f824, mask, data);

    MASK(0x132040, 0x00010000, 0x00000000);

    if (r->from == 2 && r->mode != 2) {
        MASK(0x10f808, 0x00080000, 0x00000000);
        MASK(0x10f200, 0x18008000, 0x00008000);
        MASK(0x10f800, 0x00000000, 0x00000004);
        MASK(0x10f830, 0x00008000, 0x01040010);
        MASK(0x10f830, 0x01000000, 0x00000000);
        r1373f4_init(r);
        MASK(0x1373f0, 0x00000002, 0x00000001);
        r1373f4_fini(r);
        MASK(0x10f830, 0x00c00000, 0x00240001);
    } else if (r->from != 2 && r->mode != 2) {
        r1373f4_init(r);
        r1373f4_fini(r);
    }

    if (r->have_mv) gpio_func(r, r->gpio_mv, r->func_mv[mv], 64000);

    if (n->ramcfg_11_02_40 || n->ramcfg_11_07_10) {
        MASK(0x132040, 0x00010000, 0x00010000);
        NSEC(20000);
    }

    if (r->from != 2 && r->mode == 2) {
        MASK(0x10f800, 0x00000004, 0x00000000);
        MASK(0x1373f0, 0x00000000, 0x00000002);
        MASK(0x10f830, 0x00800001, 0x00408010);
        r1373f4_init(r);
        r1373f4_fini(r);
        MASK(0x10f808, 0x00000000, 0x00080000);
        MASK(0x10f200, 0x00808000, 0x00800000);
    } else if (r->from == 2 && r->mode == 2) {
        MASK(0x10f800, 0x00000004, 0x00000000);
        r1373f4_init(r);
        r1373f4_fini(r);
    }

    if (r->mode != 2) /*XXX*/ {
        if (n->ramcfg_11_07_40) MASK(0x10f670, 0x80000000, 0x80000000);
    }

    WR(0x10f65c, 0x00000011u * n->rammap_11_11_0c);
    WR(0x10f6b8, 0x01010101u * n->ramcfg_11_09);
    WR(0x10f6bc, 0x01010101u * n->ramcfg_11_09);

    if (!n->ramcfg_11_07_08 && !n->ramcfg_11_07_04) {
        WR(0x10f698, 0x01010101u * n->ramcfg_11_04);
        WR(0x10f69c, 0x01010101u * n->ramcfg_11_04);
    } else if (!n->ramcfg_11_07_08) {
        WR(0x10f698, 0x00000000);
        WR(0x10f69c, 0x00000000);
    }

    if (r->mode != 2) {
        uint32_t d = 0x01000100u * n->ramcfg_11_04;
        nv_rf(r, 0x10f694)->force = 1;   /* ram_nuke */
        MASK(0x10f694, 0xff00ff00, d);
    }

    data = r->mode == 2 && n->ramcfg_11_08_10 ? 0x00000080 : 0x00000000;
    MASK(0x10f60c, 0x00000080, data);

    mask = 0x00070000;
    data = 0x00000000;
    if (!n->ramcfg_11_02_80) data |= 0x03000000;
    if (!n->ramcfg_11_02_40) data |= 0x00002000;
    if (!n->ramcfg_11_07_10) data |= 0x00004000;
    if (!n->ramcfg_11_07_08) data |= 0x00000003;
    else data |= 0x74000000;
    MASK(0x10f824, mask, data);

    data = n->ramcfg_11_01_08 ? 0x00000000 : 0x00001000;
    MASK(0x10f200, 0x00001000, data);

    if (RD(0x10f670) & 0x80000000) {
        NSEC(10000);
        MASK(0x10f670, 0x80000000, 0x00000000);
    }

    data = n->ramcfg_11_08_01 ? 0x00100000 : 0x00000000;
    MASK(0x10f82c, 0x00100000, data);

    data = 0x00000000;
    if (n->ramcfg_11_08_08) data |= 0x00002000;
    if (n->ramcfg_11_08_04) data |= 0x00001000;
    if (n->ramcfg_11_08_02) data |= 0x00004000;
    MASK(0x10f830, 0x00007000, data);

    /* PFB timing */
    MASK(0x10f248, 0xffffffff, n->timing[10]);
    MASK(0x10f290, 0xffffffff, n->timing[0]);
    MASK(0x10f294, 0xffffffff, n->timing[1]);
    MASK(0x10f298, 0xffffffff, n->timing[2]);
    MASK(0x10f29c, 0xffffffff, n->timing[3]);
    MASK(0x10f2a0, 0xffffffff, n->timing[4]);
    MASK(0x10f2a4, 0xffffffff, n->timing[5]);
    MASK(0x10f2a8, 0xffffffff, n->timing[6]);
    MASK(0x10f2ac, 0xffffffff, n->timing[7]);
    MASK(0x10f2cc, 0xffffffff, n->timing[8]);
    MASK(0x10f2e8, 0xffffffff, n->timing[9]);

    data = mask = 0x00000000;
    if (r->diff.ramcfg_11_08_20) {
        if (n->ramcfg_11_08_20) data |= 0x01000000;
        mask |= 0x01000000;
    }
    MASK(0x10f200, mask, data);

    data = mask = 0x00000000;
    if (r->diff.ramcfg_11_02_03) {
        data |= (uint32_t)n->ramcfg_11_02_03 << 8;
        mask |= 0x00000300;
    }
    if (r->diff.ramcfg_11_01_10) {
        if (n->ramcfg_11_01_10) data |= 0x70000000;
        mask |= 0x70000000;
    }
    MASK(0x10f604, mask, data);

    data = mask = 0x00000000;
    if (r->diff.timing_20_30_07) {
        data |= (uint32_t)n->timing_20_30_07 << 28;
        mask |= 0x70000000;
    }
    if (r->diff.ramcfg_11_01_01) {
        if (n->ramcfg_11_01_01) data |= 0x00000100;
        mask |= 0x00000100;
    }
    MASK(0x10f614, mask, data);

    data = mask = 0x00000000;
    if (r->diff.timing_20_30_07) {
        data |= (uint32_t)n->timing_20_30_07 << 28;
        mask |= 0x70000000;
    }
    if (r->diff.ramcfg_11_01_02) {
        if (n->ramcfg_11_01_02) data |= 0x00000100;
        mask |= 0x00000100;
    }
    MASK(0x10f610, mask, data);

    mask = 0x33f00000;
    data = 0x00000000;
    if (!n->ramcfg_11_01_04) data |= 0x20200000;
    if (!n->ramcfg_11_07_80) data |= 0x12800000;
    /* XXX (nouveau): see note above about there probably being some condition for the 10f824 stuff
     * that uses ramcfg 3... */
    if (n->ramcfg_11_03_f0) {
        if (n->rammap_11_08_0c) {
            if (!n->ramcfg_11_07_80) mask |= 0x00000020;
            else data |= 0x00000020;
            mask |= 0x00000004;
        }
    } else {
        mask |= 0x40000020;
        data |= 0x00000004;
    }
    MASK(0x10f808, mask, data);

    WR(0x10f870, 0x11111111u * n->ramcfg_11_03_0f);

    data = mask = 0x00000000;
    if (r->diff.ramcfg_11_02_03) {
        data |= n->ramcfg_11_02_03;
        mask |= 0x00000003;
    }
    if (r->diff.ramcfg_11_01_10) {
        if (n->ramcfg_11_01_10) data |= 0x00000004;
        mask |= 0x00000004;
    }
    if ((MASK(0x100770, mask, data) & mask & 4) != (data & 4)) {
        MASK(0x100750, 0x00000008, 0x00000008);
        WR(0x100710, 0x00000000);
        WAIT(0x100710, 0x80000000, 0x80000000, 200000);
    }

    data = (uint32_t)n->timing_20_30_07 << 8;
    if (n->ramcfg_11_01_01) data |= 0x80000000;
    MASK(0x100778, 0x00000700, data);

    MASK(0x10f250, 0x000003f0, (uint32_t)n->timing_20_2c_003f << 4);
    data = (n->timing[10] & 0x7f000000) >> 24;
    if (data < n->timing_20_2c_1fc0) data = n->timing_20_2c_1fc0;
    MASK(0x10f24c, 0x7f000000, data << 24);
    MASK(0x10f224, 0x001f0000, (uint32_t)n->timing_20_30_f8 << 16);

    MASK(0x10fec4, 0x041e0f07, (uint32_t)n->timing_20_31_0800 << 26 | (uint32_t)n->timing_20_31_0780 << 17 |
                               (uint32_t)n->timing_20_31_0078 << 8 | (uint32_t)n->timing_20_31_0007);
    MASK(0x10fec8, 0x00000027, (uint32_t)n->timing_20_31_8000 << 5 | (uint32_t)n->timing_20_31_7000);

    WR(0x10f090, 0x4000007e);
    NSEC(2000);
    WR(0x10f314, 0x00000001); /* PRECHARGE */
    WR(0x10f310, 0x00000001); /* REFRESH */
    WR(0x10f210, 0x80000000); /* REFRESH_AUTO = 1 */

    if (n->ramcfg_11_08_10 && (r->mode == 2) /*XXX*/) {
        uint32_t temp = MASK(0x10f294, 0xff000000, 0x24000000);
        train(r, 0xbc0e0000, 0xa4010000); /*XXX*/
        NSEC(1000);
        WR(0x10f294, temp);
    }

    MASK(MR(3), 0xfff, r->mr[3]);
    WR(MR(0), r->mr[0]);
    MASK(MR(8), 0xfff, r->mr[8]);
    NSEC(1000);
    MASK(MR(1), 0xfff, r->mr[1]);
    MASK(MR(5), 0xfff, r->mr[5] & ~0x004u); /* LP3 later */
    MASK(MR(6), 0xfff, r->mr[6]);
    MASK(MR(7), 0xfff, r->mr[7]);

    if (vc == 0 && r->have_2e) gpio_func(r, r->gpio_2e, r->func_2e[0], 20000);

    MASK(0x10f200, 0x80000000, 0x80000000);
    WR(0x10f318, 0x00000001); /* NOP? */
    MASK(0x10f200, 0x80000000, 0x00000000);
    NSEC(1000);
    nv_ram_nuts(r, 0x10f200, 0x18808800, 0x00000000, 0x18808800);

    data = RD(0x10f978);
    data &= ~0x00046144u;
    data |= 0x0000000b;
    if (!n->ramcfg_11_07_08) {
        if (!n->ramcfg_11_07_04) data |= 0x0000200c;
    } else {
        data |= 0x00040044;
    }
    WR(0x10f978, data);

    if (r->mode == 1) {
        data = RD(0x10f830) | 0x00000001;
        WR(0x10f830, data);
    }

    if (!n->ramcfg_11_07_08) {
        data = 0x88020000;
        if (n->ramcfg_11_07_04) data |= 0x10000000;
        if (!n->rammap_11_08_10) data |= 0x00080000;
    } else {
        data = 0xa40e0000;
    }
    train(r, 0xbc0f0000, data);
    NSEC(1000); /* XXX (nouveau): not always? */

    if (r->mode == 2) { /*XXX*/
        MASK(0x10f800, 0x00000004, 0x00000004);
    }

    /* LP3 */
    if (MASK(MR(5), 0x004, r->mr[5]) != r->mr[5]) NSEC(1000);

    if (r->mode != 2) {
        MASK(0x10f830, 0x01000000, 0x01000000);
        MASK(0x10f830, 0x01000000, 0x00000000);
    }

    if (n->ramcfg_11_07_02) train(r, 0x80020000, 0x01000000);

    nv_mx(r, NV_MX_LEAVE, 0, 0, 0, 0);

    data = n->rammap_11_08_01 ? 0x00000800 : 0x00000000;
    MASK(0x10f200, 0x00000800, data);
    nv_ram_nuts(r, 0x10f200, 0x18808800, data, 0x18808800);
    return r->overflow ? -1 : 0;
}
