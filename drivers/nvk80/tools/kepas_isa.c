/*
 * kepas: GK110 instruction forms and operand matching.
 *
 * Each form is transcribed from one entry of envytools envydis/gk110.c (tables tabc, tabi, tabm and
 * the operand tables they name): its fixed bits, then its operands and modifiers in envydis's order,
 * with the bit positions of envydis's bitfields. Only the forms nvk80's kernels use are here. Order
 * matters as in envyas: the forms are tried in the tables' order (tabc, tabi, tabm, each in entry
 * order) and the first full match is the encoding used; an immediate that does not fit makes a form
 * not match, so a later one may. Two envyas rules kept: "0x0" in a register slot is $r255 (reads
 * zero), "0x1" in a predicate slot is $p7 (true).
 *
 * Pattern tokens: a plain word must appear as is; {a|b|c}@P picks a value (its index, or a=V) at bit
 * P (hex), an empty alternative being the default; [w]@P is a flag; % tokens are operands (below).
 *
 * envytools:
 * Copyright (C) 2009-2011 Marcelina Kościelnicka <mwk@0x04.net>
 * Copyright (C) 2012 Christoph Bumiller <e0425955@student.tuwien.ac.at>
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
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */
#define _POSIX_C_SOURCE 200809L   /* strdup, strtok_r under -std=c11 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kepas.h"

#define NOPRED 1u   /* the form has no predicate field (envydis: no T(p)) */

typedef struct { const char *pat; u64 bits; unsigned flags; } kform;

#define LDT "%ty@38"   /* tabldstt: u8 s8 u16 s16 b32 b64 b128 at 0x38 */
#define SDT "%ty@33"   /* tablldstt: the same at 0x33 */
#define ADDOP "{add|sub|subr|addpo}@33"
#define RND "{rn|rm|rp|rz}@2a"
#define ISET "{false|lt|eq|le|gt|ne|ge|true}@34"
#define FSET "{false|lt|eq|le|gt|ne|ge|num|nan|ltu|equ|leu|gtu|neu|geu|true}@33"

static kform g_forms[] = {
    /* tabc (root 0) */
    { "sched %n:02:8 %n:0a:8 %n:12:8 %n:1a:8 %n:22:8 %n:2a:8 %n:32:8", 0x0800000000000000ull, NOPRED },
    { "bra %t",                                             0x120000000000003cull, 0 },   /* cc: always */
    { "exit",                                               0x180000000000003cull, 0 },
    { "{and|or|xor|mov2}@38 b32 %D [not]@3a %A [not]@3b %L", 0x2000000000000000ull, 0 },
    { "add b32 %D ( shl %A %n:38:5 ) %L",                   0xa000000000000000ull, 0 },
    { "ld " LDT " %Dv {ca|cg|cs|cv}@3b %g",                 0xc000000000000000ull, 0 },
    { "st " LDT " {wb|cg|cs|wt}@3b %g %Dv",                 0xe000000000000000ull, 0 },
    /* tabi (root 1) */
    { "{add|subr}@3b [sat]@39 b32 %D %A %L",                0x4000000000000001ull, 0 },
    { ADDOP " [sat]@35 b32 %D %A %I",                       0xc080000000000001ull, 0 },
    { ADDOP " b32 %D ( shl %A %n:2a:5 ) %I",                0xc0c0000000000001ull, 0 },
    { "shr {u32|s32}@33 %D %A {clamp|wrap}@2a %n:17:6",     0xc140000000000001ull, 0 },
    { "mul [high]@2a %D {u32|s32}@2b %A {u32|s32}@2c %I",   0xc1c0000000000001ull, 0 },
    { "shl b32 %D %A {clamp|wrap}@2a %n:17:6",              0xc240000000000001ull, 0 },
    { "add [ftz]@2f [sat]@35 " RND " f32 %D [neg]@33 [abs]@31 %A %F", 0xc2c0000000000001ull, 0 },
    { "mul [ftz]@2f [fmz]@30 [sat]@35 " RND " f32 %D %A %F", 0xc340000000000001ull, 0 },
    { "set b32 %pd %pn " ISET " {u32|s32}@33 %A %I %sl3",   0xb300000000000001ull, 0 },
    /* tabm (root 2) */
    /* tabbar, immediates first: a number here is an immediate, as envydis prints these forms and as
     * Mesa emits bar.sync (0x8540dc00 001c0002). envyas tries $r first and reads "0x0" as $r255, so for
     * "bar sync 0x0 ..." kepas departs from envyas on purpose (tests/test_kepas.c pins it). */
    { "bar sync %n:0a:8 %n:17:12 %ps2a",                    0x8540c00000000002ull, 0 },   /* id, count */
    { "bar sync %n:0a:8 %B %ps2a",                          0x8540800000000002ull, 0 },   /* id, $r */
    { "bar sync %A %n:17:12 %ps2a",                         0x8540400000000002ull, 0 },   /* $r, count */
    { "bar sync %A %B %ps2a",                               0x8540000000000002ull, 0 },   /* $r, $r */
    { "nop",                                                0x8580000000003c02ull, 0 },   /* cc2: always */
    { "mov b32 %D %sr",                                     0x8640000000000002ull, 0 },
    { "set %pd %pn " ISET " {u32|s32}@33 %A %is2 %sl3",     0x1b00000000000002ull, 0 },
    { "set [ftz]@32 %pd %pn " FSET " f32 [neg]@2e [abs]@09 %A [neg]@08 [abs]@2f %is2 %sl3",
                                                            0x1d80000000000002ull, 0 },
    { "shr {u32|s32}@33 %D %A {clamp|wrap}@2a %is2",        0x2140000000000002ull, 0 },
    { ADDOP " [sat]@35 b32 %D %A %is2",                     0x2080000000000002ull, 0 },
    { ADDOP " b32 %D ( shl %A %n:2a:5 ) %is2",              0x20c0000000000002ull, 0 },
    { "mul [high]@2a %D {u32|s32}@2b %A {u32|s32}@2c %is2", 0x21c0000000000002ull, 0 },
    { "{and|or|xor|mov2}@2c b32 %D [not]@2a %A [not]@2b %is2", 0x2200000000000002ull, 0 },
    { "shl b32 %D %A {clamp|wrap}@2a %is2",                 0x2240000000000002ull, 0 },
    { "add [ftz]@2f [sat]@35 " RND " f32 %D [neg]@33 [abs]@31 %A [neg]@30 [abs]@34 %is2",
                                                            0x22c0000000000002ull, 0 },
    { "mul {|div2|div4|div8|mul8|mul4|mul2}@2c [ftz]@2f [fmz]@30 [sat]@35 " RND " [neg]@33 f32 %D %A %is2",
                                                            0x2340000000000002ull, 0 },
    { "mov b32 %D %is2",                                    0x24c0000000000002ull | (0xfull << 0x2a), 0 },
    { "selp b32 %D %A %is2 [not]@2d %ps2a",                 0x2500000000000002ull, 0 },
    { "cvt [ftz]@2f {rni|rmi|rpi|rzi}@2a {u16=1|s16=0x11|u32=2|s32=0x12}@0a %D [neg]@30 [abs]@34 {f16=1|f32=2}@0c %is2",
                                                            0x2580000000000002ull, 0 },
    { "cvt " RND " {f16=1|f32=2}@0a %D [neg]@30 [abs]@34 {u8=0|s8=8|u16=1|s16=9|u32=2|s32=0xa}@0c %is2",
                                                            0x25c0000000000002ull, 0 },
    { "mov b32 %D %L",                                      0x7400000000000002ull | (0xfull << 0x0e), 0 },
    { "shfl {idx|up|down|bfly}@21 b32 %p33 %D %A %sfl %sfm", 0x7880000000000002ull, 0 },
    { "ld " SDT " %Dv %s",                                  0x7a40000000000002ull, 0 },
    { "st " SDT " %s %Dv",                                  0x7ac0000000000002ull, 0 },
    { "membar {cta|gl|sys}@0a",                             0x7cc00000001c0002ull, NOPRED },
};
#define NFORMS ((int)(sizeof(g_forms) / sizeof(g_forms[0])))

u64 *kep_form_bits(int i) { return (i >= 0 && i < NFORMS) ? &g_forms[i].bits : 0; }
int  kep_nforms(void) { return NFORMS; }

/* sreg_sr */
static const struct { int n; const char *name; } g_sregs[] = {
    { 0, "laneid" }, { 2, "nphysid" }, { 3, "physid" }, { 0x20, "tid" }, { 0x21, "tidx" }, { 0x22, "tidy" },
    { 0x23, "tidz" }, { 0x24, "launcharg" }, { 0x25, "ctaidx" }, { 0x26, "ctaidy" }, { 0x27, "ctaidz" },
    { 0x28, "ntid" }, { 0x29, "ntidx" }, { 0x2a, "ntidy" }, { 0x2b, "ntidz" }, { 0x2c, "gridid" },
    { 0x2d, "nctaidx" }, { 0x2e, "nctaidy" }, { 0x2f, "nctaidz" }, { 0x30, "swinbase" }, { 0x31, "swinsz" },
    { 0x32, "smemsz" }, { 0x33, "smembanks" }, { 0x34, "lwinbase" }, { 0x35, "lwinsz" },
    { 0x38, "lanemask_eq" }, { 0x39, "lanemask_lt" }, { 0x3a, "lanemask_le" }, { 0x3b, "lanemask_gt" },
    { 0x3c, "lanemask_ge" }, { 0x40, "trapstat" }, { 0x42, "warperr" }, { 0x50, "clocklo" },
    { 0x51, "clockhi" }, { 0x52, "globaltimerlo" }, { 0x53, "globaltimerhi" },
};

static const char *const g_types[] = { "u8", "s8", "u16", "s16", "b32", "b64", "b128" };

#define MAXTOK 32
typedef struct {
    char    *tok[MAXTOK];
    int      n, pos;
    u64      pc, bits;
    int      regs_hi, width;    /* width: registers a typed ld/st moves (1, 2, 4) */
    kep_lookup_fn look;
    void    *cx;
    char     why[96];           /* why the last form failed on an operand, for the error */
} kmatch;

static int place(kmatch *m, long long v, int pos, int len, int sign) {
    long long lo = sign ? -(1ll << (len - 1)) : 0, hi = sign ? (1ll << (len - 1)) - 1 : (1ll << len) - 1;
    if (v < lo || v > hi) {
        snprintf(m->why, sizeof m->why, "value %lld does not fit %d bits", v, len);
        return -1;
    }
    u64 mask = (len >= 64) ? ~0ull : ((1ull << len) - 1);
    m->bits |= ((u64)v & mask) << pos;
    return 0;
}

static int num(const char *s, long long *v) {
    char *e;
    if (!*s) return -1;
    long long x = strtoll(s, &e, 0);
    if (*e) {   /* 0xffffffff-style values past LLONG_MAX never occur here; reject junk */
        return -1;
    }
    *v = x;
    return 0;
}

static void note_reg(kmatch *m, int r, int width) {
    if (r != 255 && r + width - 1 > m->regs_hi) m->regs_hi = r + width - 1;
}

/* $rN, $rNd, $rNq (suffix must be want: 0, 'd', 'q'), or "0x0" / "0" = $r255 when want is 0 */
static int reg(kmatch *m, const char *s, int want, int pos) {
    if (want == 0 && (!strcmp(s, "0x0") || !strcmp(s, "0"))) return place(m, 255, pos, 8, 0);
    if (strncmp(s, "$r", 2) || s[2] < '0' || s[2] > '9') return -1;
    char *e;
    long r = strtol(s + 2, &e, 10);
    if ((want && (e[0] != want || e[1])) || (!want && *e) || r < 0 || r > 255) return -1;
    note_reg(m, (int)r, want == 'q' ? 4 : want == 'd' ? 2 : 1);
    return place(m, r, pos, 8, 0);
}

/* $pN (0..6) or "0x1" / "1" = $p7 */
static int pred(kmatch *m, const char *s, int pos) {
    if (!strcmp(s, "0x1") || !strcmp(s, "1")) return place(m, 7, pos, 3, 0);
    if (strncmp(s, "$p", 2) || s[2] < '0' || s[2] > '6' || s[3]) return -1;
    return place(m, s[2] - '0', pos, 3, 0);
}

/* a name with an optional +N / -N: params, constants, labels */
static int named(kmatch *m, const char *s, int is_label, long long *v) {
    char name[64];
    long long add = 0;
    int i = 0;
    while (s[i] && s[i] != '+' && s[i] != '-' && i < 63) { name[i] = s[i]; i++; }
    name[i] = 0;
    if (s[i] && num(s + i + (s[i] == '+'), &add)) return -1;
    u64 base;
    if (!m->look || m->look(m->cx, name, is_label, &base)) {
        snprintf(m->why, sizeof m->why, "unknown %s %s", is_label ? "label" : "name", name);
        return -1;
    }
    *v = (long long)base + add;
    return 0;
}

static int value(kmatch *m, const char *s, long long *v) {
    if (!num(s, v)) return 0;
    if ((s[0] >= 'a' && s[0] <= 'z') || s[0] == '_') return named(m, s, 0, v);
    return -1;
}

/* cB[OFF]: bank at 0x25 (5 bits), byte offset >> 2 at 0x17 (14 bits) */
static int cmem(kmatch *m, const char *s) {
    char *e, inner[64];
    if (s[0] != 'c' || s[1] < '0' || s[1] > '9') return -1;
    long bank = strtol(s + 1, &e, 10);
    size_t n = strlen(e);
    long long off;
    if (e[0] != '[' || n < 3 || e[n - 1] != ']' || n - 2 >= sizeof inner) return -1;
    memcpy(inner, e + 1, n - 2);
    inner[n - 2] = 0;
    if (value(m, inner, &off) || (off & 3)) return -1;
    if (place(m, bank, 0x25, 5, 0)) return -1;
    return place(m, off >> 2, 0x17, 14, 0);
}

/* S[$rN+OFF], S[$rNd+OFF] (global only: bit 0x37), S[OFF] (= $r255) */
static int mem(kmatch *m, const char *s, char space, int offbits) {
    char inner[64], *p, *e;
    size_t n = strlen(s);
    long long off = 0;
    if (s[0] != space || s[1] != '[' || s[n - 1] != ']' || n - 3 >= sizeof inner) return -1;
    memcpy(inner, s + 2, n - 3);
    inner[n - 3] = 0;
    p = inner;
    if (p[0] == '$') {
        if (strncmp(p, "$r", 2)) return -1;
        long r = strtol(p + 2, &e, 10);
        if (r < 0 || r > 255 || e == p + 2) return -1;
        if (*e == 'd') {
            if (space != 'g') return -1;
            m->bits |= 1ull << 0x37;
            note_reg(m, (int)r, 2);
            e++;
        } else {
            note_reg(m, (int)r, 1);
        }
        if (place(m, r, 0x0a, 8, 0)) return -1;
        if (*e == '+') e++;
        if (*e && value(m, e, &off)) return -1;
    } else {
        if (place(m, 255, 0x0a, 8, 0) || value(m, p, &off)) return -1;
    }
    return place(m, off, 0x17, offbits, 1);
}

/* {a|b=V|...}@P: returns 0 when the current token matched an alternative (or the default applied) */
static int alts(kmatch *m, const char *spec) {
    const char *at = strrchr(spec, '@');
    int pos = (int)strtol(at + 1, 0, 16), idx = 0, width = 1, matched = -1, has_default = 0;
    long maxv = 0, val = 0, chosen = 0;
    const char *p = spec + 1;
    while (p < at - 1) {
        const char *q = p;
        while (q < at - 1 && *q != '|') q++;
        const char *eq = memchr(p, '=', (size_t)(q - p));
        size_t nl = (size_t)((eq ? eq : q) - p);
        val = eq ? strtol(eq + 1, 0, 0) : idx;
        if (val > maxv) maxv = val;
        if (nl == 0) { has_default = 1; if (matched < 0) chosen = val; }
        else if (matched < 0 && m->pos < m->n && strlen(m->tok[m->pos]) == nl && !strncmp(m->tok[m->pos], p, nl)) {
            matched = idx;
            chosen = val;
        }
        idx++;
        p = q + 1;
    }
    while ((1l << width) <= maxv) width++;
    if (matched >= 0) m->pos++;
    else if (!has_default) return -1;
    return place(m, chosen, pos, width, 0);
}

static const char *cur(kmatch *m) { return m->pos < m->n ? m->tok[m->pos] : 0; }

static int operand(kmatch *m, const char *o) {
    const char *t = cur(m);
    long long v;
    if (!strncmp(o, "%sl3", 4)) {   /* tabsetlop3: optional "and|or|xor [not] $pN"; none = and $p7 */
        int op = !t ? -1 : !strcmp(t, "and") ? 0 : !strcmp(t, "or") ? 1 : !strcmp(t, "xor") ? 2 : -1;
        if (op < 0) return place(m, 7, 0x2a, 3, 0);
        m->pos++;
        if (cur(m) && !strcmp(cur(m), "not")) { m->bits |= 1ull << 0x2d; m->pos++; }
        if (!cur(m) || pred(m, cur(m), 0x2a)) return -1;
        m->pos++;
        return place(m, op, 0x30, 2, 0);
    }
    if (!t) return -1;
    int rc = -1;
    if (!strcmp(o, "%D"))        rc = reg(m, t, 0, 0x02);
    else if (!strcmp(o, "%A"))   rc = reg(m, t, 0, 0x0a);
    else if (!strcmp(o, "%B"))   rc = reg(m, t, 0, 0x17);
    else if (!strcmp(o, "%Dv"))  rc = reg(m, t, m->width == 4 ? 'q' : m->width == 2 ? 'd' : 0, 0x02);
    else if (!strcmp(o, "%pd"))  rc = pred(m, t, 0x05);
    else if (!strcmp(o, "%pn"))  rc = pred(m, t, 0x02);
    else if (!strcmp(o, "%p33")) rc = pred(m, t, 0x33);
    else if (!strcmp(o, "%ps2a")) rc = pred(m, t, 0x2a);
    else if (!strcmp(o, "%L"))   rc = (value(m, t, &v) || v < -(1ll << 31) || v > 0xffffffffll) ? -1
                                      : place(m, v & 0xffffffffll, 0x17, 32, 0);
    else if (!strcmp(o, "%I") || !strcmp(o, "%F")) {   /* i3bimm / fimm: 19 bits at 0x17, the 20th at 0x3b */
        if (value(m, t, &v)) return -1;
        if (o[1] == 'F') {
            if (v < 0 || v > 0xffffffffll || (v & 0xfff)) return -1;
            v >>= 12;
        } else if (v < -(1ll << 19) || v >= (1ll << 19)) {
            snprintf(m->why, sizeof m->why, "value %lld does not fit 20 bits", v);
            return -1;
        }
        rc = place(m, v & 0x7ffff, 0x17, 19, 0) || place(m, (v >> 19) & 1, 0x3b, 1, 0);
    } else if (!strncmp(o, "%n:", 3)) {
        int pos = (int)strtol(o + 3, 0, 16), len = atoi(strchr(o + 3, ':') + 1);
        rc = value(m, t, &v) ? -1 : place(m, v, pos, len, 0);
    } else if (!strcmp(o, "%ty@38") || !strcmp(o, "%ty@33")) {
        int pos = !strcmp(o, "%ty@38") ? 0x38 : 0x33;
        for (int i = 0; i < 7; i++)
            if (!strcmp(t, g_types[i])) {
                m->width = i == 6 ? 4 : i == 5 ? 2 : 1;
                rc = place(m, i, pos, 3, 0);
            }
    } else if (!strcmp(o, "%sr")) {
        if (t[0] == '$')
            for (size_t i = 0; i < sizeof g_sregs / sizeof g_sregs[0]; i++)
                if (!strcmp(t + 1, g_sregs[i].name)) rc = place(m, g_sregs[i].n, 0x17, 8, 0);
    } else if (!strcmp(o, "%is2")) {   /* tabis2: c[] (bits 62-63 = 1) or $r at 0x17 (3) */
        if (!cmem(m, t)) { m->bits |= 1ull << 62; rc = 0; }
        else if (!reg(m, t, 0, 0x17)) { m->bits |= 3ull << 62; rc = 0; }
    } else if (!strcmp(o, "%g"))   rc = mem(m, t, 'g', 32);
    else if (!strcmp(o, "%s"))     rc = mem(m, t, 's', 24);
    else if (!strcmp(o, "%t")) {   /* ctargoff: signed 24 at 0x17, from pc + 8 */
        if (t[0] == '#') rc = named(m, t + 1, 1, &v);
        else rc = num(t, &v);
        if (!rc) rc = place(m, v - (long long)(m->pc + 8), 0x17, 24, 1);
    } else if (!strcmp(o, "%sfl")) {   /* sflane: $r at 0x17, or 5-bit imm (bit 0x1f) */
        if (!reg(m, t, 0, 0x17)) rc = 0;
        else if (!num(t, &v) && !place(m, v, 0x17, 5, 0)) { m->bits |= 1ull << 0x1f; rc = 0; }
    } else if (!strcmp(o, "%sfm")) {   /* sfmask: $r at 0x2a, or 13-bit imm at 0x25 (bit 0x20) */
        if (!reg(m, t, 0, 0x2a)) rc = 0;
        else if (!num(t, &v) && !place(m, v, 0x25, 13, 0)) { m->bits |= 1ull << 0x20; rc = 0; }
    }
    if (rc == 0) m->pos++;
    return rc;
}

static int try_form(kmatch *m, const kform *f) {
    char pat[256], *save = 0;
    strncpy(pat, f->pat, sizeof pat - 1);
    pat[sizeof pat - 1] = 0;
    m->bits = f->bits;
    m->width = 1;
    for (char *p = strtok_r(pat, " ", &save); p; p = strtok_r(0, " ", &save)) {
        if (p[0] == '{') {
            if (alts(m, p)) return -1;
        } else if (p[0] == '[') {
            char *close = strchr(p, ']');
            size_t nl = (size_t)(close - p - 1);
            if (cur(m) && strlen(cur(m)) == nl && !strncmp(cur(m), p + 1, nl)) {
                m->bits |= 1ull << strtol(close + 2, 0, 16);
                m->pos++;
            }
        } else if (p[0] == '%') {
            if (operand(m, p)) return -1;
        } else {
            if (!cur(m) || strcmp(cur(m), p)) return -1;
            m->pos++;
        }
    }
    return m->pos == m->n ? 0 : -1;
}

int kep_encode(const char *line, u64 pc, kep_lookup_fn look, void *cx, u64 *out, int *regs_hi,
               char *err, int errlen) {
    char buf[256], *p = buf;
    kmatch m;
    memset(&m, 0, sizeof m);
    m.pc = pc;
    m.look = look;
    m.cx = cx;
    if (strlen(line) >= sizeof buf) { snprintf(err, (size_t)errlen, "line too long"); return -1; }
    /* tokens: words, with ( and ) apart */
    char *w = buf;
    for (const char *s = line; *s; s++) {
        if (*s == '(' || *s == ')') { *w++ = ' '; *w++ = *s; *w++ = ' '; }
        else *w++ = *s;
        if (w - buf > (long)sizeof buf - 4) { snprintf(err, (size_t)errlen, "line too long"); return -1; }
    }
    *w = 0;
    for (char *t = strtok_r(buf, " \t", &p); t; t = strtok_r(0, " \t", &p)) {
        if (m.n == MAXTOK) { snprintf(err, (size_t)errlen, "too many tokens"); return -1; }
        m.tok[m.n++] = t;
    }
    /* tabp: "$pN ..." or "( not $pN ) ..." */
    int pr = 7, pnot = 0, first = 0;
    if (m.n >= 4 && !strcmp(m.tok[0], "(") && !strcmp(m.tok[1], "not") && !strcmp(m.tok[3], ")")) {
        if (strncmp(m.tok[2], "$p", 2) || m.tok[2][2] < '0' || m.tok[2][2] > '6' || m.tok[2][3]) goto bad_pred;
        pr = m.tok[2][2] - '0';
        pnot = 1;
        first = 4;
    } else if (m.n >= 1 && !strncmp(m.tok[0], "$p", 2)) {
        if (m.tok[0][2] < '0' || m.tok[0][2] > '6' || m.tok[0][3]) goto bad_pred;
        pr = m.tok[0][2] - '0';
        first = 1;
    }
    for (int i = 0; i < NFORMS; i++) {
        if ((g_forms[i].flags & NOPRED) && first) continue;
        m.pos = first;
        m.regs_hi = -1;
        if (try_form(&m, &g_forms[i]) == 0) {
            if (!(g_forms[i].flags & NOPRED)) m.bits |= ((u64)pr << 0x12) | ((u64)pnot << 0x15);
            *out = m.bits;
            if (regs_hi) *regs_hi = m.regs_hi;
            return 0;
        }
    }
    snprintf(err, (size_t)errlen, "no GK110 form matches%s%s", m.why[0] ? ": " : "", m.why);
    return -1;
bad_pred:
    snprintf(err, (size_t)errlen, "bad predicate");
    return -1;
}
