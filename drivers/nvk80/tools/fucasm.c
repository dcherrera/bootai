/*
 * fucasm: assemble falcon v3 source (nouveau's gr/fuc dialect, after the C preprocessor)
 * into C arrays of 32-bit words, one array per .section, in the layout nouveau's
 * *.fuc3.h files use.
 *
 *   cc -E -P -CC -x c hubgk110.fuc3 | fucasm -o hubgk110.fuc3.h
 *
 * The syntax and layout rules follow envytools' easm/envyas (MIT; notice in fucasm_isa.c).
 * One extension: a block comment that spans a newline ends the statement. nouveau's macros
 * put several instructions in one macro, separated by such comments; with -CC the
 * preprocessor keeps them, so each instruction lands on its own statement.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fucasm.h"

static int g_line;

void fuc_die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "fucasm: line %d: ", g_line);
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

void *fuc_alloc(unsigned long n)
{
	void *p = calloc(1, n);
	if (!p)
		fuc_die("out of memory");
	return p;
}

static char *dupn(const char *s, unsigned long n)
{
	char *d = fuc_alloc(n + 1);
	memcpy(d, s, n);
	return d;
}

/* --- lexer (easm_lex.l) --- */

enum { T_EOF, T_NL, T_WORD, T_WORDC, T_WORDLB, T_DOT, T_DOL, T_HASH, T_NUM, T_UMINUS,
       T_SHL, T_SHR, T_LOR, T_LAND, T_SYM };

struct tok { int t; int c; char *s; u64 num; int line; };

static struct tok *g_tok;
static int g_ntok, g_pos;

static void push(int t, int c, char *s, u64 num, int line)
{
	static int cap;
	if (g_ntok == cap) {
		cap = cap ? cap * 2 : 4096;
		g_tok = realloc(g_tok, sizeof *g_tok * (unsigned long)cap);
		if (!g_tok)
			fuc_die("out of memory");
	}
	g_tok[g_ntok++] = (struct tok){ t, c, s, num, line };
}

static int isid(int c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
static int isidstart(int c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

static void lex(const char *p)
{
	int line = 1, ws = 0;
	while (*p) {
		g_line = line;
		if (*p == ' ' || *p == '\t' || *p == '\r') { ws = 1; p++; continue; }
		if (*p == '\n') { push(T_NL, 0, 0, 0, line++); ws = 1; p++; continue; }
		if (p[0] == '/' && p[1] == '/') {
			while (*p && *p != '\n')
				p++;
			continue;
		}
		if (p[0] == '/' && p[1] == '*') {
			const char *e = strstr(p + 2, "*/");
			if (!e)
				fuc_die("unterminated comment");
			int nl = 0;
			for (; p < e; p++)
				if (*p == '\n')
					nl = 1, line++;
			p = e + 2;
			if (nl)
				push(T_NL, 0, 0, 0, line);
			ws = 1;
			continue;
		}
		const char *s = p;
		if (isidstart(*p)) {
			while (isid(*p))
				p++;
			if (*p == ':') { push(T_WORDC, 0, dupn(s, (unsigned long)(p - s)), 0, line); p++; ws = 1; continue; }
			if (*p == '[') { push(T_WORDLB, 0, dupn(s, (unsigned long)(p - s)), 0, line); p++; ws = 1; continue; }
			if (*s < 'a' || *s > 'z')
				fuc_die("bad word '%.*s'", (int)(p - s), s);
			push(T_WORD, 0, dupn(s, (unsigned long)(p - s)), 0, line);
			ws = 0;
			continue;
		}
		if ((*p == '.' || *p == '$' || *p == '#') && isidstart(p[1])) {
			int t = *p == '.' ? T_DOT : *p == '$' ? T_DOL : T_HASH;
			p++;
			s = p;
			while (isid(*p))
				p++;
			push(t, 0, dupn(s, (unsigned long)(p - s)), 0, line);
			ws = 0;
			continue;
		}
		if (*p >= '0' && *p <= '9') {
			u64 v = 0;
			if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
				p += 2;
				if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')))
					fuc_die("bad hex number");
				v = strtoull(p, (char **)&p, 16);
			} else if (*p == '0') {
				p++;
				while (*p >= '0' && *p <= '7')
					v = v * 8 + (u64)(*p++ - '0');
			} else {
				while (*p >= '0' && *p <= '9')
					v = v * 10 + (u64)(*p++ - '0');
			}
			push(T_NUM, 0, 0, v, line);
			ws = 0;
			continue;
		}
		if (p[0] == '<' && p[1] == '<') { push(T_SHL, 0, 0, 0, line); p += 2; ws = 0; continue; }
		if (p[0] == '>' && p[1] == '>') { push(T_SHR, 0, 0, 0, line); p += 2; ws = 0; continue; }
		if (p[0] == '|' && p[1] == '|') { push(T_LOR, 0, 0, 0, line); p += 2; ws = 0; continue; }
		if (p[0] == '&' && p[1] == '&') { push(T_LAND, 0, 0, 0, line); p += 2; ws = 0; continue; }
		if (*p == '-') {
			if (p[1] == '-' || p[1] == '=')
				fuc_die("unsupported operator '-%c'", p[1]);
			if (p[1] == ' ' || p[1] == '\t') {
				if (!ws)
					fuc_die("'-' needs spaces on both sides or none");
				push(T_SYM, '-', 0, 0, line);
			} else {
				push(ws ? T_UMINUS : T_SYM, '-', 0, 0, line);
			}
			p++;
			ws = 0;
			continue;
		}
		if (strchr("[({", *p)) { push(T_SYM, *p, 0, 0, line); p++; ws = 1; continue; }
		if (strchr("*/%+&|^~!)}]:;#", *p)) { push(T_SYM, *p, 0, 0, line); p++; ws = 0; continue; }
		fuc_die("bad character '%c'", *p);
	}
	push(T_EOF, 0, 0, 0, line);
}

static struct tok *peek(void) { return &g_tok[g_pos]; }
static int is(int c) { return g_tok[g_pos].t == T_SYM && g_tok[g_pos].c == c; }
static void expect(int c)
{
	if (!is(c))
		fuc_die("expected '%c'", c);
	g_pos++;
}

/* --- expressions (easm_parse.y), constant-folded like easm_xfrm.c --- */

static struct expr *mk(int t, struct expr *a, struct expr *b)
{
	struct expr *e = fuc_alloc(sizeof *e);
	e->t = t;
	e->e1 = a;
	e->e2 = b;
	return e;
}

static struct expr *fold(struct expr *e)
{
	if (e->t < E_LOR || !e->e1 || e->e1->t != E_NUM || (e->e2 && e->e2->t != E_NUM))
		return e;
	u64 a = e->e1->num, b = e->e2 ? e->e2->num : 0, v = 0;
	switch (e->t) {
	case E_LOR: v = a || b; break;
	case E_LAND: v = a && b; break;
	case E_OR: v = a | b; break;
	case E_XOR: v = a ^ b; break;
	case E_AND: v = a & b; break;
	case E_SHL: v = a << b; break;
	case E_SHR: v = a >> b; break;
	case E_ADD: v = a + b; break;
	case E_SUB: v = a - b; break;
	case E_MUL: v = a * b; break;
	case E_DIV: if (!b) fuc_die("division by 0"); v = a / b; break;
	case E_MOD: if (!b) fuc_die("division by 0"); v = a % b; break;
	case E_NEG: v = -a; break;
	case E_NOT: v = ~a; break;
	case E_LNOT: v = !a; break;
	}
	e->t = E_NUM;
	e->num = v;
	e->e1 = e->e2 = 0;
	return e;
}

static struct expr *expr_full(void);

static struct expr *aexpr(void)
{
	struct tok *t = peek();
	struct expr *e;
	if (is('(')) {
		g_pos++;
		e = expr_full();
		expect(')');
		return e;
	}
	if (t->t == T_NUM) { g_pos++; e = mk(E_NUM, 0, 0); e->num = t->num; return e; }
	if (t->t == T_HASH || t->t == T_DOL) {
		g_pos++;
		if (t->t == T_HASH && t->s[0] == '_')
			fuc_die("local labels are not supported (%s)", t->s);
		e = mk(t->t == T_HASH ? E_LABEL : E_REG, 0, 0);
		e->str = t->s;
		return e;
	}
	if (t->t == T_WORDLB) {
		g_pos++;
		e = mk(E_MEM, expr_full(), 0);
		e->str = t->s;
		expect(']');
		return e;
	}
	fuc_die("expected an expression");
	return 0;
}

static struct expr *pexpr(void)
{
	if (peek()->t == T_UMINUS) { g_pos++; return fold(mk(E_NEG, pexpr(), 0)); }
	if (is('~')) { g_pos++; return fold(mk(E_NOT, pexpr(), 0)); }
	if (is('!')) { g_pos++; return fold(mk(E_LNOT, pexpr(), 0)); }
	return aexpr();
}

static struct expr *sexpr1(void)
{
	struct expr *e = pexpr();
	for (;;) {
		int t = is('*') ? E_MUL : is('/') ? E_DIV : is('%') ? E_MOD : -1;
		if (t < 0)
			return e;
		g_pos++;
		e = fold(mk(t, e, pexpr()));
	}
}

static struct expr *sexpr0(void)
{
	struct expr *e = sexpr1();
	for (;;) {
		int t = is('+') ? E_ADD : is('-') ? E_SUB : -1;
		if (t < 0)
			return e;
		g_pos++;
		e = fold(mk(t, e, sexpr1()));
	}
}

static struct expr *binlevel(int level)
{
	/* token type, symbol (for T_SYM), expression type; loosest first */
	static const int ops[][3] = {
		{ T_LOR, 0, E_LOR }, { T_LAND, 0, E_LAND }, { T_SYM, '|', E_OR },
		{ T_SYM, '^', E_XOR }, { T_SYM, '&', E_AND },
	};
	if (level == 5) {
		struct expr *e = sexpr0();
		for (;;) {
			int t = peek()->t == T_SHL ? E_SHL : peek()->t == T_SHR ? E_SHR : -1;
			if (t < 0)
				return e;
			g_pos++;
			e = fold(mk(t, e, sexpr0()));
		}
	}
	struct expr *e = binlevel(level + 1);
	for (;;) {
		if (peek()->t != ops[level][0] || (ops[level][0] == T_SYM && peek()->c != ops[level][1]))
			return e;
		g_pos++;
		e = fold(mk(ops[level][2], e, binlevel(level + 1)));
	}
}

static struct expr *expr_full(void)
{
	struct expr *e = binlevel(0);
	while (is(':')) {
		g_pos++;
		e = mk(E_VEC, e, binlevel(0));
	}
	return e;
}

static struct expr *sexpr(void)
{
	struct expr *e = sexpr0();
	while (is(':')) {
		g_pos++;
		e = mk(E_VEC, e, sexpr0());
	}
	return e;
}

static int starts_expr(void)
{
	struct tok *t = peek();
	return t->t == T_NUM || t->t == T_HASH || t->t == T_DOL || t->t == T_WORDLB ||
	       t->t == T_UMINUS || is('(') || is('~') || is('!');
}

/* --- statements --- */

enum { L_INSN, L_LABEL, L_DIR };

struct line {
	int t, lineno;
	char *name;                 /* label or directive */
	struct expr **par;          /* directive parameters */
	int npar;
	struct atom *atoms;         /* instruction */
	int natoms;
	struct mlist ms;            /* its encodings, preferred first */
	int cur;                    /* encoding in use */
};

static struct line *g_lines;
static int g_nlines;

static struct line *newline(int t)
{
	static int cap;
	if (g_nlines == cap) {
		cap = cap ? cap * 2 : 1024;
		g_lines = realloc(g_lines, sizeof *g_lines * (unsigned long)cap);
		if (!g_lines)
			fuc_die("out of memory");
	}
	struct line *l = &g_lines[g_nlines++];
	memset(l, 0, sizeof *l);
	l->t = t;
	l->lineno = g_line;
	return l;
}

static void parse(void)
{
	for (;;) {
		struct tok *t = peek();
		g_line = t->line;
		if (t->t == T_EOF)
			return;
		if (t->t == T_NL || is(';')) { g_pos++; continue; }
		if (t->t == T_WORDC) {
			g_pos++;
			newline(L_LABEL)->name = t->s;
			continue;
		}
		if (t->t == T_DOT) {
			g_pos++;
			struct line *l = newline(L_DIR);
			l->name = t->s;
			int cap = 0;
			while (peek()->t != T_NL && peek()->t != T_EOF && !is(';')) {
				if (l->npar == cap) {
					cap = cap ? cap * 2 : 8;
					l->par = realloc(l->par, sizeof *l->par * (unsigned long)cap);
				}
				l->par[l->npar++] = expr_full();
			}
			continue;
		}
		if (t->t != T_WORD)
			fuc_die("expected an instruction, label or directive");
		struct line *l = newline(L_INSN);
		int cap = 16;
		l->atoms = fuc_alloc(sizeof *l->atoms * (unsigned long)cap);
		for (;;) {
			struct atom a = { 0, 0, 0 };
			if (peek()->t == T_WORD) {
				a.isname = 1;
				a.name = peek()->s;
				g_pos++;
			} else if (l->natoms && starts_expr()) {
				a.e = sexpr();
			} else {
				break;
			}
			if (l->natoms == cap) {
				cap *= 2;
				l->atoms = realloc(l->atoms, sizeof *l->atoms * (unsigned long)cap);
			}
			l->atoms[l->natoms++] = a;
		}
		if (peek()->t != T_NL && peek()->t != T_EOF && !is(';'))
			fuc_die("unexpected token in '%s'", l->atoms[0].name);
		l->ms = fuc_match(l->atoms, l->natoms);
		if (!l->ms.n)
			fuc_die("no encoding for '%s'", l->atoms[0].name);
	}
}

/* --- layout (envyas_layout): sizes, labels, relaxation until every relocation fits --- */

struct label { char *name; u64 val; int equ; };
struct section { char *name; unsigned char *code; int pos, cap; int first, last; };

static struct label *g_lab;
static int g_nlab, g_labcap;
static struct section g_sec[16];
static int g_nsec;

static u64 calc(struct expr *e, void *cx)
{
	(void)cx;
	u64 a, b;
	switch (e->t) {
	case E_NUM: return e->num;
	case E_LABEL:
		for (int i = 0; i < g_nlab; i++)
			if (!strcmp(g_lab[i].name, e->str))
				return g_lab[i].val;
		fuc_die("undefined label '%s'", e->str);
		return 0;
	case E_NEG: return -calc(e->e1, 0);
	case E_NOT: return ~calc(e->e1, 0);
	case E_LNOT: return !calc(e->e1, 0);
	default: break;
	}
	if (e->t < E_LOR || !e->e2)
		fuc_die("not a number");
	a = calc(e->e1, 0);
	b = calc(e->e2, 0);
	switch (e->t) {
	case E_LOR: return a || b;
	case E_LAND: return a && b;
	case E_OR: return a | b;
	case E_XOR: return a ^ b;
	case E_AND: return a & b;
	case E_SHL: return a << b;
	case E_SHR: return a >> b;
	case E_ADD: return a + b;
	case E_SUB: return a - b;
	case E_MUL: return a * b;
	case E_DIV: if (!b) fuc_die("division by 0"); return a / b;
	case E_MOD: if (!b) fuc_die("division by 0"); return a % b;
	}
	return 0;
}

static void addlabel(char *name, u64 val, int equ, int sect)
{
	for (int i = 0; i < g_nlab; i++)
		if (!strcmp(g_lab[i].name, name))
			fuc_die("label %s redeclared", name);
	if (g_nlab == g_labcap) {
		g_labcap = g_labcap ? g_labcap * 2 : 256;
		g_lab = realloc(g_lab, sizeof *g_lab * (unsigned long)g_labcap);
		if (!g_lab)
			fuc_die("out of memory");
	}
	if (!equ) {
		if (g_sec[sect].first < 0)
			g_sec[sect].first = g_nlab;
		g_sec[sect].last = g_nlab;
	}
	g_lab[g_nlab++] = (struct label){ name, val, equ };
}

static u64 numpar(struct line *l, int want_label)
{
	if (l->npar != 1 || (want_label ? l->par[0]->t != E_LABEL : l->par[0]->t != E_NUM))
		fuc_die("wrong arguments for .%s", l->name);
	return l->par[0]->num;
}

static int datawidth(const char *d)
{
	if (d[0] != 'b' && d[0] != 's' && d[0] != 'u')
		return 0;
	char *end;
	unsigned long bits = strtoul(d + 1, &end, 10);
	if (*end || !bits || bits > 64 || bits & 7)
		return 0;
	return (int)bits;
}

static void put(struct section *s, int at, unsigned char b)
{
	if (at >= s->cap) {
		while (at >= s->cap)
			s->cap = s->cap ? s->cap * 2 : 256;
		s->code = realloc(s->code, (unsigned long)s->cap);
		if (!s->code)
			fuc_die("out of memory");
	}
	s->code[at] = b;
}

static int findsect(const char *name)
{
	for (int j = 0; j < g_nsec; j++)
		if (!strcmp(g_sec[j].name, name))
			return j;
	if (g_nsec == 16)
		fuc_die("too many sections");
	g_sec[g_nsec] = (struct section){ (char *)name, 0, 0, 0, -1, -1 };
	return g_nsec++;
}

/* Shared by both passes: section switches, alignment, skips (zero fill when writing). */
static int dir_common(struct line *l, int *cur, int wr)
{
	struct section *s = &g_sec[*cur];
	int old = s->pos;
	if (!strcmp(l->name, "section")) {
		if (l->npar != 1 || l->par[0]->t != E_LABEL)
			fuc_die("wrong arguments for .section");
		*cur = findsect(l->par[0]->str);
		return 1;
	}
	if (!strcmp(l->name, "align")) {
		u64 n = numpar(l, 0);
		if (!n)
			fuc_die(".align 0");
		s->pos = (int)((((u64)s->pos + n - 1) / n) * n);
	} else if (!strcmp(l->name, "skip")) {
		s->pos += (int)numpar(l, 0);
	} else if (!strcmp(l->name, "size")) {
		u64 n = numpar(l, 0);
		if ((u64)s->pos > n)
			fuc_die("section '%s' exceeds .size", s->name);
		s->pos = (int)n;
	} else {
		return 0;
	}
	if (wr)
		for (int j = old; j < s->pos; j++)
			put(s, j, 0);
	return 1;
}

static void layout(void)
{
	int allok;
	do {
		allok = 1;
		g_nlab = 0;
		for (int j = 0; j < g_nsec; j++)
			free(g_sec[j].code);
		g_nsec = 0;
		int cur = findsect("default");
		for (int i = 0; i < g_nlines; i++) {
			struct line *l = &g_lines[i];
			g_line = l->lineno;
			if (l->t == L_INSN) {
				g_sec[cur].pos += l->ms.v[l->cur].oplen;
			} else if (l->t == L_LABEL) {
				addlabel(l->name, (u64)g_sec[cur].pos, 0, cur);
			} else if (dir_common(l, &cur, 0)) {
			} else if (!strcmp(l->name, "equ")) {
				if (l->npar != 2 || l->par[0]->t != E_LABEL || !fuc_isimm(l->par[1]))
					fuc_die("wrong arguments for .equ");
				addlabel(l->par[0]->str, calc(l->par[1], 0), 1, cur);
			} else if (datawidth(l->name)) {
				g_sec[cur].pos += datawidth(l->name) / 8 * l->npar;
			} else {
				fuc_die("unknown directive .%s", l->name);
			}
		}
		for (int j = 0; j < g_nsec; j++)
			g_sec[j].pos = 0;
		cur = 0;
		for (int i = 0; i < g_nlines; i++) {
			struct line *l = &g_lines[i];
			struct section *s = &g_sec[cur];
			g_line = l->lineno;
			if (l->t == L_INSN) {
				struct match m = l->ms.v[l->cur];
				if (!fuc_resolve(&m, (u64)s->pos, calc, 0)) {
					s->pos += m.oplen;
					if (++l->cur == l->ms.n)
						fuc_die("relocation failed");
					allok = 0;
				} else {
					for (int j = 0; j < m.oplen; j++)
						put(s, s->pos++, (unsigned char)(m.a >> (8 * j)));
				}
			} else if (l->t == L_DIR && !dir_common(l, &cur, 1) && strcmp(l->name, "equ")) {
				int bits = datawidth(l->name);
				for (int p = 0; p < l->npar; p++) {
					if (!fuc_isimm(l->par[p]))
						fuc_die("wrong arguments for .%s", l->name);
					u64 v = calc(l->par[p], 0);
					if ((l->name[0] == 'u' && bits != 64 && v >= 1ull << bits) ||
					    (l->name[0] == 's' && bits != 64 && v >= 1ull << (bits - 1) && v < -1ull << (bits - 1)))
						fuc_die("argument %d too large for .%s", p, l->name);
					for (int j = 0; j < bits / 8; j++)
						put(s, s->pos++, (unsigned char)(v >> (8 * j)));
				}
			}
		}
	} while (!allok);
}

/* --- output: one uint32_t array per section, label comments at their offsets --- */

static void output(FILE *f)
{
	for (int i = 0; i < g_nsec; i++) {
		struct section *s = &g_sec[i];
		if (!strcmp(s->name, "default") && !s->pos)
			continue;
		fprintf(f, "static uint32_t %s[] = {\n", s->name);
		for (int j = 0; j < s->pos; j += 4) {
			uint32_t w = 0;
			for (int k = 0; k < 4; k++) {
				if (s->first >= 0)
					for (int x = s->first; x <= s->last; x++)
						if (!g_lab[x].equ && g_lab[x].val == (u64)(j + k))
							fprintf(f, "/* 0x%04x: %s */\n", j + k, g_lab[x].name);
				if (j + k < s->pos)
					w |= (uint32_t)s->code[j + k] << (8 * k);
			}
			fprintf(f, "\t0x%08x,\n", w);
		}
		fprintf(f, "};\n");
		if (i != g_nsec - 1)
			fprintf(f, "\n");
	}
}

static char *readall(FILE *f)
{
	unsigned long n = 0, cap = 1 << 16;
	char *b = fuc_alloc(cap);
	for (;;) {
		unsigned long r = fread(b + n, 1, cap - n - 1, f);
		n += r;
		if (n < cap - 1)
			break;
		cap *= 2;
		b = realloc(b, cap);
		if (!b)
			fuc_die("out of memory");
	}
	b[n] = 0;
	return b;
}

int main(int argc, char **argv)
{
	const char *out = 0, *in = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc)
			out = argv[++i];
		else if (!in && argv[i][0] != '-')
			in = argv[i];
		else {
			fprintf(stderr, "usage: fucasm [-o out.h] [in.s]   (reads stdin without in.s)\n");
			return 2;
		}
	}
	FILE *fi = in ? fopen(in, "r") : stdin;
	if (!fi) {
		perror(in);
		return 1;
	}
	char *src = readall(fi);
	if (in)
		fclose(fi);
	lex(src);
	parse();
	layout();
	FILE *fo = out ? fopen(out, "w") : stdout;
	if (!fo) {
		perror(out);
		return 1;
	}
	output(fo);
	if (out && fclose(fo)) {
		perror(out);
		return 1;
	}
	return 0;
}
