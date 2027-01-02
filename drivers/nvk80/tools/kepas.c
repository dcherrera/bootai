/*
 * kepas: the assembler. Lines, labels, directives, the sched words, the NVKB image.
 *
 *   kepas [-r] [-o OUT.h] [-w WORDS] [-l LISTING] FILE.kas
 *     -o  the NVKB image as a C array (nvkb_<kernel name>), for the driver to compile in
 *     -w  the code words as envyas -w prints them ("0x%08x," per line, low word first)
 *     -l  the source in plain envytools syntax (sched lines written out, names resolved), so envyas
 *         can assemble the same kernel for a byte-for-byte check
 *     -r  raw: each line is one word, as envyas reads it (no directives, no sched insertion)
 *
 * Layout (not raw): every 64-byte group is a sched word and up to 7 instructions; instruction k is at
 * byte 64 * (k / 7) + 8 + 8 * (k % 7). Sched byte i of a group belongs to its instruction i: the
 * instruction's own {BYTE}, else the .sched default (0x3f: 0x20 | 31, the longest stall; the Phase 4
 * fixture's). Slots past the last instruction get the default too.
 */
#define _POSIX_C_SOURCE 200809L   /* strdup, strtok_r under -std=c11 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kepas.h"
#include "../nvkb.h"

#define MAXLINES  4096
#define MAXLABELS 256
#define MAXPARAMS ((int)NVKB_MAX_PARAMS)
#define MAXCONSTS 64

typedef struct { char name[48]; u64 addr; } klabel;
typedef struct { char name[48]; uint32_t kind, cb0, value; } kparam;   /* value: consts only */
typedef struct { char *text; int line, sched, insn; } kinsn;           /* sched < 0: default */

typedef struct {
    klabel  lab[MAXLABELS];
    int     nlab;
    kparam  par[MAXPARAMS], con[MAXCONSTS];
    int     npar, ncon;
    uint32_t cb0_end;
} kctx;

static int lookup(void *cx, const char *name, int is_label, u64 *v) {
    kctx *c = cx;
    if (is_label) {
        for (int i = 0; i < c->nlab; i++)
            if (!strcmp(c->lab[i].name, name)) { *v = c->lab[i].addr; return 0; }
        return -1;
    }
    for (int i = 0; i < c->npar; i++)
        if (!strcmp(c->par[i].name, name)) { *v = c->par[i].cb0; return 0; }
    for (int i = 0; i < c->ncon; i++)
        if (!strcmp(c->con[i].name, name)) { *v = c->con[i].cb0; return 0; }
    return -1;
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static int isid(int ch) { return ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'); }

static uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

/* .param KIND NAME / .const KIND NAME VALUE */
static int param(kctx *c, char *args, int is_const, char *err, int errlen) {
    char kind[8], name[48], val[32];
    int n = sscanf(args, "%7s %47s %31s", kind, name, val);
    uint32_t k = !strcmp(kind, "u32") ? NVKB_KIND_U32 : !strcmp(kind, "f32") ? NVKB_KIND_F32
               : !strcmp(kind, "u64") ? NVKB_KIND_U64 : 0;
    u64 dummy;
    if (n < 2 || !k || (is_const && (n != 3 || k == NVKB_KIND_U64)) || (!is_const && n != 2)) {
        snprintf(err, (size_t)errlen, "bad .%s", is_const ? "const" : "param");
        return -1;
    }
    if (lookup(c, name, 0, &dummy) == 0) { snprintf(err, (size_t)errlen, "%s defined twice", name); return -1; }
    if ((is_const ? c->ncon >= MAXCONSTS : c->npar >= MAXPARAMS)) { snprintf(err, (size_t)errlen, "too many"); return -1; }
    if (!is_const && c->ncon) { snprintf(err, (size_t)errlen, ".param after .const"); return -1; }
    kparam *p = is_const ? &c->con[c->ncon++] : &c->par[c->npar++];
    memset(p, 0, sizeof *p);
    strcpy(p->name, name);
    p->kind = k;
    c->cb0_end = align_up(c->cb0_end, k == NVKB_KIND_U64 ? 8 : 4);
    p->cb0 = c->cb0_end;
    c->cb0_end += k == NVKB_KIND_U64 ? 8 : 4;
    if (is_const) {
        if (k == NVKB_KIND_F32) {
            float f = strtof(val, 0);
            memcpy(&p->value, &f, 4);
        } else {
            p->value = (uint32_t)strtoul(val, 0, 0);
        }
    }
    return 0;
}

static void put32(uint8_t *b, uint32_t off, uint32_t v) {
    b[off] = (uint8_t)v; b[off + 1] = (uint8_t)(v >> 8); b[off + 2] = (uint8_t)(v >> 16); b[off + 3] = (uint8_t)(v >> 24);
}

static int build_blob(kep_out *o, kctx *c) {
    uint32_t code_off = NVKB_HDR_BYTES, code_bytes = (uint32_t)o->nwords * 8u;
    uint32_t param_off = code_off + code_bytes, const_off = param_off + (uint32_t)c->npar * NVKB_PARAM_BYTES;
    uint32_t const_bytes = (uint32_t)c->ncon * 4u, name_off = const_off + const_bytes, names = (uint32_t)strlen(o->name) + 1;
    for (int i = 0; i < c->npar; i++) names += (uint32_t)strlen(c->par[i].name) + 1;
    uint32_t size = align_up(name_off + names, 8);
    uint8_t *b = calloc(1, size);
    if (!b) return -1;
    put32(b, NVKB_H_MAGIC * 4, NVKB_MAGIC);
    put32(b, NVKB_H_VERSION * 4, NVKB_VERSION | (NVKB_ISA_GK110 << 16));
    put32(b, NVKB_H_SIZE * 4, size);
    put32(b, NVKB_H_CODE_OFF * 4, code_off);
    put32(b, NVKB_H_CODE_BYTES * 4, code_bytes);
    put32(b, NVKB_H_REGS * 4, (uint32_t)o->regs);
    put32(b, NVKB_H_SHARED * 4, o->shared);
    put32(b, NVKB_H_LOCAL * 4, o->local);
    put32(b, NVKB_H_BLOCK_X * 4, (uint32_t)o->block[0]);
    put32(b, NVKB_H_BLOCK_Y * 4, (uint32_t)o->block[1]);
    put32(b, NVKB_H_BLOCK_Z * 4, (uint32_t)o->block[2]);
    put32(b, NVKB_H_PARAM_OFF * 4, param_off);
    put32(b, NVKB_H_NPARAMS * 4, (uint32_t)c->npar);
    put32(b, NVKB_H_CONST_OFF * 4, const_off);
    put32(b, NVKB_H_CONST_BYTES * 4, const_bytes);
    put32(b, NVKB_H_CONST_CB0 * 4, c->ncon ? c->con[0].cb0 : align_up(c->cb0_end, 4));
    put32(b, NVKB_H_CB0_BYTES * 4, align_up(c->cb0_end ? c->cb0_end : 4, 16));
    put32(b, NVKB_H_NAME_OFF * 4, name_off);
    put32(b, NVKB_H_BARRIERS * 4, (uint32_t)o->barriers);
    for (int i = 0; i < o->nwords; i++) {
        put32(b, code_off + (uint32_t)i * 8u, (uint32_t)o->words[i]);
        put32(b, code_off + (uint32_t)i * 8u + 4u, (uint32_t)(o->words[i] >> 32));
    }
    uint32_t np = name_off + (uint32_t)strlen(o->name) + 1;
    memcpy(b + name_off, o->name, strlen(o->name));
    for (int i = 0; i < c->npar; i++) {
        uint32_t e = param_off + (uint32_t)i * NVKB_PARAM_BYTES;
        put32(b, e + NVKB_P_KIND * 4, c->par[i].kind);
        put32(b, e + NVKB_P_CB0 * 4, c->par[i].cb0);
        put32(b, e + NVKB_P_NAME * 4, np);
        memcpy(b + np, c->par[i].name, strlen(c->par[i].name));
        np += (uint32_t)strlen(c->par[i].name) + 1;
    }
    for (int i = 0; i < c->ncon; i++) put32(b, const_off + (uint32_t)i * 4u, c->con[i].value);
    /* constants must be contiguous in cb0 for the one copy the loader makes */
    for (int i = 1; i < c->ncon; i++)
        if (c->con[i].cb0 != c->con[0].cb0 + 4u * (uint32_t)i) { free(b); return -1; }
    put32(b, NVKB_H_CHECKSUM * 4, nvkb_fnv1a(b, size));
    o->blob = b;
    o->blob_bytes = size;
    return 0;
}

/* append to the listing, growing it */
static int lput(kep_out *o, size_t *cap, size_t *len, const char *s) {
    size_t n = strlen(s);
    if (*len + n + 2 > *cap) {
        size_t nc = (*cap + n + 2) * 2;
        char *p = realloc(o->listing, nc);
        if (!p) return -1;
        o->listing = p;
        *cap = nc;
    }
    memcpy(o->listing + *len, s, n);
    *len += n;
    o->listing[(*len)++] = '\n';
    o->listing[*len] = 0;
    return 0;
}

/* the instruction with cN[name] written as cN[0xOFF] (envyas knows no parameter names) */
static void resolve_names(kctx *c, const char *in, char *out, size_t cap) {
    size_t w = 0;
    for (const char *s = in; *s && w + 16 < cap;) {
        if (s[0] == 'c' && s[1] >= '0' && s[1] <= '9' && (s == in || !isid((unsigned char)s[-1]))) {
            const char *br = strchr(s, '[');
            const char *end = br ? strchr(br, ']') : 0;
            if (br && end && br - s <= 3 && ((br[1] >= 'a' && br[1] <= 'z') || br[1] == '_')) {
                char name[48];
                size_t nl = 0;
                const char *q = br + 1;
                while (q < end && *q != '+' && nl < sizeof name - 1) name[nl++] = *q++;
                name[nl] = 0;
                u64 v;
                long long add = 0;
                if (q < end) add = strtoll(q + (*q == '+'), 0, 0);
                if (lookup(c, name, 0, &v) == 0) {
                    w += (size_t)snprintf(out + w, cap - w, "%.*s0x%llx]", (int)(br - s + 1), s,
                                          (unsigned long long)((long long)v + add));
                    s = end + 1;
                    continue;
                }
            }
        }
        out[w++] = *s++;
    }
    out[w] = 0;
}

int kep_assemble(const char *src, int raw, kep_out *o, char *err, int errlen) {
    static kinsn ins[MAXLINES];
    kctx *c = calloc(1, sizeof *c);
    char *buf = strdup(src), *next, e2[160];
    int n = 0, lineno = 0, defsched = 0x3f, autos = 0, rc = -1;
    size_t lcap = 0, llen = 0;
    memset(o, 0, sizeof *o);
    o->block[0] = o->block[1] = o->block[2] = 1;
    strcpy(o->name, "kernel");
    if (!c || !buf) goto out;
    for (char *l = buf; l; l = next) {
        next = strchr(l, '\n');
        if (next) *next++ = 0;
        lineno++;
        char *cm = strstr(l, "//");
        if (cm) *cm = 0;
        l = trim(l);
        if (!*l) continue;
        /* label: an identifier and a colon */
        char *p = l;
        while (isid((unsigned char)*p)) p++;
        if (p > l && *p == ':') {
            if (c->nlab == MAXLABELS) { snprintf(err, (size_t)errlen, "line %d: too many labels", lineno); goto out; }
            *p = 0;
            snprintf(c->lab[c->nlab].name, sizeof c->lab[0].name, "%s", l);
            c->lab[c->nlab++].addr = raw ? (u64)n * 8u : 64u * (u64)(n / 7) + 8u + 8u * (u64)(n % 7);
            l = trim(p + 1);
            if (!*l) continue;
        }
        if (l[0] == '.') {
            if (raw) { snprintf(err, (size_t)errlen, "line %d: no directives in raw mode", lineno); goto out; }
            char d[16];
            int used = 0;
            if (sscanf(l, "%15s%n", d, &used) != 1) continue;
            char *a = trim(l + used);
            int x, y, z, k;
            if (!strcmp(d, ".kernel")) snprintf(o->name, sizeof o->name, "%s", a);
            else if (!strcmp(d, ".block") && (k = sscanf(a, "%d %d %d", &x, &y, &z)) >= 1) {
                o->block[0] = x;
                o->block[1] = k > 1 ? y : 1;
                o->block[2] = k > 2 ? z : 1;
            } else if (!strcmp(d, ".regs")) o->regs = atoi(a);
            else if (!strcmp(d, ".shared")) o->shared = (uint32_t)strtoul(a, 0, 0);
            else if (!strcmp(d, ".local")) o->local = (uint32_t)strtoul(a, 0, 0);
            else if (!strcmp(d, ".sched") && !strcmp(a, "auto")) autos = 1;
            else if (!strcmp(d, ".sched")) defsched = (int)strtol(a, 0, 0);
            else if (!strcmp(d, ".param") || !strcmp(d, ".const")) {
                if (param(c, a, d[1] == 'c', e2, sizeof e2)) {
                    snprintf(err, (size_t)errlen, "line %d: %s", lineno, e2);
                    goto out;
                }
            } else { snprintf(err, (size_t)errlen, "line %d: unknown directive %s", lineno, d); goto out; }
            continue;
        }
        if (n == MAXLINES) { snprintf(err, (size_t)errlen, "line %d: too many instructions", lineno); goto out; }
        ins[n].sched = -1;
        char *br = strrchr(l, '{');
        if (!raw && br && strchr(br, '}') && !strchr(br, '[')) {
            ins[n].sched = (int)strtol(br + 1, 0, 0);
            *br = 0;
            l = trim(l);
        }
        ins[n].text = l;
        ins[n].line = lineno;
        n++;
    }
    int ngroups = raw ? 0 : (n + 6) / 7;
    o->nwords = raw ? n : n + ngroups;
    o->words = calloc((size_t)(o->nwords ? o->nwords : 1), sizeof(u64));
    if (!o->words) goto out;
    int maxreg = -1;
    for (int i = 0; i < n; i++) {
        u64 pc = raw ? (u64)i * 8u : 64u * (u64)(i / 7) + 8u + 8u * (u64)(i % 7), w;
        int hi;
        if (kep_encode(ins[i].text, pc, lookup, c, &w, &hi, e2, sizeof e2)) {
            snprintf(err, (size_t)errlen, "line %d: %s: %s", ins[i].line, e2, ins[i].text);
            goto out;
        }
        if (hi > maxreg) maxreg = hi;
        if ((w & 0xffc000f800000003ull) == 0x8540000000000002ull) {   /* bar sync: the QMD must allocate its id */
            int id = (w >> 47 & 1) ? (int)((w >> 10) & 0xff) + 1 : (int)NVKB_MAX_BARRIERS;   /* id in a register: all */
            if (id > o->barriers) o->barriers = id;
        }
        o->words[raw ? i : (int)(pc / 8u)] = w;
    }
    if (!raw && autos) {   /* kepas_sched.c: stalls from the registers; labels are branch targets */
        static char *tx[MAXLINES];
        static int tg[MAXLINES], sc[MAXLINES];
        for (int i = 0; i < n; i++) {
            u64 pc = 64u * (u64)(i / 7) + 8u + 8u * (u64)(i % 7);
            tx[i] = ins[i].text;
            sc[i] = ins[i].sched;
            tg[i] = 0;
            for (int k = 0; k < c->nlab; k++) tg[i] |= c->lab[k].addr == pc;
        }
        if (kep_autosched(tx, tg, n, sc, e2, sizeof e2)) { snprintf(err, (size_t)errlen, "%s", e2); goto out; }
        for (int i = 0; i < n; i++) ins[i].sched = sc[i];
    }
    if (!raw) {
        for (int g = 0; g < ngroups; g++) {
            u64 s = 0x0800000000000000ull;
            char line[96];
            int off = snprintf(line, sizeof line, "sched");
            for (int i = 0; i < 7; i++) {
                int k = g * 7 + i, b = (k < n && ins[k].sched >= 0) ? ins[k].sched : defsched;
                if (b < 0 || b > 0xff) { snprintf(err, (size_t)errlen, "line %d: sched byte", ins[k].line); goto out; }
                s |= (u64)b << (2 + 8 * i);
                off += snprintf(line + off, sizeof line - (size_t)off, " 0x%x", b);
            }
            o->words[g * 8] = s;
            if (lput(o, &lcap, &llen, line)) goto out;
            for (int i = g * 7; i < n && i < g * 7 + 7; i++) {
                char res[320];
                for (int k = 0; k < c->nlab; k++)
                    if (c->lab[k].addr == 64u * (u64)(i / 7) + 8u + 8u * (u64)(i % 7)) {
                        snprintf(res, sizeof res, "%s:", c->lab[k].name);
                        if (lput(o, &lcap, &llen, res)) goto out;
                    }
                resolve_names(c, ins[i].text, res, sizeof res);
                if (lput(o, &lcap, &llen, res)) goto out;
            }
        }
        int used = maxreg + 1;
        if (o->regs == 0) o->regs = used < 8 ? 8 : (int)align_up((uint32_t)used, 8);
        if (o->regs < used || o->regs > (int)NVKB_MAX_REGS) {
            snprintf(err, (size_t)errlen, ".regs %d: the code uses %d", o->regs, used);
            goto out;
        }
        if (build_blob(o, c)) { snprintf(err, (size_t)errlen, "out of memory or constants apart"); goto out; }
    }
    rc = 0;
out:
    free(buf);
    free(c);
    if (rc) kep_free(o);
    return rc;
}

void kep_free(kep_out *o) {
    free(o->words);
    free(o->blob);
    free(o->listing);
    o->words = 0;
    o->blob = 0;
    o->listing = 0;
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = n >= 0 ? malloc((size_t)n + 1) : 0;
    if (s && fread(s, 1, (size_t)n, f) != (size_t)n) { free(s); s = 0; }
    if (s) s[n] = 0;
    fclose(f);
    return s;
}

typedef struct { char *s; size_t len, cap; int count; } kbuf;

static int bput(kbuf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t nc = (b->cap + n + 1) * 2;
        char *p = realloc(b->s, nc);
        if (!p) return -1;
        b->s = p;
        b->cap = nc;
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
    return 0;
}

/* one file into b; tag >= 0: an included file, its '%' written as _tag */
static int expand(kbuf *b, const char *path, int tag, int depth, char *err, int errlen) {
    char *src = slurp(path), *next;
    if (!src) { snprintf(err, (size_t)errlen, "cannot read %s", path); return -1; }
    int rc = 0;
    for (char *l = src; l && !rc; l = next) {
        next = strchr(l, '\n');
        if (next) *next++ = 0;
        char *t = trim(l);
        if (!strncmp(t, ".include", 8) && (t[8] == ' ' || t[8] == '\t')) {
            char inc[512], *name = trim(t + 9);
            const char *slash = strrchr(path, '/');
            int dl = slash ? (int)(slash - path + 1) : 0;
            if (depth >= 4) { snprintf(err, (size_t)errlen, "%s: includes nested too deep", path); rc = -1; break; }
            if (snprintf(inc, sizeof inc, "%.*s%s", dl, path, name) >= (int)sizeof inc) {
                snprintf(err, (size_t)errlen, "%s: include path too long", path);
                rc = -1;
                break;
            }
            rc = expand(b, inc, b->count++, depth + 1, err, errlen);
            continue;
        }
        for (char *p = l; *p && !rc; p++) {
            if (*p == '%' && tag >= 0) {
                char n[16];
                int k = snprintf(n, sizeof n, "_%d", tag);
                rc = bput(b, n, (size_t)k);
            } else {
                rc = bput(b, p, 1);
            }
        }
        if (!rc) rc = bput(b, "\n", 1);
    }
    free(src);
    return rc;
}

char *kep_expand(const char *path, char *err, int errlen) {
    kbuf b = { 0, 0, 0, 0 };
    if (expand(&b, path, -1, 0, err, errlen) || !b.s) { free(b.s); return 0; }
    return b.s;
}

#ifndef KEPAS_NO_MAIN

int main(int argc, char **argv) {
    const char *out = 0, *words = 0, *list = 0, *in = 0;
    int raw = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-r")) raw = 1;
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) words = argv[++i];
        else if (!strcmp(argv[i], "-l") && i + 1 < argc) list = argv[++i];
        else in = argv[i];
    }
    if (!in || (raw && (out || list))) {
        fprintf(stderr, "usage: kepas [-r] [-o OUT.h] [-w WORDS] [-l LISTING] FILE.kas\n");
        return 2;
    }
    char err[256], *src = raw ? slurp(in) : kep_expand(in, err, sizeof err);
    kep_out o;
    if (!src) { fprintf(stderr, "kepas: %s: %s\n", in, raw ? "cannot read it" : err); return 1; }
    if (kep_assemble(src, raw, &o, err, sizeof err)) { fprintf(stderr, "kepas: %s: %s\n", in, err); free(src); return 1; }
    free(src);
    if (words) {
        FILE *f = fopen(words, "w");
        if (!f) return 1;
        for (int i = 0; i < o.nwords; i++) fprintf(f, "0x%08x,\n0x%08x,\n", (unsigned)o.words[i], (unsigned)(o.words[i] >> 32));
        fclose(f);
    }
    if (list) {
        FILE *f = fopen(list, "w");
        if (!f) return 1;
        fputs(o.listing ? o.listing : "", f);
        fclose(f);
    }
    if (out) {
        FILE *f = fopen(out, "w");
        if (!f) return 1;
        fprintf(f, "/* generated by kepas from %s: do not edit */\n", in);
        fprintf(f, "static const unsigned char nvkb_%s[%u] __attribute__((aligned(8))) = {", o.name, o.blob_bytes);
        for (uint32_t i = 0; i < o.blob_bytes; i++) fprintf(f, "%s0x%02x,", i % 16 ? " " : "\n    ", o.blob[i]);
        fprintf(f, "\n};\n");
        fclose(f);
    }
    kep_free(&o);
    return 0;
}
#endif
