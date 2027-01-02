/*
 * kepas_sched.c: `.sched auto`, each instruction's stall from the registers it and the next one use.
 *
 * GK110 leaves fixed-latency results to the code: sched byte 0x20 | S holds the next instruction back
 * S + 1 cycles (0x3f, the old default, is 32: measured on the die). Variable-latency results (loads,
 * shuffles, special registers) are held by the hardware's scoreboard; they only get a minimum here.
 * Latencies are Mesa's for nve4+ (nv50_ir_target_nvc0.cpp, TargetNVC0::getLatency, MIT): 9 cycles for
 * ALU, 15 for an integer multiply, 24 for a load. The model:
 *
 *   t(i+1) = t(i) + S(i) + 1, and a register read or written at i+1 must be ready: t >= t(writer) + lat.
 *   S(i) = max(0, need(i+1) - t(i) - 1), at most 31.
 *
 * A store reads its operands after it issues: a later write to its data, address or guard waits
 * LAT_STORE. On the die attn faulted (GR wedged) until its stores alone were held 32 cycles; its loops rewrite
 * a store's guard 13 cycles after it. Loads take their address at issue: fmath rewrites one a cycle after,
 * bit-exact over 1 M inputs.
 * A branch, exit or bar sync, and the instruction before a label (a branch target), wait for
 * everything: code after them may come from anywhere. No dual issue.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kepas.h"

#define LAT_ALU  9
#define LAT_IMUL 15
#define LAT_MEM  24
#define LAT_STORE 24          /* a store's operands (data, address, guard) are not free before this */
#define NREG     256          /* $r0..$r254 ($r255 reads zero), then $p0..$p6 at NREG + n ($p7 is true) */

typedef struct { int reads[24], nreads, writes[8], nwrites, lat, flush, st; } kuse;

static int word_is(const char *s, const char *w) {
    size_t n = strlen(w);
    return !strncmp(s, w, n) && (s[n] == 0 || s[n] == ' ');
}

static void add(int *v, int *n, int max, int r) {
    if (*n < max) v[(*n)++] = r;
}

/* $rN, $rNd, $rNq, $pN at s: the registers (count), 0 if not a register we track */
static int reg_at(const char *s, int out[4], int *special) {
    *special = 0;
    if (s[0] != '$') return 0;
    if ((s[1] == 'r' || s[1] == 'p') && s[2] >= '0' && s[2] <= '9') {
        int n = (int)strtol(s + 2, 0, 10);
        const char *e = s + 2;
        while (*e >= '0' && *e <= '9') e++;
        if (s[1] == 'p') {
            if (n == 7) return 0;
            out[0] = NREG + n;
            return 1;
        }
        if (n == 255) return 0;
        int w = *e == 'd' ? 2 : *e == 'q' ? 4 : 1;
        for (int i = 0; i < w; i++) out[i] = n + i;
        return w;
    }
    *special = 1;   /* $tidx, $ctaidx, $clocklo, ...: an S2R */
    return 0;
}

/* what one instruction reads and writes, its latency, whether it ends straight-line code */
static void uses(const char *text, kuse *u) {
    memset(u, 0, sizeof *u);
    u->lat = LAT_ALU;
    const char *s = text;
    while (*s == ' ') s++;
    if (s[0] == '(' && !strncmp(s, "(not ", 5)) s += 5;
    if (s[0] == '$' && s[1] == 'p') {   /* the guard */
        int r[4], sp, n = reg_at(s, r, &sp);
        for (int i = 0; i < n; i++) add(u->reads, &u->nreads, 24, r[i]);
        while (*s && *s != ' ') s++;
        while (*s == ' ' || *s == ')') s++;
    }
    int st = word_is(s, "st"), set = word_is(s, "set"), shfl = word_is(s, "shfl");
    u->st = st;
    if (word_is(s, "bra") || word_is(s, "exit") || word_is(s, "bar")) u->flush = 1;
    if (word_is(s, "ld") || shfl) u->lat = LAT_MEM;
    if (word_is(s, "mul") && (strstr(s, " u32 ") || strstr(s, " s32 "))) u->lat = LAT_IMUL;
    int k = 0;          /* register operands seen so far (outside brackets) */
    int depth = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '[') depth++;
        else if (*p == ']') depth--;
        if (*p != '$') {
            /* shfl's predicate out is its first operand even as the literal 0x1 ($p7) */
            if (shfl && k == 0 && p[0] == '0' && p[1] == 'x' && p > s && p[-1] == ' ') k = 1;
            continue;
        }
        int r[4], sp, n = reg_at(p, r, &sp);
        if (sp) { u->lat = LAT_MEM; continue; }
        int pred = n == 1 && r[0] >= NREG;
        int dst = 0;
        if (!st && depth == 0) {
            if (set) dst = pred && k < 2;                  /* set PDST [PDST2] cond type a b [op [not] p] */
            else if (shfl) dst = k == 0 ? pred : k == 1;   /* shfl mode type PDST DST SRC ... */
            else dst = k == 0;
        }
        if (depth == 0) k++;
        if (!n) continue;
        for (int i = 0; i < n; i++) {
            if (dst) add(u->writes, &u->nwrites, 8, r[i]);
            else add(u->reads, &u->nreads, 24, r[i]);
        }
    }
}

int kep_autosched(char *const *text, const int *target, int n, int *sched, char *err, int errlen) {
    int ready[NREG + 8], busy[NREG + 8];
    kuse *u = calloc((size_t)(n ? n : 1), sizeof *u);
    if (!u) { snprintf(err, (size_t)errlen, "out of memory"); return -1; }
    for (int i = 0; i < n; i++) uses(text[i], &u[i]);
    for (int r = 0; r < NREG + 8; r++) ready[r] = busy[r] = 0;
    int t = 0;
    for (int i = 0; i < n; i++) {
        for (int w = 0; w < u[i].nwrites; w++) ready[u[i].writes[w]] = t + u[i].lat;
        if (u[i].st)   /* a store takes its operands after it issues */
            for (int k = 0; k < u[i].nreads; k++) if (busy[u[i].reads[k]] < t + LAT_STORE) busy[u[i].reads[k]] = t + LAT_STORE;
        int need = 0;
        if (u[i].flush || i + 1 == n || target[i + 1]) {
            for (int r = 0; r < NREG + 8; r++) {
                if (ready[r] > need) need = ready[r];
                if (busy[r] > need) need = busy[r];
            }
        } else {
            for (int k = 0; k < u[i + 1].nreads; k++) if (ready[u[i + 1].reads[k]] > need) need = ready[u[i + 1].reads[k]];
            for (int k = 0; k < u[i + 1].nwrites; k++) if (ready[u[i + 1].writes[k]] > need) need = ready[u[i + 1].writes[k]];
            for (int k = 0; k < u[i + 1].nwrites; k++) if (busy[u[i + 1].writes[k]] > need) need = busy[u[i + 1].writes[k]];
        }
        int s = need - t - 1;
        if (s < 0) s = 0;
        if (s > 31) s = 31;
        if (sched[i] < 0) sched[i] = 0x20 | s;
        t += (sched[i] & 0x1f) + 1;
    }
    free(u);
    return 0;
}
