/*
 * fucasm: falcon v3 instruction tables and operand matching.
 *
 * The tables are transcribed from envytools envydis/falcon.c and the matching rules follow
 * envydis/core-as.c, restricted to what a falcon v3 (Kepler FECS/GPCCS) has: no crypto
 * coprocessor, no v4+ opcodes. Entry order matters: the first full match is the encoding
 * used, and a later one is taken only when a relocation does not fit (envyas's rule).
 *
 * envytools:
 * Copyright (C) 2010-2011 Marcelina Kościelnicka <mwk@0x04.net>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */
#include <string.h>
#include <stdlib.h>
#include "fucasm.h"

struct rbf { int pos, len, sign, shr, pcrel, wrapok; };    /* relocatable immediate */
struct bf { int pos, len; };                              /* plain field */
struct sreg { int num; const char *name; };
struct regd { int pos, len; const char *prefix; const struct sreg *specials; };
struct memd { const char *space; const struct regd *reg; const struct rbf *imm;
              const struct regd *reg2; int reg2shr; };

enum { K_END, K_LEN, K_NAME, K_TAB, K_REG, K_RIMM, K_IMM, K_BITF, K_MEM, K_OOPS, K_NOP };
struct at { int k; const void *p; int n; };
struct ent { u64 val, mask; struct at at[7]; };

/* --- fields --- */
static const struct sreg sregs[] = {
	{ 0, "iv0" }, { 1, "iv1" }, { 3, "tv" }, { 4, "sp" }, { 5, "pc" }, { 6, "xcbase" },
	{ 7, "xdbase" }, { 8, "flags" }, { 0xb, "xtargets" }, { 0xc, "tstatus" }, { -1, 0 },
};
static const struct regd reg1_r = { 12, 4, "r", 0 }, reg2_r = { 8, 4, "r", 0 }, reg3_r = { 20, 4, "r", 0 };
static const struct regd pred1_r = { 8, 3, "p", 0 }, pred2_r = { 16, 3, "p", 0 };
static const struct regd sreg1_r = { 12, 4, "s", sregs }, sreg2_r = { 8, 4, "s", sregs };
static const struct regd sp_r = { 0, 0, "sp", 0 }, flags_r = { 0, 0, "flags", 0 };

static const struct rbf imm16off = { 16, 16, 0, 0, 0, 0 }, imm8off = { 16, 8, 0, 0, 0, 0 };
static const struct rbf imm16soff = { 16, 16, 1, 0, 0, 0 }, imm8soff = { 16, 8, 1, 0, 0, 0 };
static const struct rbf imm16woff = { 16, 16, 0, 0, 0, 1 };
static const struct rbf imm16hoff = { 16, 16, 0, 16, 0, 0 }, imm8hoff = { 16, 8, 0, 16, 0, 0 };
static const struct rbf pcrel16off = { 16, 16, 1, 0, 1, 1 }, pcrel8off = { 16, 8, 1, 0, 1, 0 };
static const struct rbf off8_bf = { 16, 8, 0, 0, 0, 0 }, off16_bf = { 16, 8, 0, 1, 0, 0 };
static const struct rbf off32_bf = { 16, 8, 0, 2, 0, 0 };
static const struct bf strapoff = { 8, 2 };
static const struct bf bitf8bf[] = { { 16, 5 }, { 21, 3 } }, bitf16bf[] = { { 16, 5 }, { 21, 5 } };

static const struct memd datar_m = { "D", &reg1_r, 0, 0, 0 };
static const struct memd datari8_m = { "D", &reg1_r, &off8_bf, 0, 0 };
static const struct memd datari16_m = { "D", &reg1_r, &off16_bf, 0, 0 };
static const struct memd datari32_m = { "D", &reg1_r, &off32_bf, 0, 0 };
static const struct memd datarr8_m = { "D", &reg1_r, 0, &reg2_r, 0 };
static const struct memd datarr16_m = { "D", &reg1_r, 0, &reg2_r, 1 };
static const struct memd datarr32_m = { "D", &reg1_r, 0, &reg2_r, 2 };
static const struct memd datasp8_m = { "D", &sp_r, &off8_bf, 0, 0 };
static const struct memd datasp16_m = { "D", &sp_r, &off16_bf, 0, 0 };
static const struct memd datasp32_m = { "D", &sp_r, &off32_bf, 0, 0 };
static const struct memd dataspr8_m = { "D", &sp_r, 0, &reg2_r, 0 };
static const struct memd dataspr16_m = { "D", &sp_r, 0, &reg2_r, 1 };
static const struct memd dataspr32_m = { "D", &sp_r, 0, &reg2_r, 2 };
static const struct memd ior_m = { "I", &reg1_r, 0, 0, 0 };
static const struct memd iorr_m = { "I", &reg1_r, 0, &reg2_r, 2 };
static const struct memd iori_m = { "I", &reg1_r, &off32_bf, 0, 0 };

#define N(x)    { K_NAME, x, 0 }
#define T(x)    { K_TAB, tab##x, 0 }
#define OPL(n)  { K_LEN, 0, n }
#define REG(r)  { K_REG, &r, 0 }
#define RIMM(f) { K_RIMM, &f, 0 }
#define MEM(m)  { K_MEM, &m, 0 }
#define OOPS    { K_OOPS, 0, 0 }
#define NOP     { K_NOP, 0, 0 }
#define REG0 REG(reg0_r)
#define REG1 REG(reg1_r)
#define REG2 REG(reg2_r)
#define REG3 REG(reg3_r)
#define PRED1 REG(pred1_r)
#define PRED2 REG(pred2_r)
#define SREG1 REG(sreg1_r)
#define SREG2 REG(sreg2_r)
#define SP REG(sp_r)
#define FLAGS REG(flags_r)
#define IMM8 RIMM(imm8off)
#define IMM16 RIMM(imm16off)
#define IMM8S RIMM(imm8soff)
#define IMM16S RIMM(imm16soff)
#define IMM16W RIMM(imm16woff)
#define IMM8H RIMM(imm8hoff)
#define IMM16H RIMM(imm16hoff)
#define BITF8 { K_BITF, bitf8bf, 0 }
#define BITF16 { K_BITF, bitf16bf, 0 }
#define STRAP { K_IMM, &strapoff, 0 }
#define OP2B OPL(2)
#define OP3B OPL(3)
#define OP4B OPL(4)
#define END { 0, 0, { OOPS } }
/* envydis F(): a table picking a or b by one opcode bit */
#define F(n, f, a, b) static const struct ent tab##n[] = { \
	{ 0, 1ull << (f), { a } }, { 1ull << (f), 1ull << (f), { b } }, END };

static const struct ent tabp[] = {
	{ 0x0000, 0x1800, { PRED1 } },
	{ 0x0800, 0x1f00, { N("b") } }, { 0x0800, 0x1f00, { N("c") } }, { 0x0900, 0x1f00, { N("o") } },
	{ 0x0a00, 0x1f00, { N("s") } }, { 0x0b00, 0x1f00, { N("e") } }, { 0x0b00, 0x1f00, { N("z") } },
	{ 0x0c00, 0x1f00, { N("a") } }, { 0x0d00, 0x1f00, { N("be") } }, { 0x0d00, 0x1f00, { N("na") } },
	{ 0x0e00, 0x1f00, { NOP } },
	{ 0x1000, 0x1800, { N("not"), PRED1 } },
	{ 0x1800, 0x1f00, { N("ae") } }, { 0x1800, 0x1f00, { N("nb") } }, { 0x1800, 0x1f00, { N("nc") } },
	{ 0x1900, 0x1f00, { N("no") } }, { 0x1a00, 0x1f00, { N("ns") } }, { 0x1b00, 0x1f00, { N("ne") } },
	{ 0x1b00, 0x1f00, { N("nz") } }, { 0x1c00, 0x1f00, { N("g") } }, { 0x1d00, 0x1f00, { N("le") } },
	{ 0x1e00, 0x1f00, { N("l") } }, { 0x1f00, 0x1f00, { N("ge") } },
	END
};

static const struct ent tabfl[] = {
	{ 0x000000, 0x180000, { PRED2 } },
	{ 0x080000, 0x1f0000, { N("c") } }, { 0x090000, 0x1f0000, { N("o") } },
	{ 0x0a0000, 0x1f0000, { N("s") } }, { 0x0b0000, 0x1f0000, { N("z") } },
	{ 0x100000, 0x1f0000, { N("ie0") } }, { 0x110000, 0x1f0000, { N("ie1") } },
	{ 0x140000, 0x1f0000, { N("is0") } }, { 0x150000, 0x1f0000, { N("is1") } },
	{ 0x180000, 0x1f0000, { N("ta") } },
	END
};

F(i, 0, IMM8, IMM16)
F(is, 0, IMM8S, IMM16S)
F(ih, 0, IMM8H, IMM16H)
F(bt, 0, RIMM(pcrel8off), RIMM(pcrel16off))
F(abt, 0, RIMM(imm8off), RIMM(imm16woff))
F(ct, 0, RIMM(imm8off), RIMM(imm16woff))
F(ol0, 0, OP3B, OP4B)

static const struct ent tabsz[] = {
	{ 0x00, 0xc0, { N("b8") } }, { 0x40, 0xc0, { N("b16") } }, { 0x80, 0xc0, { N("b32") } }, END
};
#define SZTAB(n, m8, m16, m32) static const struct ent tab##n[] = { \
	{ 0x00, 0xc0, { MEM(m8) } }, { 0x40, 0xc0, { MEM(m16) } }, { 0x80, 0xc0, { MEM(m32) } }, END };
SZTAB(datari, datari8_m, datari16_m, datari32_m)
SZTAB(datasp, datasp8_m, datasp16_m, datasp32_m)
SZTAB(datarr, datarr8_m, datarr16_m, datarr32_m)
SZTAB(dataspr, dataspr8_m, dataspr16_m, dataspr32_m)

#define SZ T(sz)
static const struct ent tabsi[] = {
	{ 0x00, 0x3f, { OP3B, N("st"), SZ, T(datari), REG2 } },
	{ 0x10, 0x3f, { OP3B, N("add"), SZ, REG2, REG1, IMM8 } },
	{ 0x11, 0x3f, { OP3B, N("adc"), SZ, REG2, REG1, IMM8 } },
	{ 0x12, 0x3f, { OP3B, N("sub"), SZ, REG2, REG1, IMM8 } },
	{ 0x13, 0x3f, { OP3B, N("sbb"), SZ, REG2, REG1, IMM8 } },
	{ 0x14, 0x3f, { OP3B, N("shl"), SZ, REG2, REG1, IMM8 } },
	{ 0x15, 0x3f, { OP3B, N("shr"), SZ, REG2, REG1, IMM8 } },
	{ 0x17, 0x3f, { OP3B, N("sar"), SZ, REG2, REG1, IMM8 } },
	{ 0x18, 0x3f, { OP3B, N("ld"), SZ, REG2, T(datari) } },
	{ 0x1c, 0x3f, { OP3B, N("shlc"), SZ, REG2, REG1, IMM8 } },
	{ 0x1d, 0x3f, { OP3B, N("shrc"), SZ, REG2, REG1, IMM8 } },
	{ 0x20, 0x3f, { OP4B, N("add"), SZ, REG2, REG1, IMM16 } },
	{ 0x21, 0x3f, { OP4B, N("adc"), SZ, REG2, REG1, IMM16 } },
	{ 0x22, 0x3f, { OP4B, N("sub"), SZ, REG2, REG1, IMM16 } },
	{ 0x23, 0x3f, { OP4B, N("sbb"), SZ, REG2, REG1, IMM16 } },
	{ 0x130, 0xf3f, { T(ol0), N("st"), SZ, T(datasp), REG1 } },
	{ 0x430, 0xf3e, { T(ol0), N("cmpu"), SZ, REG1, T(i) } },
	{ 0x530, 0xf3e, { T(ol0), N("cmps"), SZ, REG1, T(is) } },
	{ 0x630, 0xf3e, { T(ol0), N("cmp"), SZ, REG1, T(is) } },
	{ 0x34, 0xf3f, { OP3B, N("ld"), SZ, REG1, T(datasp) } },
	{ 0x036, 0xf3e, { T(ol0), N("add"), SZ, REG1, T(i) } },
	{ 0x136, 0xf3e, { T(ol0), N("adc"), SZ, REG1, T(i) } },
	{ 0x236, 0xf3e, { T(ol0), N("sub"), SZ, REG1, T(i) } },
	{ 0x336, 0xf3e, { T(ol0), N("sbb"), SZ, REG1, T(i) } },
	{ 0x436, 0xf3f, { T(ol0), N("shl"), SZ, REG1, T(i) } },
	{ 0x536, 0xf3f, { T(ol0), N("shr"), SZ, REG1, T(i) } },
	{ 0x736, 0xf3f, { T(ol0), N("sar"), SZ, REG1, T(i) } },
	{ 0xc36, 0xf3f, { T(ol0), N("shlc"), SZ, REG1, T(i) } },
	{ 0xd36, 0xf3f, { T(ol0), N("shrc"), SZ, REG1, T(i) } },
	{ 0x00038, 0xf003f, { OP3B, N("st"), SZ, MEM(datar_m), REG2 } },
	{ 0x10038, 0xf003f, { OP3B, N("st"), SZ, T(dataspr), REG1 } },
	{ 0x40038, 0xf003f, { OP3B, N("cmpu"), SZ, REG1, REG2 } },
	{ 0x50038, 0xf003f, { OP3B, N("cmps"), SZ, REG1, REG2 } },
	{ 0x60038, 0xf003f, { OP3B, N("cmp"), SZ, REG1, REG2 } },
	{ 0x00039, 0xf003f, { OP3B, N("not"), SZ, REG2, REG1 } },
	{ 0x10039, 0xf003f, { OP3B, N("neg"), SZ, REG2, REG1 } },
	{ 0x20039, 0xf003f, { OP3B, N("mov"), SZ, REG2, REG1 } },
	{ 0x30039, 0xf003f, { OP3B, N("hswap"), SZ, REG2, REG1 } },
	{ 0x0003a, 0xf003f, { OP3B, N("ld"), SZ, REG1, T(dataspr) } },
	{ 0x0003b, 0xf003f, { OP3B, N("add"), SZ, REG1, REG2 } },
	{ 0x1003b, 0xf003f, { OP3B, N("adc"), SZ, REG1, REG2 } },
	{ 0x2003b, 0xf003f, { OP3B, N("sub"), SZ, REG1, REG2 } },
	{ 0x3003b, 0xf003f, { OP3B, N("sbb"), SZ, REG1, REG2 } },
	{ 0x4003b, 0xf003f, { OP3B, N("shl"), SZ, REG1, REG2 } },
	{ 0x5003b, 0xf003f, { OP3B, N("shr"), SZ, REG1, REG2 } },
	{ 0x7003b, 0xf003f, { OP3B, N("sar"), SZ, REG1, REG2 } },
	{ 0xc003b, 0xf003f, { OP3B, N("shlc"), SZ, REG1, REG2 } },
	{ 0xd003b, 0xf003f, { OP3B, N("shrc"), SZ, REG1, REG2 } },
	{ 0x0003c, 0xf003f, { OP3B, N("add"), SZ, REG3, REG1, REG2 } },
	{ 0x1003c, 0xf003f, { OP3B, N("adc"), SZ, REG3, REG1, REG2 } },
	{ 0x2003c, 0xf003f, { OP3B, N("sub"), SZ, REG3, REG1, REG2 } },
	{ 0x3003c, 0xf003f, { OP3B, N("sbb"), SZ, REG3, REG1, REG2 } },
	{ 0x4003c, 0xf003f, { OP3B, N("shl"), SZ, REG3, REG1, REG2 } },
	{ 0x5003c, 0xf003f, { OP3B, N("shr"), SZ, REG3, REG1, REG2 } },
	{ 0x7003c, 0xf003f, { OP3B, N("sar"), SZ, REG3, REG1, REG2 } },
	{ 0x8003c, 0xf003f, { OP3B, N("ld"), SZ, REG3, T(datarr) } },
	{ 0xc003c, 0xf003f, { OP3B, N("shlc"), SZ, REG3, REG1, REG2 } },
	{ 0xd003c, 0xf003f, { OP3B, N("shrc"), SZ, REG3, REG1, REG2 } },
	{ 0x03d, 0xf3f, { OP2B, N("not"), SZ, REG1 } },
	{ 0x13d, 0xf3f, { OP2B, N("neg"), SZ, REG1 } },
	{ 0x23d, 0xf3f, { OP2B, N("mov"), SZ, REG1 } },
	{ 0x33d, 0xf3f, { OP2B, N("hswap"), SZ, REG1 } },
	{ 0x43d, 0xf3f, { OP2B, N("clear"), SZ, REG1 } },
	{ 0x53d, 0xf3f, { OP2B, N("setf"), SZ, REG1 } },
	END
};

#define R21(op, mn) { op, 0xff, { OP3B, N(mn), REG2, REG1, IMM8 } }
#define R21L(op, mn) { op, 0xff, { OP4B, N(mn), REG2, REG1, IMM16 } }
#define R1I(op, mk, mn, t) { op, mk, { T(ol0), N(mn), REG1, T(t) } }
#define F9(op, mn, a, b) { op, 0xfff, { OP2B, N(mn), a, b } }
#define X3(op, mn, a, b) { op, 0xf00ff, { OP3B, N(mn), a, b } }
#define X3R(op, mn) { op, 0xf00ff, { OP3B, N(mn), REG3, REG1, REG2 } }
static const struct ent tabm[] = {
	{ 0x00, 0xc0, { T(si) } }, { 0x40, 0xc0, { T(si) } }, { 0x80, 0xc0, { T(si) } },
	R21(0xc0, "mulu"),
	{ 0xc1, 0xff, { OP3B, N("muls"), REG2, REG1, IMM8S } },
	R21(0xc2, "sext"),
	{ 0xc3, 0xff, { OP3B, N("extrs"), REG2, REG1, BITF8 } },
	R21(0xc4, "and"), R21(0xc5, "or"), R21(0xc6, "xor"),
	{ 0xc7, 0xff, { OP3B, N("extr"), REG2, REG1, BITF8 } },
	R21(0xc8, "xbit"),
	{ 0xcb, 0xff, { OP3B, N("ins"), REG2, REG1, BITF8 } },
	R21(0xcc, "div"), R21(0xcd, "mod"),
	{ 0xce, 0xff, { OP3B, N("iords"), REG2, MEM(iori_m) } },
	{ 0xcf, 0xff, { OP3B, N("iord"), REG2, MEM(iori_m) } },
	{ 0xd0, 0xff, { OP3B, N("iowr"), MEM(iori_m), REG2 } },
	{ 0xd1, 0xff, { OP3B, N("iowrs"), MEM(iori_m), REG2 } },
	R21L(0xe0, "mulu"),
	{ 0xe1, 0xff, { OP4B, N("muls"), REG2, REG1, IMM16S } },
	{ 0xe3, 0xff, { OP4B, N("extrs"), REG2, REG1, BITF16 } },
	R21L(0xe4, "and"), R21L(0xe5, "or"), R21L(0xe6, "xor"),
	{ 0xe7, 0xff, { OP4B, N("extr"), REG2, REG1, BITF16 } },
	{ 0xeb, 0xff, { OP4B, N("ins"), REG2, REG1, BITF16 } },
	R21L(0xec, "div"), R21L(0xed, "mod"),
	R1I(0x0f0, 0xffe, "mulu", i), R1I(0x1f0, 0xffe, "muls", is), R1I(0x2f0, 0xfff, "sext", i),
	R1I(0x3f0, 0xffe, "sethi", ih), R1I(0x4f0, 0xffe, "and", i), R1I(0x5f0, 0xffe, "or", i),
	R1I(0x6f0, 0xffe, "xor", i), R1I(0x7f0, 0xffe, "mov", is),
	{ 0x7f1, 0xfff, { T(ol0), N("movw"), REG1, IMM16W } },
	R1I(0x9f0, 0xfff, "bset", i), R1I(0xaf0, 0xfff, "bclr", i), R1I(0xbf0, 0xfff, "btgl", i),
	{ 0xcf0, 0xfff, { T(ol0), N("xbit"), REG1, FLAGS, T(fl) } },
	{ 0x8f2, 0xfff, { OP3B, N("setp"), T(fl), REG1 } },
	{ 0x00f4, 0x20fe, { T(ol0), N("bra"), T(p), T(bt) } },
	{ 0x20f4, 0x3ffe, { T(ol0), N("bra"), T(abt), NOP } },
	{ 0x21f4, 0x3fff, { T(ol0), N("call"), T(ct) } },
	{ 0x21f5, 0x3fff, { T(ol0), N("call"), T(ct) } },
	{ 0x28f4, 0x3fff, { T(ol0), N("sleep"), T(fl) } },
	{ 0x30f4, 0x3ffe, { T(ol0), N("add"), SP, T(is) } },
	{ 0x31f4, 0x3fff, { T(ol0), N("bset"), FLAGS, T(fl) } },
	{ 0x32f4, 0x3fff, { T(ol0), N("bclr"), FLAGS, T(fl) } },
	{ 0x33f4, 0x3fff, { T(ol0), N("btgl"), FLAGS, T(fl) } },
	{ 0x0f8, 0xfff, { OP2B, N("ret"), NOP } }, { 0x1f8, 0xfff, { OP2B, N("iret"), NOP } },
	{ 0x2f8, 0xfff, { OP2B, N("exit"), NOP } }, { 0x3f8, 0xfff, { OP2B, N("xdwait") } },
	{ 0x6f8, 0xfff, { OP2B, N("xdfence") } }, { 0x7f8, 0xfff, { OP2B, N("xcwait") } },
	{ 0x8f8, 0xcff, { OP2B, N("trap"), STRAP } },
	{ 0x0f9, 0xfff, { OP2B, N("push"), REG1 } },
	F9(0x1f9, "add", SP, REG1),
	{ 0x4f9, 0xfff, { OP2B, N("bra"), REG1 } },
	{ 0x5f9, 0xfff, { OP2B, N("call"), REG1 } },
	{ 0x8f9, 0xfff, { OP2B, N("itlb"), REG1 } },
	F9(0x9f9, "bset", FLAGS, REG1), F9(0xaf9, "bclr", FLAGS, REG1), F9(0xbf9, "btgl", FLAGS, REG1),
	X3(0x000fa, "iowr", MEM(ior_m), REG2), X3(0x100fa, "iowrs", MEM(ior_m), REG2),
	X3(0x400fa, "xcld", REG1, REG2), X3(0x500fa, "xdld", REG1, REG2), X3(0x600fa, "xdst", REG1, REG2),
	X3(0x800fa, "setp", REG2, REG1),
	{ 0x0fc, 0xfff, { OP2B, N("pop"), REG1 } },
	X3(0x000fd, "mulu", REG1, REG2), X3(0x100fd, "muls", REG1, REG2), X3(0x200fd, "sext", REG1, REG2),
	X3(0x400fd, "and", REG1, REG2), X3(0x500fd, "or", REG1, REG2), X3(0x600fd, "xor", REG1, REG2),
	X3(0x900fd, "bset", REG1, REG2), X3(0xa00fd, "bclr", REG1, REG2), X3(0xb00fd, "btgl", REG1, REG2),
	X3(0x000fe, "mov", SREG2, REG1), X3(0x100fe, "mov", REG2, SREG1),
	X3(0x200fe, "ptlb", REG2, REG1), X3(0x300fe, "vtlb", REG2, REG1),
	{ 0xc00fe, 0xf00ff, { OP3B, N("xbit"), REG2, FLAGS, REG1 } },
	X3R(0x000ff, "mulu"), X3R(0x100ff, "muls"), X3R(0x200ff, "sext"), X3R(0x300ff, "extrs"),
	X3R(0x400ff, "and"), X3R(0x500ff, "or"), X3R(0x600ff, "xor"), X3R(0x700ff, "extr"),
	X3R(0x800ff, "xbit"), X3R(0xc00ff, "div"), X3R(0xd00ff, "mod"),
	{ 0xe00ff, 0xf00ff, { OP3B, N("iords"), REG3, MEM(iorr_m) } },
	{ 0xf00ff, 0xf00ff, { OP3B, N("iord"), REG3, MEM(iorr_m) } },
	END
};

/* --- matching (envydis core-as.c semantics) --- */

struct ctx { struct atom *atoms; int n; };

static void madd(struct mlist *l, struct match m)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 8;
		l->v = realloc(l->v, sizeof *l->v * (unsigned long)l->cap);
		if (!l->v)
			fuc_die("out of memory");
	}
	l->v[l->n++] = m;
}

static struct mlist one(int lpos)
{
	struct mlist l = { 0, 0, 0 };
	struct match m;
	memset(&m, 0, sizeof m);
	m.lpos = lpos;
	madd(&l, m);
	return l;
}

static int setsbf(struct match *r, int pos, int len, u64 num)
{
	if (!len)
		return 1;
	u64 m = ((1ull << len) - 1) << pos, a = (num << pos) & m;
	if ((a & r->m) != (r->a & m & r->m))
		return 0;
	r->a |= a;
	r->m |= m;
	return 1;
}

static u64 getrbf(const struct rbf *bf, u64 a, u64 cpos)
{
	u64 res = ((a >> bf->pos) & ((1ull << bf->len) - 1)) << bf->shr;
	int top = bf->shr + bf->len;
	if (bf->sign && (res & 1ull << (top - 1)))
		res -= 1ull << top;
	if (bf->pcrel)
		res += cpos;
	return res;
}

static u64 rbf_mask(const struct rbf *bf)
{
	int total = bf->shr + bf->len;
	return bf->wrapok && total < 64 ? (1ull << total) - 1 : ~0ull;
}

int fuc_isimm(const struct expr *e)
{
	switch (e->t) {
	case E_NUM: case E_LABEL: return 1;
	case E_REG: case E_MEM: case E_VEC: return 0;
	default: return fuc_isimm(e->e1) && (!e->e2 || fuc_isimm(e->e2));
	}
}

static int setrbf(struct match *r, const struct rbf *bf, struct expr *e)
{
	if (!fuc_isimm(e))
		return 0;
	if (e->t != E_NUM || bf->pcrel) {
		if (r->nrel == 8)
			fuc_die("too many relocations");
		r->rel[r->nrel].bf = bf;
		r->rel[r->nrel].e = e;
		r->nrel++;
		return 1;
	}
	setsbf(r, bf->pos, bf->len, e->num >> bf->shr);
	return (getrbf(bf, r->a, 0) & rbf_mask(bf)) == (e->num & rbf_mask(bf));
}

static int setbf(struct match *r, const struct bf *bf, u64 num)
{
	setsbf(r, bf->pos, bf->len, num);
	return ((r->a >> bf->pos) & ((1ull << bf->len) - 1)) == num;
}

static int matchreg(struct match *r, const struct regd *reg, const struct expr *e)
{
	if (reg->specials) {
		for (int i = 0; reg->specials[i].num != -1; i++)
			if (e->t == E_REG && !strcmp(e->str, reg->specials[i].name))
				return setbf(r, &(struct bf){ reg->pos, reg->len }, (u64)reg->specials[i].num);
	}
	if (e->t != E_REG)
		return 0;
	unsigned long pl = strlen(reg->prefix);
	if (strncmp(e->str, reg->prefix, pl))
		return 0;
	char *end;
	u64 num = strtoull(e->str + pl, &end, 10);
	if (*end)
		return 0;
	if (reg->len)
		return setbf(r, &(struct bf){ reg->pos, reg->len }, num);
	return !num;
}

static int matchshreg(struct match *r, const struct regd *reg, const struct expr *e, int shl)
{
	int sh = 0;
	for (;;) {
		if (e->t == E_SHL && e->e2->t == E_NUM) {
			sh += (int)e->e2->num;
			e = e->e1;
		} else if (e->t == E_MUL && (e->e2->t == E_NUM || e->e1->t == E_NUM)) {
			u64 num = e->e2->t == E_NUM ? e->e2->num : e->e1->num;
			if (!num || (num & (num - 1)))
				return 0;
			while (num != 1)
				num >>= 1, sh++;
			e = e->e2->t == E_NUM ? e->e1 : e->e2;
		} else {
			break;
		}
	}
	return sh == shl && matchreg(r, reg, e);
}

static struct expr zero = { E_NUM, 0, 0, 0, 0 };

static struct expr *addexpr(struct expr *iex, struct expr *e, int flip)
{
	struct expr *n = fuc_alloc(sizeof *n);
	if (!iex) {
		if (!flip)
			return e;
		n->t = E_NEG;
		n->e1 = e;
		return n;
	}
	n->t = flip ? E_SUB : E_ADD;
	n->e1 = iex;
	n->e2 = e;
	return n;
}

static int memaddr(struct expr **iex, struct expr **r1, struct expr **r2, struct expr *e, int flip)
{
	if (fuc_isimm(e)) {
		*iex = addexpr(*iex, e, flip);
		return 1;
	}
	if (e->t == E_ADD)
		return memaddr(iex, r1, r2, e->e1, flip) && memaddr(iex, r1, r2, e->e2, flip);
	if (e->t == E_SUB)
		return memaddr(iex, r1, r2, e->e1, flip) && memaddr(iex, r1, r2, e->e2, !flip);
	if (e->t == E_NEG)
		return memaddr(iex, r1, r2, e->e1, !flip);
	if (flip)
		return 0;
	if (!*r1)
		*r1 = e;
	else if (!*r2)
		*r2 = e;
	else
		return 0;
	return 1;
}

static int matchmem(struct match *r, const struct memd *md, struct expr *e)
{
	if (e->t != E_MEM || strcmp(e->str, md->space))
		return 0;
	struct expr *iex = 0, *r1 = 0, *r2 = 0;
	memaddr(&iex, &r1, &r2, e->e1, 0);
	if (md->imm) {
		if (!setrbf(r, md->imm, iex ? iex : &zero))
			return 0;
	} else if (iex) {
		return 0;
	}
	if (md->reg2) {
		struct match save = *r;
		if (!r1) r1 = &zero;
		if (!r2) r2 = &zero;
		if (!matchreg(r, md->reg, r1) || !matchshreg(r, md->reg2, r2, md->reg2shr)) {
			*r = save;
			if (!matchreg(r, md->reg, r2) || !matchshreg(r, md->reg2, r1, md->reg2shr))
				return 0;
		}
		return 1;
	}
	if (r2)
		return 0;
	return matchreg(r, md->reg, r1 ? r1 : &zero);
}

static struct mlist tabmatch(struct ctx *c, const struct ent *tab, int spos);

static struct mlist atom_match(struct ctx *c, const struct at *a, int spos)
{
	struct mlist none = { 0, 0, 0 };
	struct atom *x = spos < c->n ? &c->atoms[spos] : 0;
	struct match m;
	memset(&m, 0, sizeof m);
	m.lpos = spos + 1;
	switch (a->k) {
	case K_LEN: {
		struct mlist l = one(spos);
		l.v[0].oplen = a->n;
		return l;
	}
	case K_NOP:
		return one(spos);
	case K_NAME:
		return x && x->isname && !strcmp(x->name, a->p) ? one(spos + 1) : none;
	case K_TAB:
		return tabmatch(c, a->p, spos);
	case K_OOPS:
		return none;
	default:
		break;
	}
	if (!x || x->isname)
		return none;
	int ok = 0;
	switch (a->k) {
	case K_REG: ok = matchreg(&m, a->p, x->e); break;
	case K_RIMM: ok = setrbf(&m, a->p, x->e); break;
	case K_IMM: ok = x->e->t == E_NUM && setbf(&m, a->p, x->e->num); break;
	case K_BITF: {
		const struct bf *bf = a->p;
		ok = x->e->t == E_VEC && x->e->e1->t == E_NUM && x->e->e2->t == E_NUM &&
		     setbf(&m, &bf[0], x->e->e1->num) && setbf(&m, &bf[1], x->e->e2->num - x->e->e1->num);
		break;
	}
	case K_MEM: ok = matchmem(&m, a->p, x->e); break;
	}
	if (!ok)
		return none;
	struct mlist l = { 0, 0, 0 };
	madd(&l, m);
	return l;
}

/* Combine a with each of b's matches whose fixed bits agree (envydis mergematches). */
static struct mlist merge(struct match a, struct mlist b)
{
	struct mlist res = { 0, 0, 0 };
	for (int i = 0; i < b.n; i++) {
		struct match nm = b.v[i];
		u64 cm = a.m & nm.m;
		if ((a.a & cm) != (nm.a & cm))
			continue;
		if (!nm.oplen)
			nm.oplen = a.oplen;
		nm.a |= a.a;
		nm.m |= a.m;
		if (a.nrel + nm.nrel > 8)
			fuc_die("too many relocations");
		for (int j = 0; j < a.nrel; j++)
			nm.rel[nm.nrel + j] = a.rel[j];
		nm.nrel += a.nrel;
		madd(&res, nm);
	}
	free(b.v);
	return res;
}

static struct mlist desc(struct ctx *c, struct match m, const struct at *atoms)
{
	struct mlist res = { 0, 0, 0 };
	if (atoms->k == K_END) {
		madd(&res, m);
		return res;
	}
	struct mlist ms = merge(m, atom_match(c, atoms, m.lpos));
	if (atoms[1].k == K_END)
		return ms;
	for (int i = 0; i < ms.n; i++) {
		struct mlist sub = desc(c, ms.v[i], atoms + 1);
		for (int j = 0; j < sub.n; j++)
			madd(&res, sub.v[j]);
		free(sub.v);
	}
	free(ms.v);
	return res;
}

static struct mlist tabmatch(struct ctx *c, const struct ent *tab, int spos)
{
	struct mlist res = { 0, 0, 0 };
	for (int i = 0; ; i++) {
		struct match sm;
		memset(&sm, 0, sizeof sm);
		sm.a = tab[i].val;
		sm.m = tab[i].mask;
		sm.lpos = spos;
		struct mlist sub = desc(c, sm, tab[i].at);
		for (int j = 0; j < sub.n; j++)
			madd(&res, sub.v[j]);
		free(sub.v);
		if (!tab[i].mask)
			break;
	}
	return res;
}

struct mlist fuc_match(struct atom *atoms, int natoms)
{
	struct ctx c = { atoms, natoms };
	struct mlist all = tabmatch(&c, tabm, 0), res = { 0, 0, 0 };
	for (int i = 0; i < all.n; i++)
		if (all.v[i].lpos == natoms)
			madd(&res, all.v[i]);
	free(all.v);
	return res;
}

int fuc_resolve(struct match *m, u64 pos, fuc_calc_fn calc, void *cx)
{
	for (int i = 0; i < m->nrel; i++) {
		const struct rbf *bf = m->rel[i].bf;
		u64 val = calc(m->rel[i].e, cx), num = val;
		if (bf->pcrel)
			num -= pos;
		setsbf(m, bf->pos, bf->len, num >> bf->shr);
		if ((getrbf(bf, m->a, pos) & rbf_mask(bf)) != (val & rbf_mask(bf)))
			return 0;
	}
	return 1;
}
