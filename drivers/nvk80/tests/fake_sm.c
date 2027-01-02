/*
 * fake_sm.c — a functional GK110 SM for the host tests (see fake_sm.h). Instruction values, masks and
 * field positions are read from envytools envydis/gk110.c (MIT): the entries of tabc, tabi and tabm
 * that kepas emits, and the operand bitfields they use.
 */
#include "fake_sm.h"
#include "fake_fifo.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

fake_sm_hooks fake_sm_hook = { -1, 0, 0, 0, 0 };

#define MAX_WARP_INSNS 50000000ull
#define CODE_CACHE     8192

typedef uint64_t u64;

static const fake_sm_launch *L;
static fake_sm_result *R;
static u64 g_insns;
static u64 g_code[CODE_CACHE];
static uint8_t g_have[CODE_CACHE];

typedef struct {
    uint32_t *reg;              /* [32][256] */
    uint8_t   pred[32];         /* bit n = $pn; $p7 always reads 1 */
    uint32_t  tid[32][3];
    uint32_t  live;             /* lanes that exist and have not exited */
    u64       pc;
    int       waiting, done;
} warp;

static uint8_t *g_shared;
static uint32_t g_cta[3];

static u64 F(u64 w, int pos, int len) { return (w >> pos) & ((len >= 64) ? ~0ull : ((1ull << len) - 1)); }
static int32_t sext(u64 v, int len) { return (int32_t)((int64_t)(v << (64 - len)) >> (64 - len)); }
static float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static uint32_t u32f(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

static int fail(int e, u64 pc, u64 w) {
    if (!R->err) {
        R->err = e;
        R->err_pc = pc;
        R->err_word_lo = (uint32_t)w;
        R->err_word_hi = (uint32_t)(w >> 32);
    }
    return -1;
}

static int fetch(u64 pc, u64 *w) {
    u64 i = pc / 8u, pa;
    if (i >= CODE_CACHE) return -1;
    if (!g_have[i]) {
        uint32_t lo, hi;
        if (fake_translate(L->inst, L->code_va + pc, &pa)) return -1;
        lo = fake_vram_rd(pa);
        if (fake_translate(L->inst, L->code_va + pc + 4, &pa)) return -1;
        hi = fake_vram_rd(pa);
        g_code[i] = (u64)hi << 32 | lo;
        g_have[i] = 1;
    }
    *w = g_code[i];
    return 0;
}

static int rreg(warp *wp, int lane, int r, uint32_t *v, u64 pc, u64 w) {
    if (r == 255) { *v = 0; return 0; }
    if (r >= (int)L->regs) return fail(FSM_REG, pc, w);
    if (r > R->max_reg) R->max_reg = r;
    *v = wp->reg[lane * 256 + r];
    return 0;
}

static int wreg(warp *wp, int lane, int r, uint32_t v, u64 pc, u64 w) {
    if (r == 255) return 0;
    if (r >= (int)L->regs) return fail(FSM_REG, pc, w);
    if (r > R->max_reg) R->max_reg = r;
    wp->reg[lane * 256 + r] = v;
    return 0;
}

static int rpred(const warp *wp, int lane, int p) { return p == 7 ? 1 : (wp->pred[lane] >> p) & 1; }
static void wpred(warp *wp, int lane, int p, int v) {
    if (p == 7) return;
    wp->pred[lane] = (uint8_t)((wp->pred[lane] & ~(1u << p)) | ((unsigned)(v != 0) << p));
}

static int cread(uint32_t bank, uint32_t off, uint32_t *v, u64 pc, u64 w) {
    u64 pa;
    if (bank != 0 || off + 4u > L->cb0_size || (off & 3u) || fake_translate(L->inst, L->cb0_va + off, &pa))
        return fail(FSM_CONST, pc, w);
    *v = fake_vram_rd(pa);
    return 0;
}

/* tabis2: bits 62-63 = 1 is c[bank 0x25][off 0x17 << 2], 3 is $r at 0x17 */
static int src2(warp *wp, int lane, u64 w, u64 pc, uint32_t *v) {
    switch (F(w, 62, 2)) {
    case 1: return cread((uint32_t)F(w, 0x25, 5), (uint32_t)F(w, 0x17, 14) << 2, v, pc, w);
    case 3: return rreg(wp, lane, (int)F(w, 0x17, 8), v, pc, w);
    default: return fail(FSM_UNMODELED, pc, w);
    }
}

static int gmem(u64 va, uint32_t *v, int wr) {
    u64 pa;
    if (fake_translate(L->inst, va & ~3ull, &pa)) return -1;
    if (wr) fake_vram_wr(pa, *v);
    else *v = fake_vram_rd(pa);
    return 0;
}

/* a load or store of type t (u8 s8 u16 s16 b32 b64 b128) at addr; space 0 global, 1 shared */
static int memop(warp *wp, int lane, int space, int wr, int t, u64 addr, int reg, u64 pc, u64 w) {
    static const int size[7] = { 1, 1, 2, 2, 4, 8, 16 };
    int sz = size[t], err = space ? FSM_SHARED : FSM_GLOBAL;
    if (addr % (u64)sz) return fail(err, pc, w);
    if (space && addr + (u64)sz > L->shared) return fail(err, pc, w);
    for (int k = 0; k < (sz < 4 ? 1 : sz / 4); k++) {
        u64 a = addr + 4u * (u64)k;
        uint32_t word, v = 0;
        if (space) memcpy(&word, g_shared + (a & ~3ull), 4);
        else if (gmem(a, &word, 0)) return fail(err, pc, w);
        if (!wr) {
            if (sz == 1) v = t == 1 ? (uint32_t)(int32_t)(int8_t)(word >> (8 * (a & 3))) : (word >> (8 * (a & 3))) & 0xffu;
            else if (sz == 2) v = t == 3 ? (uint32_t)(int32_t)(int16_t)(word >> (8 * (a & 2))) : (word >> (8 * (a & 2))) & 0xffffu;
            else v = word;
            if (wreg(wp, lane, reg + k, v, pc, w)) return -1;
            continue;
        }
        if (rreg(wp, lane, reg + k, &v, pc, w)) return -1;
        if (sz == 1) word = (word & ~(0xffu << (8 * (a & 3)))) | (v & 0xffu) << (8 * (a & 3));
        else if (sz == 2) word = (word & ~(0xffffu << (8 * (a & 2)))) | (v & 0xffffu) << (8 * (a & 2));
        else word = v;
        if (space) { memcpy(g_shared + (a & ~3ull), &word, 4); continue; }
        if (fake_sm_hook.no_writes) { fake_sm_hook.stores++; continue; }
        if ((int64_t)fake_sm_hook.stores++ == fake_sm_hook.bad_store) word ^= 0x100u;
        if (gmem(a, &word, 1)) return fail(err, pc, w);
    }
    return 0;
}

static int icmp(int cond, int sgn, uint32_t a, uint32_t b) {
    int lt = sgn ? (int32_t)a < (int32_t)b : a < b, eq = a == b;
    switch (cond) {
    case 0: return 0;
    case 1: return lt;
    case 2: return eq;
    case 3: return lt || eq;
    case 4: return !lt && !eq;
    case 5: return !eq;
    case 6: return !lt;
    default: return 1;
    }
}

static int fcmp(int cond, float a, float b) {
    int un = isnan(a) || isnan(b);
    int lt = a < b, eq = a == b, gt = a > b;
    switch (cond) {
    case 0: return 0;
    case 1: return lt;
    case 2: return eq;
    case 3: return lt || eq;
    case 4: return gt;
    case 5: return !un && !eq;
    case 6: return gt || eq;
    case 7: return !un;
    case 8: return un;
    case 9: return un || lt;
    case 10: return un || eq;
    case 11: return un || lt || eq;
    case 12: return un || gt;
    case 13: return !eq;
    case 14: return un || gt || eq;
    default: return 1;
    }
}

/* tabsetlop3: and / or / xor with a (maybe negated) predicate at 0x2a */
static int setlop(const warp *wp, int lane, u64 w, int r) {
    int q = rpred(wp, lane, (int)F(w, 0x2a, 3)) ^ (int)F(w, 0x2d, 1);
    switch (F(w, 0x30, 2)) {
    case 0: return r && q;
    case 1: return r || q;
    default: return r ^ q;
    }
}

static uint32_t shift(int left, int sgn, int wrap, uint32_t a, uint32_t n) {
    if (wrap) n &= 31u;
    if (n >= 32u) return left ? 0 : (sgn && (a >> 31)) ? 0xffffffffu : 0;
    return left ? a << n : sgn ? (uint32_t)((int32_t)a >> n) : a >> n;
}

static int sreg(const warp *wp, int lane, int s, uint32_t *v) {
    switch (s) {
    case 0x00: *v = (uint32_t)lane; return 0;
    case 0x21: case 0x22: case 0x23: *v = wp->tid[lane][s - 0x21]; return 0;
    case 0x25: case 0x26: case 0x27: *v = g_cta[s - 0x25]; return 0;
    case 0x50: case 0x52:       /* clocklo, globaltimerlo (fake_sm_hook.sm_khz) */
        if (!fake_sm_hook.sm_khz) return -1;
        *v = (uint32_t)(s == 0x50 ? fake_sm_hook.cycles
                                  : fake_sm_hook.cycles * 1000000u / fake_sm_hook.sm_khz);
        return 0;
    /* ntid 0x29-0x2b and nctaid 0x2d-0x2f are not modeled: on the die $nctaidx did not read the grid's
     * width (attn.kas's heads past the third were wrong with it, right with a parameter), and Mesa
     * reads neither register on Kepler compute (it loads them from a driver constant buffer) */
    default: return -1;
    }
}

/* one ALU or memory instruction for one lane; results written at once (shfl is done by the caller) */
static int lane_op(warp *wp, int lane, u64 w, u64 pc) {
    int root = (int)(w & 3), d = (int)F(w, 0x02, 8), s1r = (int)F(w, 0x0a, 8);
    uint32_t a = 0, b = 0, v = 0;
    if (root == 0) {
        int top = (int)F(w, 61, 3);
        if (top == 6 || top == 7) {   /* ld / st global */
            int t = (int)F(w, 0x38, 3);
            uint32_t lo, hi = 0;
            if (t > 6) return fail(FSM_ILLEGAL, pc, w);
            if (rreg(wp, lane, s1r, &lo, pc, w)) return -1;
            if (F(w, 0x37, 1) && rreg(wp, lane, s1r + 1, &hi, pc, w)) return -1;
            u64 addr = ((u64)hi << 32 | lo) + (u64)(int64_t)sext(F(w, 0x17, 32), 32);
            if (!F(w, 0x37, 1)) addr &= 0xffffffffull;
            return memop(wp, lane, 0, top == 7, t, addr, d, pc, w);
        }
        if (rreg(wp, lane, s1r, &a, pc, w)) return -1;
        b = (uint32_t)F(w, 0x17, 32);
        if (top == 1) {               /* logop LIMM */
            if (F(w, 0x37, 1) || F(w, 0x3c, 1) || F(w, 0x16, 1)) return fail(FSM_UNMODELED, pc, w);
            if (F(w, 0x3a, 1)) a = ~a;
            if (F(w, 0x3b, 1)) b = ~b;
            int op = (int)F(w, 0x38, 2);
            v = op == 0 ? a & b : op == 1 ? a | b : op == 2 ? a ^ b : b;
        } else if (top == 5) {        /* add (shl s1 n) LIMM */
            v = (a << F(w, 0x38, 5)) + b;
        } else {
            return fail(FSM_UNMODELED, pc, w);
        }
        return wreg(wp, lane, d, v, pc, w);
    }
    if (root == 1) {
        if (F(w, 0x16, 1)) return fail(FSM_UNMODELED, pc, w);
        uint32_t i3b = (uint32_t)sext(F(w, 0x17, 19) | F(w, 0x3b, 1) << 19, 20);
        uint32_t fimm = (uint32_t)(F(w, 0x17, 19) | F(w, 0x3b, 1) << 19) << 12;
        if (rreg(wp, lane, s1r, &a, pc, w)) return -1;
        if ((w & 0xf400000000000003ull) == 0x4000000000000001ull) {   /* add / subr LIMM */
            if (F(w, 0x39, 1) || F(w, 0x37, 1) || F(w, 0x38, 1)) return fail(FSM_UNMODELED, pc, w);
            b = (uint32_t)F(w, 0x17, 32);
            return wreg(wp, lane, d, F(w, 0x3b, 1) ? b - a : a + b, pc, w);
        }
        if ((w & 0xb780000000000003ull) == 0xb300000000000001ull) {   /* set b32 $p $p cond s1 i3b */
            int r = icmp((int)F(w, 0x34, 3), (int)F(w, 0x33, 1), a, i3b);
            wpred(wp, lane, (int)F(w, 0x05, 3), setlop(wp, lane, w, r));
            wpred(wp, lane, (int)F(w, 0x02, 3), setlop(wp, lane, w, !r));
            return 0;
        }
        if (F(w, 62, 2) != 3) return fail(FSM_UNMODELED, pc, w);
        switch (w & 0x37c0000000000003ull) {
        case 0x0080000000000001ull: case 0x00c0000000000001ull: {   /* addop, addop (shl) */
            int op = (int)F(w, 0x33, 2);
            if (F(w, 0x35, 1) || F(w, 0x32, 1) || F(w, 0x2e, 1) || op == 3) return fail(FSM_UNMODELED, pc, w);
            if ((w & 0x37c0000000000003ull) == 0x00c0000000000001ull) a <<= F(w, 0x2a, 5);
            v = op == 0 ? a + i3b : op == 1 ? a - i3b : i3b - a;
            break;
        }
        case 0x0140000000000001ull: v = shift(0, (int)F(w, 0x33, 1), (int)F(w, 0x2a, 1), a, (uint32_t)F(w, 0x17, 6)); break;
        case 0x0240000000000001ull: v = shift(1, 0, (int)F(w, 0x2a, 1), a, (uint32_t)F(w, 0x17, 6)); break;
        case 0x01c0000000000001ull: {
            int64_t x = F(w, 0x2b, 1) ? (int64_t)(int32_t)a : (int64_t)a, y = F(w, 0x2c, 1) ? (int64_t)(int32_t)i3b : (int64_t)(uint32_t)i3b;
            uint64_t p = (uint64_t)(x * y);
            v = F(w, 0x2a, 1) ? (uint32_t)(p >> 32) : (uint32_t)p;
            break;
        }
        case 0x02c0000000000001ull: case 0x0340000000000001ull: {
            /* rn only; no ftz (0x2f), sat (0x35), fmz (0x30, mul) */
            if (F(w, 0x2f, 1) || F(w, 0x35, 1) || F(w, 0x2a, 2)) return fail(FSM_UNMODELED, pc, w);
            float x = f32(a);
            if ((w & 0x37c0000000000003ull) == 0x02c0000000000001ull) {
                if (F(w, 0x31, 1)) x = fabsf(x);
                if (F(w, 0x33, 1)) x = -x;
                volatile float r = x + f32(fimm);
                v = u32f(r);
            } else {
                if (F(w, 0x30, 1)) return fail(FSM_UNMODELED, pc, w);
                volatile float r = x * f32(fimm);
                v = u32f(r);
            }
            break;
        }
        default: return fail(FSM_ILLEGAL, pc, w);
        }
        return wreg(wp, lane, d, v, pc, w);
    }
    if (root != 2 || F(w, 0x16, 1)) return fail(FSM_ILLEGAL, pc, w);
    if ((w & 0xbfc0000000000003ull) == 0x8640000000000002ull) {       /* s2r */
        if (sreg(wp, lane, (int)F(w, 0x17, 8), &v)) return fail(FSM_UNMODELED, pc, w);
        return wreg(wp, lane, d, v, pc, w);
    }
    if ((w & 0x7f80000000000003ull) == 0x7400000000000002ull) {       /* mov LIMM */
        if (F(w, 0x0e, 4) != 0xf) return fail(FSM_UNMODELED, pc, w);
        return wreg(wp, lane, d, (uint32_t)F(w, 0x17, 32), pc, w);
    }
    if ((w & 0x7fc0000000000003ull) == 0x7a40000000000002ull || (w & 0x7fc0000000000003ull) == 0x7ac0000000000002ull) {
        int t = (int)F(w, 0x33, 3);
        if (t > 6 || rreg(wp, lane, s1r, &a, pc, w)) return t > 6 ? fail(FSM_ILLEGAL, pc, w) : -1;
        u64 addr = (u64)(uint32_t)((int32_t)a + sext(F(w, 0x17, 24), 24));
        return memop(wp, lane, 1, (w & 0x7fc0000000000003ull) == 0x7ac0000000000002ull, t, addr, d, pc, w);
    }
    if ((w & 0x7fc0000000000003ull) == 0x7cc0000000000002ull) return 0;   /* membar */
    if ((w & 0xffc0000000000003ull) == 0x8580000000000002ull) return 0;   /* nop */
    /* mov and cvt have no src1: those bits are their types and lane mask */
    u64 op = w & 0x3fc0000000000003ull;
    int no_src1 = op == 0x24c0000000000002ull || op == 0x2580000000000002ull || op == 0x25c0000000000002ull;
    if ((!no_src1 && rreg(wp, lane, s1r, &a, pc, w)) || src2(wp, lane, w, pc, &b)) return -1;
    switch (op) {
    case 0x1b00000000000002ull: case 0x1b40000000000002ull: {   /* set $p $p cond s1 s2 (mask 0x3f80) */
        int r = icmp((int)F(w, 0x34, 3), (int)F(w, 0x33, 1), a, b);
        if (F(w, 0x2e, 1)) return fail(FSM_UNMODELED, pc, w);
        wpred(wp, lane, (int)F(w, 0x05, 3), setlop(wp, lane, w, r));
        wpred(wp, lane, (int)F(w, 0x02, 3), setlop(wp, lane, w, !r));
        return 0;
    }
    case 0x1d80000000000002ull: case 0x1dc0000000000002ull: {   /* set $p $p cond f32 s1 s2 */
        float x = f32(a), y = f32(b);
        if (F(w, 0x32, 1)) return fail(FSM_UNMODELED, pc, w);
        if (F(w, 0x09, 1)) x = fabsf(x);
        if (F(w, 0x2e, 1)) x = -x;
        if (F(w, 0x2f, 1)) y = fabsf(y);
        if (F(w, 0x08, 1)) y = -y;
        int r = fcmp((int)F(w, 0x33, 4), x, y);
        wpred(wp, lane, (int)F(w, 0x05, 3), setlop(wp, lane, w, r));
        wpred(wp, lane, (int)F(w, 0x02, 3), setlop(wp, lane, w, !r));
        return 0;
    }
    case 0x2140000000000002ull: v = shift(0, (int)F(w, 0x33, 1), (int)F(w, 0x2a, 1), a, b); break;
    case 0x2240000000000002ull: v = shift(1, 0, (int)F(w, 0x2a, 1), a, b); break;
    case 0x2080000000000002ull: case 0x20c0000000000002ull: {
        int op = (int)F(w, 0x33, 2);
        if (F(w, 0x35, 1) || F(w, 0x32, 1) || F(w, 0x2e, 1) || op == 3) return fail(FSM_UNMODELED, pc, w);
        if ((w & 0x3fc0000000000003ull) == 0x20c0000000000002ull) a <<= F(w, 0x2a, 5);
        v = op == 0 ? a + b : op == 1 ? a - b : b - a;
        break;
    }
    case 0x21c0000000000002ull: {
        int64_t x = F(w, 0x2b, 1) ? (int64_t)(int32_t)a : (int64_t)a, y = F(w, 0x2c, 1) ? (int64_t)(int32_t)b : (int64_t)b;
        uint64_t p = (uint64_t)(x * y);
        if (F(w, 0x32, 1)) return fail(FSM_UNMODELED, pc, w);
        v = F(w, 0x2a, 1) ? (uint32_t)(p >> 32) : (uint32_t)p;
        break;
    }
    case 0x2200000000000002ull: {
        if (F(w, 0x2a, 1)) a = ~a;
        if (F(w, 0x2b, 1)) b = ~b;
        int op = (int)F(w, 0x2c, 2);
        v = op == 0 ? a & b : op == 1 ? a | b : op == 2 ? a ^ b : b;
        break;
    }
    case 0x22c0000000000002ull: {   /* add f32 */
        float x = f32(a), y = f32(b);
        if (F(w, 0x2f, 1) || F(w, 0x35, 1) || F(w, 0x2a, 2)) return fail(FSM_UNMODELED, pc, w);
        if (F(w, 0x31, 1)) x = fabsf(x);
        if (F(w, 0x33, 1)) x = -x;
        if (F(w, 0x34, 1)) y = fabsf(y);
        if (F(w, 0x30, 1)) y = -y;
        volatile float r = x + y;
        v = u32f(r);
        break;
    }
    case 0x2340000000000002ull: {   /* mul f32 */
        if (F(w, 0x2c, 3) || F(w, 0x2f, 1) || F(w, 0x30, 1) || F(w, 0x35, 1) || F(w, 0x2a, 2))
            return fail(FSM_UNMODELED, pc, w);
        volatile float r = f32(a) * f32(b);
        float rr = r;
        if (F(w, 0x33, 1)) rr = -rr;
        v = u32f(rr);
        break;
    }
    case 0x24c0000000000002ull:
        if (F(w, 0x2a, 4) != 0xf) return fail(FSM_UNMODELED, pc, w);
        v = b;
        break;
    case 0x2500000000000002ull: v = (rpred(wp, lane, (int)F(w, 0x2a, 3)) ^ (int)F(w, 0x2d, 1)) ? a : b; break;
    case 0x25c0000000000002ull: {   /* cvt f32 from an integer */
        int st = (int)F(w, 0x0c, 4);
        if (F(w, 0x0a, 2) != 2 || F(w, 0x2a, 2) || F(w, 0x30, 1) || F(w, 0x34, 1)) return fail(FSM_UNMODELED, pc, w);
        float f;
        switch (st) {
        case 0x0: f = (float)(b & 0xffu); break;
        case 0x8: f = (float)(int8_t)b; break;
        case 0x1: f = (float)(b & 0xffffu); break;
        case 0x9: f = (float)(int16_t)b; break;
        case 0x2: f = (float)b; break;
        case 0xa: f = (float)(int32_t)b; break;
        default: return fail(FSM_UNMODELED, pc, w);
        }
        v = u32f(f);
        break;
    }
    case 0x2580000000000002ull: {   /* cvt integer from f32 */
        float f = f32(b);
        int dt = (int)(F(w, 0x0a, 5) & 0x13u), rm = (int)F(w, 0x2a, 2);   /* envydis tabcvtf2idst: mask 0x4c00 */
        if (F(w, 0x0c, 2) != 2 || F(w, 0x30, 1) || F(w, 0x34, 1) || isnan(f)) return fail(FSM_UNMODELED, pc, w);
        double x = rm == 0 ? nearbyint(f) : rm == 1 ? floor(f) : rm == 2 ? ceil(f) : trunc(f);
        if (dt == 0x12) v = (uint32_t)(int32_t)(x < -2147483648.0 ? -2147483648.0 : x > 2147483647.0 ? 2147483647.0 : x);
        else if (dt == 0x02) v = (uint32_t)(x < 0 ? 0 : x > 4294967295.0 ? 4294967295.0 : x);
        else return fail(FSM_UNMODELED, pc, w);
        break;
    }
    default: return fail(FSM_ILLEGAL, pc, w);
    }
    return wreg(wp, lane, d, v, pc, w);
}

/* shfl: every lane's source read before any lane's result is written */
static int shfl(warp *wp, uint32_t act, u64 w, u64 pc) {
    uint32_t val[32], res[32], ok[32];
    int d = (int)F(w, 0x02, 8), s = (int)F(w, 0x0a, 8), mode = (int)F(w, 0x21, 2);
    for (int l = 0; l < 32; l++)
        if (act >> l & 1 && rreg(wp, l, s, &val[l], pc, w)) return -1;
    for (int l = 0; l < 32; l++) {
        if (!(act >> l & 1)) continue;
        uint32_t bv, cv;
        if (F(w, 0x1f, 1)) bv = (uint32_t)F(w, 0x17, 5);
        else if (rreg(wp, l, (int)F(w, 0x17, 8), &bv, pc, w)) return -1;
        if (F(w, 0x20, 1)) cv = (uint32_t)F(w, 0x25, 13);
        else if (rreg(wp, l, (int)F(w, 0x2a, 8), &cv, pc, w)) return -1;
        uint32_t seg = (cv >> 8) & 0x1f, maxl = ((uint32_t)l & seg) | (cv & 0x1f & ~seg), minl = (uint32_t)l & seg;
        int j, p;
        switch (mode) {
        case 0: j = (int)(minl | (bv & 0x1f & ~seg)); p = j <= (int)maxl; break;
        case 1: j = l - (int)(bv & 0x1f); p = j >= (int)maxl; break;
        case 2: j = l + (int)(bv & 0x1f); p = j <= (int)maxl; break;
        default: j = l ^ (int)(bv & 0x1f); p = j <= (int)maxl; break;
        }
        if (!p) j = l;
        if (j < 0 || j > 31 || !(act >> j & 1)) return fail(FSM_UNMODELED, pc, w);   /* reads an idle lane */
        res[l] = val[j];
        ok[l] = (uint32_t)p;
    }
    for (int l = 0; l < 32; l++) {
        if (!(act >> l & 1)) continue;
        if (wreg(wp, l, d, res[l], pc, w)) return -1;
        wpred(wp, l, (int)F(w, 0x33, 3), (int)ok[l]);
    }
    return 0;
}

/* run one warp until it waits at a barrier, exits, or fails */
static int run_warp(warp *wp) {
    while (!wp->done && !wp->waiting) {
        u64 w, pc = wp->pc;
        if (++g_insns > MAX_WARP_INSNS) return fail(FSM_RUNAWAY, pc, 0);
        fake_sm_hook.cycles++;
        if (fetch(pc, &w)) return fail(FSM_FETCH, pc, 0);
        if (pc % 64u == 0) {   /* a sched word must start every group */
            if ((w & 0xfc00000000000003ull) != 0x0800000000000000ull) return fail(FSM_ILLEGAL, pc, w);
            wp->pc += 8;
            continue;
        }
        R->insns++;
        uint32_t act = 0;
        int pg = (int)F(w, 0x12, 3), pn = (int)F(w, 0x15, 1);
        int nopred = (w & 0x7fc00000001c0003ull) == 0x7cc00000001c0002ull;   /* membar: bits fixed */
        for (int l = 0; l < 32; l++)
            if (wp->live >> l & 1 && (nopred || (rpred(wp, l, pg) ^ pn))) act |= 1u << l;
        wp->pc += 8;
        if ((w & 3) == 0 && F(w, 61, 3) == 0) {   /* control */
            u64 op = w & 0xff80000000000000ull;
            if (op != 0x1200000000000000ull && op != 0x1800000000000000ull) return fail(FSM_UNMODELED, pc, w);
            if (F(w, 2, 5) != 0xf || F(w, 8, 2)) return fail(FSM_UNMODELED, pc, w);   /* cc always; no lim/allwarp */
            if (op == 0x1800000000000000ull) {
                wp->live &= ~act;
                if (!wp->live) wp->done = 1;
                continue;
            }
            if (!act) continue;
            if (act != wp->live) return fail(FSM_DIVERGE, pc, w);
            wp->pc = pc + 8 + (u64)(int64_t)sext(F(w, 0x17, 24), 24);
            continue;
        }
        if ((w & 0xffc000f800000003ull) == 0x8540000000000002ull) {   /* bar sync */
            int imm1 = (int)F(w, 0x2f, 1), imm2 = (int)F(w, 0x2e, 1);
            uint32_t id = 0, cnt = 0;
            if (act != wp->live || F(w, 0x2a, 3) != 7) return fail(FSM_BARRIER, pc, w);
            for (int l = 0; l < 32; l++)
                if (act >> l & 1) {
                    if (imm1) id = (uint32_t)F(w, 0x0a, 8);
                    else if (rreg(wp, l, (int)F(w, 0x0a, 8), &id, pc, w)) return -1;
                    if (imm2) cnt = (uint32_t)F(w, 0x17, 12);
                    else if (rreg(wp, l, (int)F(w, 0x17, 8), &cnt, pc, w)) return -1;
                    break;
                }
            /* barrier 0 for the whole CTA: a count of 0 or of every thread in it */
            /* the die refuses a bar the QMD's BARRIER_COUNT does not cover (MP warp error 0x11) */
            if (id >= L->barriers) return fail(FSM_BARRIER, pc, w);
            if (id || (cnt && cnt != L->block[0] * L->block[1] * L->block[2])) return fail(FSM_UNMODELED, pc, w);
            wp->waiting = 1;
            continue;
        }
        if ((w & 0x7fc0000000000003ull) == 0x7880000000000002ull) {
            if (shfl(wp, act, w, pc)) return -1;
            continue;
        }
        for (int l = 0; l < 32; l++)
            if (act >> l & 1 && lane_op(wp, l, w, pc)) return -1;
    }
    return 0;
}

int fake_sm_run(const fake_sm_launch *l, fake_sm_result *r) {
    memset(r, 0, sizeof *r);
    r->max_reg = -1;
    L = l;
    R = r;
    g_insns = 0;
    memset(g_have, 0, sizeof g_have);
    uint32_t nthr = l->block[0] * l->block[1] * l->block[2], nw = (nthr + 31u) / 32u;
    if (!nthr || nthr > 1024u || !l->grid[0] || !l->grid[1] || !l->grid[2] || l->regs > 255u) return r->err = FSM_UNMODELED;
    warp *ws = calloc(nw, sizeof *ws);
    uint32_t *regs = calloc((size_t)nw * 32u * 256u, 4);
    g_shared = calloc(1, l->shared ? l->shared : 4);
    if (!ws || !regs || !g_shared) { free(ws); free(regs); free(g_shared); return r->err = FSM_UNMODELED; }
    for (g_cta[2] = 0; g_cta[2] < l->grid[2] && !r->err; g_cta[2]++)
        for (g_cta[1] = 0; g_cta[1] < l->grid[1] && !r->err; g_cta[1]++)
            for (g_cta[0] = 0; g_cta[0] < l->grid[0] && !r->err; g_cta[0]++) {
                memset(regs, 0, (size_t)nw * 32u * 256u * 4u);
                memset(g_shared, 0, l->shared ? l->shared : 4);
                for (uint32_t i = 0; i < nw; i++) {
                    memset(&ws[i], 0, sizeof ws[i]);
                    ws[i].reg = regs + (size_t)i * 32u * 256u;
                    for (uint32_t k = 0; k < 32; k++) {
                        uint32_t t = i * 32u + k;
                        if (t >= nthr) continue;
                        ws[i].live |= 1u << k;
                        ws[i].tid[k][0] = t % l->block[0];
                        ws[i].tid[k][1] = (t / l->block[0]) % l->block[1];
                        ws[i].tid[k][2] = t / (l->block[0] * l->block[1]);
                        r->threads++;
                    }
                }
                for (;;) {
                    int done = 1, waiting = 0;
                    for (uint32_t i = 0; i < nw && !r->err; i++) run_warp(&ws[i]);
                    if (r->err) break;
                    for (uint32_t i = 0; i < nw; i++) {
                        done &= ws[i].done;
                        waiting |= ws[i].waiting;
                    }
                    if (done) break;
                    if (!waiting) { fail(FSM_UNMODELED, 0, 0); break; }
                    for (uint32_t i = 0; i < nw; i++) ws[i].waiting = 0;   /* every live warp arrived */
                }
            }
    free(ws);
    free(regs);
    free(g_shared);
    return r->err;
}

const char *fake_sm_why(int err) {
    static const char *const why[] = { "ok", "code not mapped", "illegal word", "register past the count",
                                       "global memory", "shared memory", "constant bank", "divergent branch",
                                       "runaway", "not modeled", "barrier" };
    return err >= 0 && err <= FSM_BARRIER ? why[err] : "?";
}
