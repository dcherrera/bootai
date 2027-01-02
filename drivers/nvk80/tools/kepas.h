/*
 * kepas: an assembler for GK110-class Kepler compute kernels (the K80's GK210 dies), in envytools'
 * GK110 assembly syntax, writing nvk80's own kernel binary format (../nvkb.h). The instruction
 * forms are transcribed from envytools envydis/gk110.c (MIT); see kepas_isa.c for the notice.
 */
#ifndef KEPAS_H
#define KEPAS_H

#include <stdint.h>

typedef unsigned long long u64;

/* Name lookup for an operand: a label (#name, as a byte address) or a parameter / constant (c0[name]).
 * Returns 0 and sets *v when known. */
typedef int (*kep_lookup_fn)(void *cx, const char *name, int is_label, u64 *v);

/* Encode one instruction (envytools syntax, predicate prefix allowed, no label, no comment) placed at
 * byte address pc. 0 = ok; else err holds why. *regs_hi gets the highest GPR index the instruction
 * names (-1 = none), counting a d/q pair's upper registers. */
int kep_encode(const char *line, u64 pc, kep_lookup_fn look, void *cx, u64 *out, int *regs_hi,
               char *err, int errlen);

/* Whole sources. raw = every line is one 64-bit word in order (sched lines included), as envyas reads
 * it; else kepas inserts a sched word before every 7 instructions and the directives below apply.
 *   .kernel NAME | .block X [Y [Z]] | .regs N | .shared BYTES | .local BYTES
 *   .param u32|f32|u64 NAME | .const u32|f32 NAME VALUE | .sched BYTE (default stall byte)
 *   .sched auto (each stall from the registers used: kepas_sched.c)
 *   instruction [{BYTE}]   (this instruction's own sched byte)
 * Comments: // to the end of the line. */
typedef struct {
    u64     *words;          /* code */
    int      nwords;
    uint8_t *blob;           /* the NVKB image (not in raw mode) */
    uint32_t blob_bytes;
    char    *listing;        /* envytools syntax with the sched words written out (not in raw mode) */
    char     name[64];
    int      regs, block[3], barriers;
    uint32_t shared, local;
} kep_out;

int  kep_assemble(const char *src, int raw, kep_out *o, char *err, int errlen);

/* The source of file path with every `.include FILE` line replaced by that file (a path relative to
 * the including file; nested up to 4 deep). In an included file a '%' stands for "_N", N counting the
 * includes, so a block included twice has its own labels (loop%: ... bra #loop%). malloc'd; 0 = error. */
char *kep_expand(const char *path, char *err, int errlen);
void kep_free(kep_out *o);

/* .sched auto: sched[i] < 0 gets 0x20 | the stall instruction i needs before i + 1 (target[i]: a label is at
 * instruction i); sched[i] >= 0 is kept. 0 ok */
int kep_autosched(char *const *text, const int *target, int n, int *sched, char *err, int errlen);

/* test hook: the forms table, so a test can flip one bit of one form and see the corpus fail */
u64 *kep_form_bits(int i);
int  kep_nforms(void);

#endif
