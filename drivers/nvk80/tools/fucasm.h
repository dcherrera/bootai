/*
 * fucasm: an assembler for the falcon v3 microcontroller (the FECS/GPCCS context-switch
 * falcons of Kepler GPUs). The instruction tables and the matching rules follow envytools'
 * envydis/falcon.c and envyas (MIT); see fucasm_isa.c for the notice.
 */
#ifndef FUCASM_H
#define FUCASM_H

#include <stdint.h>

typedef unsigned long long u64;

/* Expressions (easm's model): registers, memory operands, labels and arithmetic. */
enum {
	E_NUM, E_LABEL, E_REG, E_MEM, E_VEC,
	E_LOR, E_LAND, E_OR, E_XOR, E_AND, E_SHL, E_SHR,
	E_ADD, E_SUB, E_MUL, E_DIV, E_MOD, E_NEG, E_NOT, E_LNOT
};

struct expr {
	int t;
	u64 num;
	char *str;              /* label or register name (no # or $), memory space ("D", "I") */
	struct expr *e1, *e2;
};

/* One instruction, flattened the way envyas flattens it: names and expressions in order. */
struct atom {
	int isname;
	char *name;
	struct expr *e;
};

struct rbf;

struct reloc {
	const struct rbf *bf;
	struct expr *e;
};

struct match {
	u64 a, m;               /* encoded bits and which bits are fixed */
	int oplen;              /* bytes */
	int lpos;               /* atoms consumed */
	int nrel;
	struct reloc rel[8];
};

struct mlist {
	struct match *v;
	int n, cap;
};

/* fucasm_isa.c */
int fuc_isimm(const struct expr *e);
struct mlist fuc_match(struct atom *atoms, int natoms);   /* full matches, preferred first */
typedef u64 (*fuc_calc_fn)(struct expr *e, void *ctx);
int fuc_resolve(struct match *m, u64 pos, fuc_calc_fn calc, void *ctx);  /* 1 = relocations fit */

void *fuc_alloc(unsigned long n);
void fuc_die(const char *fmt, ...);

#endif
