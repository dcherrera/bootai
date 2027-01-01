/*
 * nv_init.c — the VBIOS init-script interpreter (devinit)
 *
 * A port of nouveau's drivers/gpu/drm/nouveau/nvkm/subdev/bios/init.c (the opcode handlers,
 * nvbios_exec, nvbios_post), dispatched by a switch instead of a table of function pointers (hosts
 * that apply no relocations can't hold pointers in data). Same opcodes, lengths and condition
 * rules. What a headless K80 die has no use for is parsed but not run, and counted as unsupported:
 * VGA I/O ports and CRTC registers, I2C, DisplayPort AUX, TMDS, GPIO reset, and PLL programming
 * (nouveau's gf100 pll_set only knows the display VPLLs). tools/nvinit.c lists every one a VBIOS
 * reaches, so it is known before anything runs on a die. That file's notice:
 *
 * Copyright 2012 Red Hat Inc.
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

#include "nv_init.h"

#define RD08(o) nv_vb_rd08(in->vb, (o))
#define RD16(o) nv_vb_rd16(in->vb, (o))
#define RD32(o) nv_vb_rd32(in->vb, (o))

/* ---- trace lines ---- */

typedef struct { char s[120]; int n; } line_t;

static void l_str(line_t *l, const char *s) {
    while (*s && l->n < (int)sizeof(l->s) - 1) l->s[l->n++] = *s++;
    l->s[l->n] = 0;
}

static void l_hex(line_t *l, uint32_t v, int digits) {
    char b[11];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < digits; i++) {
        uint32_t d = (v >> ((digits - 1 - i) * 4)) & 0xF;
        b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    b[2 + digits] = 0;
    l_str(l, b);
}

static int exec_on(const nv_init *in) {
    return in->execute == 1 || (in->execute & 5) == 5;
}

static void trace_op(nv_init *in, uint8_t op) {
    if (!in->trace || !in->ops.trace) return;
    line_t l = { .n = 0 };
    l.s[0] = 0;
    l_hex(&l, in->offset, 4);
    l_str(&l, exec_on(in) ? " [x] " : " [ ] ");
    l_str(&l, nv_init_opname(op));
    in->ops.trace(in->ops.ctx, l.s);
}

static void trace_rw(nv_init *in, const char *what, uint32_t reg, uint32_t v) {
    if (!in->trace || !in->ops.trace) return;
    line_t l = { .n = 0 };
    l.s[0] = 0;
    l_str(&l, "        ");
    l_str(&l, what);
    l_str(&l, " R[");
    l_hex(&l, reg, 6);
    l_str(&l, "] ");
    l_hex(&l, v, 8);
    in->ops.trace(in->ops.ctx, l.s);
}

/* ---- control flow (nouveau init_exec_*) ---- */

static void exec_set(nv_init *in, int on) {
    if (on) in->execute &= 0xfd;
    else { in->execute |= 0x02; in->cond_false++; }
}
static void exec_inv(nv_init *in) { in->execute ^= 0x02; }
static void exec_force(nv_init *in, int on) {
    if (on) in->execute |= 0x04;
    else    in->execute &= 0xfb;
}

/* ---- register access (nouveau init_nvreg/init_rd32/init_wr32/init_mask) ---- */

/* The display-relative bits (head/OR/link select, bits 31-29) need an output; none on a K80 die. */
static uint32_t nvreg(nv_init *in, uint32_t reg) {
    reg &= ~3u;
    if (reg & 0xE0000000u) {
        if (exec_on(in)) { in->unsupported++; in->last_unsupported_at = in->op_at; }
        reg &= ~0xE0000000u;
    }
    return reg;
}

static uint32_t rd32(nv_init *in, uint32_t reg) {
    reg = nvreg(in, reg);
    if (!exec_on(in)) return 0;
    in->reads++;
    uint32_t v = in->ops.rd32(in->ops.ctx, reg);
    trace_rw(in, "rd", reg, v);
    return v;
}

static void wr32(nv_init *in, uint32_t reg, uint32_t v) {
    reg = nvreg(in, reg);
    if (!exec_on(in)) return;
    in->writes++;
    trace_rw(in, "wr", reg, v);
    in->ops.wr32(in->ops.ctx, reg, v);
}

static uint32_t mask32(nv_init *in, uint32_t reg, uint32_t mask, uint32_t val) {
    if (!exec_on(in)) return 0;
    uint32_t tmp = rd32(in, reg);
    wr32(in, reg, (tmp & ~mask) | val);
    return tmp;
}

static void delay(nv_init *in, uint32_t us) {
    if (!exec_on(in)) return;
    in->delay_us += us;
    if (in->ops.delay_us) in->ops.delay_us(in->ops.ctx, us);
}

/* Something a K80 die has no such bus for (VGA ports, I2C, AUX, GPIO, PLL): counted, not done. */
static void unsupported(nv_init *in) {
    if (!exec_on(in)) return;
    in->unsupported++;
    in->last_unsupported_at = in->op_at;
    if (in->nunsup < 16) in->unsup_at[in->nunsup++] = (uint16_t)in->op_at;
}

static uint8_t rdvgai(nv_init *in) { unsupported(in); return 0; }

static uint32_t shift32(uint32_t data, uint8_t shift) {
    return shift < 0x80 ? data >> shift : data << (0x100 - shift);
}

/* ---- tables ---- */

/* nouveau reads the strap straight (nvkm_rd32), executing or not, and caches it per script */
static uint8_t ram_restrict(nv_init *in) {
    if (!in->ramcfg || in->vb->ver_major < 0x70) {
        in->reads++;
        uint32_t straps = in->ops.rd32(in->ops.ctx, 0x101000);
        in->ramcfg = 0x80000000u | nv_ramcfg_index(in->vb, (uint8_t)((straps & 0x3c) >> 2));
    }
    return (uint8_t)(in->ramcfg & 0x7fffffff);
}

static int condition_met(nv_init *in, uint8_t cond) {
    uint16_t t = nv_init_table_ptr(in->vb, 0x06);
    if (!t) return 0;
    uint32_t reg = RD32((uint32_t)t + cond * 12u + 0);
    uint32_t msk = RD32((uint32_t)t + cond * 12u + 4);
    uint32_t val = RD32((uint32_t)t + cond * 12u + 8);
    if (in->trace && in->ops.trace && exec_on(in)) {
        line_t l = { .n = 0 };
        l.s[0] = 0;
        l_str(&l, "        cond ");
        l_hex(&l, cond, 2);
        l_str(&l, ": R[");
        l_hex(&l, reg, 6);
        l_str(&l, "] & ");
        l_hex(&l, msk, 8);
        l_str(&l, " == ");
        l_hex(&l, val, 8);
        in->ops.trace(in->ops.ctx, l.s);
    }
    return (rd32(in, reg) & msk) == val;
}

static uint8_t xlat(nv_init *in, uint8_t index, uint8_t off) {
    uint16_t t = nv_init_table_ptr(in->vb, 0x10);
    if (!t) return 0;
    uint16_t d = RD16((uint32_t)t + index * 2u);
    return d ? RD08((uint32_t)d + off) : 0;
}

static int exec_script(nv_init *in);

static void run_sub(nv_init *in, uint16_t addr, uint32_t len) {
    if (addr && exec_on(in)) {
        uint32_t save = in->offset;
        in->offset = addr;
        if (exec_script(in) != 0) return;   /* err set; the caller stops */
        in->offset = save;
    }
    in->offset += len;
}

/* One opcode at in->offset. Each case is nouveau's handler of the same name. */
static void step(nv_init *in, uint8_t op) {
    uint32_t o = in->offset;
    in->op_at = o;
    switch (op) {
    case 0x32: {   /* IO_RESTRICT_PROG */
        uint8_t mask = RD08(o + 4), shift = RD08(o + 5), count = RD08(o + 6);
        uint32_t reg = RD32(o + 7);
        in->offset += 11;
        uint8_t conf = (uint8_t)((rdvgai(in) & mask) >> shift);
        for (uint8_t i = 0; i < count; i++, in->offset += 4)
            if (i == conf) wr32(in, reg, RD32(in->offset));
        break;
    }
    case 0x33: {   /* REPEAT */
        uint8_t count = RD08(o + 1);
        uint32_t repeat = in->repeat;
        in->offset += 2;
        in->repeat = in->offset;
        in->repend = in->offset;
        while (count-- && !in->err) {
            in->offset = in->repeat;
            exec_script(in);
        }
        in->offset = in->repend;
        in->repeat = repeat;
        break;
    }
    case 0x34:   /* IO_RESTRICT_PLL */
        unsupported(in);
        in->offset += 12 + RD08(o + 7) * 2u;
        break;
    case 0x36:   /* END_REPEAT */
        in->offset += 1;
        if (in->repeat) { in->repend = in->offset; in->offset = 0; }
        break;
    case 0x37:   /* COPY: into a VGA index register */
        rd32(in, RD32(o + 1));
        unsupported(in);
        in->offset += 11;
        break;
    case 0x38:   /* NOT */
        in->offset += 1;
        exec_inv(in);
        break;
    case 0x39:   /* IO_FLAG_CONDITION: reads a VGA port */
        in->offset += 2;
        rdvgai(in);
        exec_set(in, 0);
        break;
    case 0x3a: {   /* GENERIC_CONDITION: display conditions; no output -> false */
        uint8_t cond = RD08(o + 1), size = RD08(o + 2);
        in->offset += 3;
        if (cond == 0 || cond == 5 || cond == 7) exec_set(in, 0);
        else if (cond != 1 && cond != 2) in->offset += size;
        break;
    }
    case 0x3b: case 0x3c:   /* IO_MASK_OR, IO_OR */
        rdvgai(in);
        in->offset += 2;
        break;
    case 0x47:   /* ANDN_REG */
        in->offset += 9;
        mask32(in, RD32(o + 1), RD32(o + 5), 0);
        break;
    case 0x48:   /* OR_REG */
        in->offset += 9;
        mask32(in, RD32(o + 1), 0, RD32(o + 5));
        break;
    case 0x49: {   /* INDEX_ADDRESS_LATCHED */
        uint32_t creg = RD32(o + 1), dreg = RD32(o + 5), mask = RD32(o + 9), data = RD32(o + 13);
        uint8_t count = RD08(o + 17);
        in->offset += 18;
        while (count--) {
            uint8_t iaddr = RD08(in->offset), idata = RD08(in->offset + 1);
            in->offset += 2;
            wr32(in, dreg, idata);
            mask32(in, creg, ~mask, data | iaddr);
        }
        break;
    }
    case 0x4a:   /* IO_RESTRICT_PLL2 */
        unsupported(in);
        in->offset += 11 + RD08(o + 6) * 4u;
        break;
    case 0x4b:   /* PLL2 */
        if (exec_on(in)) in->pll_unimpl++;
        unsupported(in);
        in->offset += 9;
        break;
    case 0x4c:   /* I2C_BYTE */
        unsupported(in);
        in->offset += 4 + RD08(o + 3) * 3u;
        break;
    case 0x4d:   /* ZM_I2C_BYTE */
        unsupported(in);
        in->offset += 4 + RD08(o + 3) * 2u;
        break;
    case 0x4e:   /* ZM_I2C */
        unsupported(in);
        in->offset += 4 + RD08(o + 3);
        break;
    case 0x4f:   /* TMDS: needs an output */
        unsupported(in);
        in->offset += 5;
        break;
    case 0x50:   /* ZM_TMDS_GROUP */
        unsupported(in);
        in->offset += 3 + RD08(o + 2) * 2u;
        break;
    case 0x51:   /* CR_INDEX_ADDRESS_LATCHED */
        unsupported(in);
        in->offset += 5 + RD08(o + 4);
        break;
    case 0x52:   /* CR */
        unsupported(in);
        in->offset += 4;
        break;
    case 0x53:   /* ZM_CR */
        unsupported(in);
        in->offset += 3;
        break;
    case 0x54:   /* ZM_CR_GROUP */
        unsupported(in);
        in->offset += 2 + RD08(o + 1) * 2u;
        break;
    case 0x56: {   /* CONDITION_TIME: retry * 50 polls of 20 ms, at most 100 */
        uint8_t cond = RD08(o + 1), retry = RD08(o + 2);
        uint32_t wait = retry * 50u < 100u ? retry * 50u : 100u;
        in->offset += 3;
        if (!exec_on(in)) break;
        while (wait--) {
            if (condition_met(in, cond)) return;
            delay(in, 20000);
        }
        exec_set(in, 0);
        break;
    }
    case 0x57:   /* LTIME (ms) */
        in->offset += 3;
        delay(in, RD16(o + 1) * 1000u);
        break;
    case 0x58: {   /* ZM_REG_SEQUENCE */
        uint32_t base = RD32(o + 1);
        uint8_t count = RD08(o + 5);
        in->offset += 6;
        while (count--) {
            wr32(in, base, RD32(in->offset));
            in->offset += 4;
            base += 4;
        }
        break;
    }
    case 0x59:   /* PLL_INDIRECT */
        if (exec_on(in)) in->pll_unimpl++;
        unsupported(in);
        in->offset += 7;
        break;
    case 0x5a:   /* ZM_REG_INDIRECT: nouveau writes to the VBIOS address, kept as is */
        in->offset += 7;
        wr32(in, RD16(o + 5), RD32(RD16(o + 5)));
        break;
    case 0x5b:   /* SUB_DIRECT */
        run_sub(in, RD16(o + 1), 3);
        break;
    case 0x5c:   /* JUMP */
        if (exec_on(in)) in->offset = RD16(o + 1);
        else in->offset += 3;
        break;
    case 0x5e:   /* I2C_IF: no bus, the read fails -> nouveau compares 0xed */
        in->offset += 6;
        unsupported(in);
        if ((0xedu & RD08(o + 4)) != RD08(o + 5)) exec_set(in, 0);
        break;
    case 0x5f: {   /* COPY_NV_REG */
        uint32_t sreg = RD32(o + 1), smask = RD32(o + 6), sxor = RD32(o + 10);
        uint32_t dreg = RD32(o + 14), dmask = RD32(o + 18);
        uint8_t shift = RD08(o + 5);
        in->offset += 22;
        uint32_t data = shift32(rd32(in, sreg), shift);
        mask32(in, dreg, ~dmask, (data & smask) ^ sxor);
        break;
    }
    case 0x62:   /* ZM_INDEX_IO */
        unsupported(in);
        in->offset += 5;
        break;
    case 0x63:   /* COMPUTE_MEM: nv04-era meminit, nothing on gf100+ */
        in->offset += 1;
        break;
    case 0x65: {   /* RESET */
        uint32_t reg = RD32(o + 1), d1 = RD32(o + 5), d2 = RD32(o + 9);
        in->offset += 13;
        exec_force(in, 1);
        uint32_t save = mask32(in, 0x00184c, 0x00000f00, 0);
        wr32(in, reg, d1);
        delay(in, 10);
        wr32(in, reg, d2);
        wr32(in, 0x00184c, save);
        mask32(in, 0x001850, 1, 0);
        exec_force(in, 0);
        break;
    }
    case 0x66: case 0x67: case 0x68:   /* CONFIGURE_MEM/CLK/PREINIT: DONE on BIOS version > 2 */
        in->offset += 1;
        if (in->vb->ver_major > 2) in->offset = 0;
        else unsupported(in);
        break;
    case 0x69:   /* IO */
        unsupported(in);
        in->offset += 5;
        break;
    case 0x6b:   /* SUB */
        run_sub(in, nv_init_script(in->vb, RD08(o + 1)), 2);
        break;
    case 0x6d:   /* RAM_CONDITION */
        in->offset += 3;
        if ((rd32(in, 0x100000) & RD08(o + 1)) != RD08(o + 2)) exec_set(in, 0);
        break;
    case 0x6e:   /* NV_REG */
        in->offset += 13;
        mask32(in, RD32(o + 1), ~RD32(o + 5), RD32(o + 9));
        break;
    case 0x6f: {   /* MACRO */
        uint16_t t = nv_init_table_ptr(in->vb, 0x04);
        uint8_t m = RD08(o + 1);
        if (t) wr32(in, RD32((uint32_t)t + m * 8u), RD32((uint32_t)t + m * 8u + 4));
        in->offset += 2;
        break;
    }
    case 0x71:   /* DONE */
        in->offset = 0;
        break;
    case 0x72:   /* RESUME */
        in->offset += 1;
        exec_set(in, 1);
        break;
    case 0x73:   /* STRAP_CONDITION */
        in->offset += 9;
        if ((rd32(in, 0x101000) & RD32(o + 1)) != RD32(o + 5)) exec_set(in, 0);
        break;
    case 0x74: {   /* TIME (us) */
        uint16_t us = RD16(o + 1);
        in->offset += 3;
        delay(in, us < 1000 ? us : ((us + 900u) / 1000u) * 1000u);
        break;
    }
    case 0x75:   /* CONDITION */
        in->offset += 2;
        if (!condition_met(in, RD08(o + 1))) exec_set(in, 0);
        break;
    case 0x76:   /* IO_CONDITION */
        in->offset += 2;
        rdvgai(in);
        exec_set(in, 0);
        break;
    case 0x77:   /* ZM_REG16 */
        in->offset += 7;
        wr32(in, RD32(o + 1), RD16(o + 5));
        break;
    case 0x78:   /* INDEX_IO */
        unsupported(in);
        in->offset += 6;
        break;
    case 0x79:   /* PLL */
        if (exec_on(in)) in->pll_unimpl++;
        unsupported(in);
        in->offset += 7;
        break;
    case 0x7a: {   /* ZM_REG: PMC_ENABLE keeps bit 0 */
        uint32_t addr = RD32(o + 1), data = RD32(o + 5);
        in->offset += 9;
        if (addr == 0x000200) data |= 1;
        wr32(in, addr, data);
        break;
    }
    case 0x87: {   /* RAM_RESTRICT_PLL */
        uint8_t count = nv_ramcfg_count(in->vb);
        ram_restrict(in);
        in->offset += 2;
        if (exec_on(in)) in->pll_unimpl++;
        unsupported(in);
        in->offset += count * 4u;
        break;
    }
    case 0x8c: case 0x8d:   /* RESET_BEGUN, RESET_END */
        in->offset += 1;
        break;
    case 0x8e:   /* GPIO: reset every DCB GPIO to its default */
        unsupported(in);
        in->offset += 1;
        break;
    case 0x8f: {   /* RAM_RESTRICT_ZM_REG_GROUP */
        uint32_t addr = RD32(o + 1);
        uint8_t incr = RD08(o + 5), num = RD08(o + 6);
        uint8_t count = nv_ramcfg_count(in->vb);
        uint8_t index = ram_restrict(in);
        in->offset += 7;
        for (uint8_t i = 0; i < num; i++, addr += incr)
            for (uint8_t j = 0; j < count; j++, in->offset += 4)
                if (j == index) wr32(in, addr, RD32(in->offset));
        break;
    }
    case 0x90:   /* COPY_ZM_REG */
        in->offset += 9;
        wr32(in, RD32(o + 5), rd32(in, RD32(o + 1)));
        break;
    case 0x91: {   /* ZM_REG_GROUP */
        uint32_t addr = RD32(o + 1);
        uint8_t count = RD08(o + 5);
        in->offset += 6;
        while (count--) {
            wr32(in, addr, RD32(in->offset));
            in->offset += 4;
        }
        break;
    }
    case 0x92:   /* RESERVED */
        in->offset += 1;
        break;
    case 0xaa:   /* RESERVED, 4 bytes */
        in->offset += 4;
        break;
    case 0x96: {   /* XLAT */
        uint32_t saddr = RD32(o + 1), daddr = RD32(o + 8), dmask = RD32(o + 12);
        uint8_t sshift = RD08(o + 5), smask = RD08(o + 6), index = RD08(o + 7), shift = RD08(o + 16);
        in->offset += 17;
        uint32_t data = shift32(rd32(in, saddr), sshift) & smask;
        data = (uint32_t)xlat(in, index, (uint8_t)data) << shift;
        mask32(in, daddr, ~dmask, data);
        break;
    }
    case 0x97: {   /* ZM_MASK_ADD */
        uint32_t addr = RD32(o + 1), mask = RD32(o + 5), add = RD32(o + 9);
        in->offset += 13;
        if (!exec_on(in)) break;
        uint32_t data = rd32(in, addr);
        wr32(in, addr, (data & mask) | ((data + add) & ~mask));
        break;
    }
    case 0x98:   /* AUXCH */
        unsupported(in);
        in->offset += 6 + RD08(o + 5) * 2u;
        break;
    case 0x99:   /* ZM_AUXCH */
        unsupported(in);
        in->offset += 6 + RD08(o + 5);
        break;
    case 0x9a:   /* I2C_LONG_IF: no bus -> false */
        unsupported(in);
        in->offset += 7;
        exec_set(in, 0);
        break;
    case 0xa9:   /* GPIO_NE */
        unsupported(in);
        in->offset += 2 + RD08(o + 1);
        break;
    default:
        in->err = NV_INIT_EUNKNOWN;
        in->err_at = o;
        break;
    }
}

/* nouveau nvbios_exec */
static int exec_script(nv_init *in) {
    if (++in->nested > NV_INIT_MAX_NEST) {
        in->err = NV_INIT_ENEST;
        in->err_at = in->offset;
        return in->err;
    }
    while (in->offset && !in->err) {
        if (++in->steps > NV_INIT_MAX_STEPS) {
            in->err = NV_INIT_ESTEPS;
            in->err_at = in->offset;
            break;
        }
        uint8_t op = RD08(in->offset);
        in->op_count[op]++;
        trace_op(in, op);
        step(in, op);
    }
    in->nested--;
    return in->err;
}

void nv_init_begin(nv_init *in, const nv_vbios *vb, const nv_init_ops *ops, int execute) {
    uint8_t *z = (uint8_t *)in;
    for (uint32_t i = 0; i < sizeof(*in); i++) z[i] = 0;
    in->vb = vb;
    in->ops = *ops;
    in->execute = execute ? 1 : 0;
}

int nv_init_exec_at(nv_init *in, uint16_t offset) {
    uint8_t execute = in->execute & 1;
    in->offset = offset;
    in->execute = execute;           /* each script starts fresh (nouveau's nvbios_init) */
    in->repeat = in->repend = 0;
    in->ramcfg = 0;
    in->nested = 0;
    exec_script(in);
    return in->err;
}

int nv_init_post(nv_init *in) {
    uint16_t len = 0;
    if (!nv_init_table(in->vb, &len)) return in->err = NV_INIT_ETABLE;
    uint16_t at;
    for (int i = 0; !in->err && (at = nv_init_script(in->vb, i)) != 0; i++)
        nv_init_exec_at(in, at);
    if (!in->err && (at = nv_init_unknown_script(in->vb)) != 0)
        nv_init_exec_at(in, at);
    return in->err;
}

const char *nv_init_opname(uint8_t op) {
    switch (op) {
    case 0x32: return "IO_RESTRICT_PROG";
    case 0x33: return "REPEAT";
    case 0x34: return "IO_RESTRICT_PLL";
    case 0x36: return "END_REPEAT";
    case 0x37: return "COPY";
    case 0x38: return "NOT";
    case 0x39: return "IO_FLAG_CONDITION";
    case 0x3a: return "GENERIC_CONDITION";
    case 0x3b: return "IO_MASK_OR";
    case 0x3c: return "IO_OR";
    case 0x47: return "ANDN_REG";
    case 0x48: return "OR_REG";
    case 0x49: return "INDEX_ADDRESS_LATCHED";
    case 0x4a: return "IO_RESTRICT_PLL2";
    case 0x4b: return "PLL2";
    case 0x4c: return "I2C_BYTE";
    case 0x4d: return "ZM_I2C_BYTE";
    case 0x4e: return "ZM_I2C";
    case 0x4f: return "TMDS";
    case 0x50: return "ZM_TMDS_GROUP";
    case 0x51: return "CR_INDEX_ADDRESS_LATCHED";
    case 0x52: return "CR";
    case 0x53: return "ZM_CR";
    case 0x54: return "ZM_CR_GROUP";
    case 0x56: return "CONDITION_TIME";
    case 0x57: return "LTIME";
    case 0x58: return "ZM_REG_SEQUENCE";
    case 0x59: return "PLL_INDIRECT";
    case 0x5a: return "ZM_REG_INDIRECT";
    case 0x5b: return "SUB_DIRECT";
    case 0x5c: return "JUMP";
    case 0x5e: return "I2C_IF";
    case 0x5f: return "COPY_NV_REG";
    case 0x62: return "ZM_INDEX_IO";
    case 0x63: return "COMPUTE_MEM";
    case 0x65: return "RESET";
    case 0x66: return "CONFIGURE_MEM";
    case 0x67: return "CONFIGURE_CLK";
    case 0x68: return "CONFIGURE_PREINIT";
    case 0x69: return "IO";
    case 0x6b: return "SUB";
    case 0x6d: return "RAM_CONDITION";
    case 0x6e: return "NV_REG";
    case 0x6f: return "MACRO";
    case 0x71: return "DONE";
    case 0x72: return "RESUME";
    case 0x73: return "STRAP_CONDITION";
    case 0x74: return "TIME";
    case 0x75: return "CONDITION";
    case 0x76: return "IO_CONDITION";
    case 0x77: return "ZM_REG16";
    case 0x78: return "INDEX_IO";
    case 0x79: return "PLL";
    case 0x7a: return "ZM_REG";
    case 0x87: return "RAM_RESTRICT_PLL";
    case 0x8c: return "RESET_BEGUN";
    case 0x8d: return "RESET_END";
    case 0x8e: return "GPIO";
    case 0x8f: return "RAM_RESTRICT_ZM_REG_GROUP";
    case 0x90: return "COPY_ZM_REG";
    case 0x91: return "ZM_REG_GROUP";
    case 0x92: return "RESERVED";
    case 0x96: return "XLAT";
    case 0x97: return "ZM_MASK_ADD";
    case 0x98: return "AUXCH";
    case 0x99: return "ZM_AUXCH";
    case 0x9a: return "I2C_LONG_IF";
    case 0xa9: return "GPIO_NE";
    case 0xaa: return "RESERVED";
    default:   return "?";
    }
}
