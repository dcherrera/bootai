/*
 * test_kepas: kepas against envyas, and kepas's own rules.
 *
 *   - the corpus (tests/ref/kepas_corpus.kas, every form kepas has, with its modifiers and operand kinds)
 *     assembles to exactly the words envyas made from it (tests/ref/kepas_corpus.envyas: envytools
 *     f102b823, `envyas -m gk110 -w`)
 *   - each form is needed: one bit of its fixed bits flipped makes the corpus differ (the red proof)
 *   - the Phase 4 fixture, now kernels/fixture.kas, gives the Phase 4 words and a valid NVKB image
 *   - sched words, labels across groups, stall bytes, registers, parameters, refusals
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../tools/kepas.h"
#include "../nvkb.h"

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = malloc((size_t)n + 1);
    if (s && fread(s, 1, (size_t)n, f) != (size_t)n) { free(s); s = 0; }
    if (s) s[n] = 0;
    fclose(f);
    return s;
}

/* envyas -w: one "0x%08x," per line, low word of each instruction first */
static int read_words(const char *path, u64 *w, int max) {
    char *s = slurp(path), *p = s;
    int n = 0, half = 0;
    if (!s) return -1;
    while ((p = strstr(p, "0x")) && n < max) {
        u64 v = strtoull(p, &p, 16);
        if (!half) w[n] = v;
        else w[n++] |= v << 32;
        half ^= 1;
    }
    free(s);
    return half ? -1 : n;
}

static char *g_corpus;
static u64 g_ref[512];
static int g_nref;

/* 0 = the corpus assembles to the reference words */
static int corpus_matches(int *first_bad) {
    kep_out o;
    char err[256];
    if (kep_assemble(g_corpus, 1, &o, err, sizeof err)) { *first_bad = -1; return -1; }
    int rc = o.nwords == g_nref ? 0 : -1;
    *first_bad = -1;
    for (int i = 0; i < o.nwords && i < g_nref; i++)
        if (o.words[i] != g_ref[i]) { rc = -1; *first_bad = i; break; }
    kep_free(&o);
    return rc;
}

static void test_corpus(void) {
    int bad;
    g_corpus = slurp("drivers/nvk80/tests/ref/kepas_corpus.kas");
    g_nref = read_words("drivers/nvk80/tests/ref/kepas_corpus.envyas", g_ref, 512);
    CHECK(g_corpus && g_nref > 150, "corpus and envyas's words read");
    if (!g_corpus || g_nref <= 0) return;
    int rc = corpus_matches(&bad);
    if (rc) printf("    first differing word: %d\n", bad);
    CHECK(rc == 0, "corpus: every word identical to envyas's");

    /* red: each form's fixed bits matter, and the corpus reaches every form */
    int caught = 0;
    for (int i = 0; i < kep_nforms(); i++) {
        u64 *b = kep_form_bits(i), save = *b;
        *b ^= 1ull << 63 | 1ull << 60;   /* opcode bits every form's table entry fixes */
        if (corpus_matches(&bad) != 0) caught++;
        else printf("    form %d: a flipped opcode went unseen\n", i);
        *b = save;
    }
    CHECK(caught == kep_nforms(), "every form's flipped opcode breaks the corpus");
    CHECK(corpus_matches(&bad) == 0, "restored: identical again");
}

/* Phase 4's fixture words (nv_kernel.c, made with envyas and checked with envydis) */
static const uint32_t FIXTURE[] = {
    0xfcfcfcfc, 0x08fcfcfc, 0x109c0002, 0x86400000, 0x129c0006, 0x86400000, 0x001c000a, 0x64c03c00,
    0x011c0012, 0x64c03c00, 0x001c0402, 0xe0c01c00, 0x011c000a, 0xe0c00800, 0x001c1012, 0xe2002000,
    0xfcfcfcfc, 0x08fcfcfc, 0x001c0810, 0xe4000000, 0x001c003c, 0x18000000,
};

static uint32_t rd32(const uint8_t *b, uint32_t off) {
    return (uint32_t)b[off] | (uint32_t)b[off + 1] << 8 | (uint32_t)b[off + 2] << 16 | (uint32_t)b[off + 3] << 24;
}
#define H(o, i) rd32((o).blob, (i) * 4u)

static void test_fixture(void) {
    char *src = slurp("drivers/nvk80/kernels/fixture.kas"), err[256];
    kep_out o;
    CHECK(src != 0, "fixture.kas read");
    if (!src) return;
    int rc = kep_assemble(src, 0, &o, err, sizeof err);
    if (rc) printf("    %s\n", err);
    CHECK(rc == 0, "fixture assembles");
    free(src);
    if (rc) return;
    int same = o.nwords * 2 == (int)(sizeof FIXTURE / 4);
    for (int i = 0; same && i < o.nwords; i++)
        same = (uint32_t)o.words[i] == FIXTURE[2 * i] && (uint32_t)(o.words[i] >> 32) == FIXTURE[2 * i + 1];
    CHECK(same, "fixture: the Phase 4 words, exactly");
    CHECK(H(o, NVKB_H_MAGIC) == NVKB_MAGIC && H(o, NVKB_H_VERSION) == (NVKB_VERSION | NVKB_ISA_GK110 << 16), "NVKB magic, version, ISA");
    CHECK(H(o, NVKB_H_SIZE) == o.blob_bytes && o.blob_bytes % 8 == 0, "size");
    CHECK(H(o, NVKB_H_CHECKSUM) == nvkb_fnv1a(o.blob, o.blob_bytes), "checksum");
    CHECK(H(o, NVKB_H_CODE_BYTES) == 88 && H(o, NVKB_H_CODE_OFF) == NVKB_HDR_BYTES, "code: 11 words after the header");
    CHECK(!memcmp(o.blob + NVKB_HDR_BYTES, FIXTURE, 88), "code bytes in the image");
    CHECK(H(o, NVKB_H_REGS) == 8, "registers: $r0..$r4 used, allocated in 8s");
    CHECK(H(o, NVKB_H_BLOCK_X) == 128 && H(o, NVKB_H_BLOCK_Y) == 1 && H(o, NVKB_H_BLOCK_Z) == 1, "CTA 128 x 1 x 1");
    CHECK(H(o, NVKB_H_NPARAMS) == 2 && H(o, NVKB_H_CB0_BYTES) == 16, "2 parameters, cb0 16 bytes");
    uint32_t p = H(o, NVKB_H_PARAM_OFF);
    CHECK(rd32(o.blob, p) == NVKB_KIND_U64 && rd32(o.blob, p + 4) == 0, "out: u64 at cb0 0");
    CHECK(rd32(o.blob, p + 16) == NVKB_KIND_U32 && rd32(o.blob, p + 20) == 8, "pattern: u32 at cb0 8");
    CHECK(!strcmp((const char *)o.blob + rd32(o.blob, p + 24), "pattern"), "parameter names kept");
    CHECK(!strcmp((const char *)o.blob + H(o, NVKB_H_NAME_OFF), "fixture"), "kernel name");
    CHECK(strstr(o.listing, "mov b32 $r2 c0[0x0]") && strstr(o.listing, "c0[0x8]"), "listing: names resolved for envyas");
    kep_free(&o);
}

static int asm_ok(const char *src, kep_out *o) {
    char err[256];
    return kep_assemble(src, 0, o, err, sizeof err);
}

static int refused(const char *src, const char *why) {
    kep_out o;
    char err[256];
    if (kep_assemble(src, 0, &o, err, sizeof err) == 0) { kep_free(&o); return 0; }
    return !why || strstr(err, why) != 0;
}

/* bar with numbers: immediates (Mesa's emitBAR, envydis's reading), not envyas's $r255 */
static void test_bar(void) {
    u64 w;
    char err[128];
    CHECK(kep_encode("bar sync 0x0 0x0 0x1", 8, 0, 0, &w, 0, err, sizeof err) == 0 && w == 0x8540dc00001c0002ull,
          "bar sync 0x0 0x0 0x1 = Mesa's bar.sync 0 (0x8540dc00 001c0002)");
    CHECK(kep_encode("bar sync 0x0 0x100 0x1", 8, 0, 0, &w, 0, err, sizeof err) == 0 && w == 0x8540dc00801c0002ull,
          "bar sync 0x0 0x100 0x1: both immediates");
    CHECK(kep_encode("bar sync $r1 $r2 $p1", 8, 0, 0, &w, 0, err, sizeof err) == 0 && ((w >> 46) & 3) == 0,
          "registers stay registers");
    kep_out o;
    CHECK(kep_assemble("bar sync 0x2 0x0 0x1\nexit\n", 0, &o, err, sizeof err) == 0 && o.barriers == 3 &&
          rd32(o.blob, NVKB_H_BARRIERS * 4u) == 3, "bar sync 2: three barriers in the header");
    if (o.words) kep_free(&o);
    CHECK(kep_assemble("bar sync $r1 0x0 0x1\nexit\n", 0, &o, err, sizeof err) == 0 && o.barriers == 16,
          "a barrier id in a register: all 16");
    if (o.words) kep_free(&o);
    CHECK(kep_assemble("exit\n", 0, &o, err, sizeof err) == 0 && o.barriers == 0, "no bar: none");
    if (o.words) kep_free(&o);
}

static void test_layout(void) {
    kep_out o;
    /* 9 instructions: two groups; a label in the second group; a bra back across the boundary */
    const char *src =
        ".kernel lay\n"
        "top: mov b32 $r0 0x1\n add b32 $r0 $r0 0x1 {0x28}\n add b32 $r0 $r0 0x1\n add b32 $r0 $r0 0x1\n"
        " add b32 $r0 $r0 0x1\n add b32 $r0 $r0 0x1\n add b32 $r0 $r0 0x1\n"
        "two: bra #top\n bra #two\n";
    CHECK(asm_ok(src, &o) == 0, "layout source assembles");
    if (o.words) {
        CHECK(o.nwords == 11, "9 instructions + 2 sched words");
        CHECK(o.words[0] == (0x0800000000000000ull | 0x3full << 2 | 0x28ull << 10 | 0x3full << 18 | 0x3full << 26 |
                             0x3full << 34 | 0x3full << 42 | 0x3full << 50), "sched word 0: default 0x3f, slot 1 = {0x28}");
        CHECK((o.words[8] >> 56) == 0x08, "sched word 1 at word 8");
        /* bra #top at 0x48: field = 0x8 - 0x50 = -0x48; bra #two at 0x50: 0x48 - 0x58 = -0x10 */
        CHECK(((o.words[9] >> 23) & 0xffffff) == (uint64_t)(-0x48 & 0xffffff), "bra back across a group: pc + 8 relative");
        CHECK(((o.words[10] >> 23) & 0xffffff) == (uint64_t)(-0x10 & 0xffffff), "bra to the instruction before");
        CHECK(o.regs == 8, "one register used: 8 allocated");
        kep_free(&o);
    }
    CHECK(asm_ok(".regs 16\nmov b32 $r9 0x1\nld b128 $r12q ca g[$r2]\n", &o) == 0 && o.regs == 16, ".regs 16 holds $r12..$r15");
    if (o.words) kep_free(&o);
    CHECK(asm_ok("ld b128 $r12q ca g[$r2]\n", &o) == 0 && o.regs == 16, "a q register counts 4");
    if (o.words) kep_free(&o);
    CHECK(refused(".regs 8\nld b128 $r12q ca g[$r2]\n", ".regs 8"), ".regs below what the code uses");
    CHECK(refused("frob b32 $r1 $r2\n", "no GK110 form"), "unknown mnemonic");
    CHECK(refused("add b32 $r1 $r1 0x100000000\n", 0), "immediate past 32 bits");
    CHECK(refused("sub b32 $r1 $r1 0x80000\n", "20 bits"), "short immediate past 20 bits");
    CHECK(refused("shl b32 $r1 $r1 clamp 0x40\n", 0), "shift count past 6 bits");
    CHECK(refused("ld b64 $r4 ca g[$r2]\n", 0), "b64 needs a d register");
    CHECK(refused("ld b32 $r4 ca s[$r2d]\n", 0), "shared has no 64-bit address");
    CHECK(refused("bra #nowhere\n", "unknown label"), "unknown label");
    CHECK(refused("mov b32 $r1 c0[nothing]\n", 0), "unknown parameter");
    CHECK(refused("$p7 exit\n", "bad predicate"), "$p7 is not a predicate to name");
    CHECK(refused(".param u64 a\n.param u32 a\n", "twice"), "a name defined twice");
    CHECK(refused(".param u64 a\n.const u32 k 1\n.param u32 b\n", "after .const"), "parameters before constants");
    CHECK(refused(".frob 1\n", "unknown directive"), "unknown directive");
    CHECK(refused("mov b32 $r256 0x1\n", 0), "register past 255");
    CHECK(refused("mov b32 $r1 c0[0x3]\n", 0), "unaligned constant offset");
    /* parameters: u64 aligned to 8, constants after them */
    CHECK(asm_ok(".param u32 a\n.param u64 p\n.const f32 one 1.0\nmov b32 $r1 c0[p+4]\nmov b32 $r2 c0[one]\nexit\n", &o) == 0,
          "parameters and constants");
    if (o.words) {
        uint32_t p = H(o, NVKB_H_PARAM_OFF);
        CHECK(rd32(o.blob, p + 4) == 0 && rd32(o.blob, p + 16 + 4) == 8, "u32 at 0, u64 aligned to 8");
        CHECK(H(o, NVKB_H_CONST_CB0) == 16 && H(o, NVKB_H_CONST_BYTES) == 4 && rd32(o.blob, H(o, NVKB_H_CONST_OFF)) == 0x3f800000,
              "the constant after the parameters, its value kept");
        CHECK(H(o, NVKB_H_CB0_BYTES) == 32, "cb0 rounded to 16");
        CHECK(((o.words[1] >> 23) & 0x3fff) == 0xc / 4 && ((o.words[2] >> 23) & 0x3fff) == 0x10 / 4, "c0[p+4] and c0[one] resolved");
        kep_free(&o);
    }
}

/* .include: a block included twice gets its own labels (its '%' made _N), nested includes resolve
 * relative to the including file, and a missing file is an error */
static void test_include(void) {
    char err[256];
    char *src = kep_expand("drivers/nvk80/tests/kernels/include.kas", err, sizeof err);
    char *flat = kep_expand("drivers/nvk80/tests/kernels/include_flat.kas", err, sizeof err);
    kep_out a, b;
    int ra = src ? kep_assemble(src, 0, &a, err, sizeof err) : -1, rb = flat ? kep_assemble(flat, 0, &b, err, sizeof err) : -1;
    CHECK(ra == 0 && rb == 0, "both assemble");
    CHECK(src && strstr(src, "cnt_0:") && strstr(src, "cnt_2:") && strstr(src, "#cnt_2") && !strchr(src, '%'),
          "each inclusion's labels are its own");
    CHECK(ra == 0 && rb == 0 && a.nwords == b.nwords && !memcmp(a.words, b.words, (size_t)a.nwords * 8u),
          "the same words as the block written out by hand (each loop branches to its own label)");
    if (ra == 0) kep_free(&a);
    if (rb == 0) kep_free(&b);
    free(src);
    free(flat);
    err[0] = 0;
    CHECK(!kep_expand("drivers/nvk80/tests/kernels/include_bad.kas", err, sizeof err) && strstr(err, "none.kasi"),
          "a missing include: an error naming it");
}

/* .sched auto: the sched bytes of a short kernel (group 0), each from the register it waits on */
static int sb(const char *body, int i) {
    char src[512];
    kep_out o;
    snprintf(src, sizeof src, ".sched auto\n%s", body);
    if (asm_ok(src, &o)) return -1;
    int b = (int)(o.words[0] >> (2 + 8 * i) & 0xff);
    kep_free(&o);
    return b;
}

static void test_autosched(void) {
    const char *ind = "mov b32 $r1 0x1\nmov b32 $r2 0x2\nadd b32 $r3 $r1 $r2\nexit\n";
    CHECK(sb(ind, 0) == 0x20 && sb(ind, 1) == 0x28 && sb(ind, 2) == 0x20, "ALU: 9 cycles; an independent one back to back");
    CHECK(sb(ind, 3) == 0x27, "exit waits for everything");
    CHECK(sb("mul $r4 u32 $r3 u32 c0[0x0]\nadd b32 $r5 $r4 0x1\nexit\n", 0) == 0x2e, "integer multiply: 15");
    CHECK(sb("mul rn f32 $r4 $r3 $r2\nadd b32 $r5 $r4 0x1\nexit\n", 0) == 0x28, "f32 multiply: 9");
    CHECK(sb("mul $r4 u32 $r3 u32 $r2\nmov b32 $r4 0x1\nexit\n", 0) == 0x2e, "a write waits for the write before it");
    CHECK(sb("ld b32 $r3 cg g[$r2]\nadd b32 $r4 $r3 0x1\nexit\n", 0) == 0x37, "load: 24 at least");
    CHECK(sb("ld b128 $r16q ca g[$r2]\nadd b32 $r4 $r19 0x1\nexit\n", 0) == 0x37, "a q register: all four");
    CHECK(sb("ld b128 $r16q ca g[$r2]\nadd b32 $r4 $r20 0x1\nexit\n", 0) == 0x20, "past the q register: free");
    CHECK(sb("mov b32 $r0 $tidx\nadd b32 $r1 $r0 0x1\nexit\n", 0) == 0x37, "a special register: 24");
    CHECK(sb("shfl bfly b32 0x1 $r21 $r31 0x4 0x1f\nadd rn f32 $r31 $r31 $r21\nexit\n", 0) == 0x37, "shfl: 24, its dst after the predicate");
    CHECK(sb("shfl bfly b32 0x1 $r21 $r31 0x4 0x1f\nadd rn f32 $r30 $r31 $r1\nexit\n", 0) == 0x20, "shfl: its source is not written");
    CHECK(sb("add b32 $r5 $r1 0x1\nst b32 wb g[$r4] $r5\nexit\n", 0) == 0x28, "a store reads its data");
    CHECK(sb("add b32 $r4 $r1 0x1\nst b32 wb g[$r4] $r5\nexit\n", 0) == 0x28, "and its address");
    CHECK(sb("st b32 wb g[$r4] $r5\nadd b32 $r6 $r1 0x1\nexit\n", 0) == 0x20, "a store writes no register");
    CHECK(sb("st b32 wb g[$r4] $r5\nadd b32 $r5 $r1 0x1\nexit\n", 0) == 0x37, "a store's data: not rewritten for 24");
    CHECK(sb("st b32 wb g[$r4] $r5\nadd b32 $r4 $r1 0x1\nexit\n", 0) == 0x37, "nor its address");
    CHECK(sb("$p1 st b32 s[$r4] $r5\nset b32 $p1 0x1 eq u32 $r1 0x0\nexit\n", 0) == 0x37, "nor its guard");
    CHECK(sb("$p1 st b32 s[$r4] $r5\n$p0 bra #l\nl:\nexit\n", 1) == 0x36, "a branch after a store waits for its operands");
    CHECK(sb("ld b32 $r5 ca g[$r4]\nadd b32 $r4 $r1 0x1\nexit\n", 0) == 0x20, "a load's address is free at once");
    CHECK(sb("set b32 $p0 0x1 ge u32 $r0 0x5\n$p0 mov b32 $r1 0x2\nexit\n", 0) == 0x28, "set writes a predicate; a guard reads it");
    CHECK(sb("set b32 $p0 0x1 ge u32 $r0 0x5\n(not $p0) mov b32 $r1 0x2\nexit\n", 0) == 0x28, "(not $p) reads it too");
    CHECK(sb("set b32 $p0 0x1 ge u32 $r0 0x5\nmov b32 $r0 0x2\nexit\n", 0) == 0x20, "set reads $r0, writes only $p0");
    CHECK(sb("set b32 $p0 $p1 ge u32 $r0 0x5\n$p1 mov b32 $r1 0x2\nexit\n", 0) == 0x28, "set's second predicate out");
    CHECK(sb("set $p1 0x1 lt u32 $r1 $r2\nset $p2 0x1 lt u32 $r1 $r2 or not $p1\nexit\n", 0) == 0x28, "a predicate source");
    CHECK(sb("mov b32 $r1 0x1\nmov b32 $r2 0x2\nl:\nadd b32 $r3 $r3 0x1\nexit\n", 1) == 0x28, "before a label: everything");
    CHECK(sb("mov b32 $r1 0x1\n$p0 bra #l\nmov b32 $r2 0x2\nl:\nexit\n", 1) == 0x27, "a branch: everything");
    CHECK(sb("mov b32 $r1 0x1\nbar sync 0x0 0x0 0x1\nexit\n", 1) == 0x27, "bar sync: everything");
    CHECK(sb("mov b32 $r1 0x1 {0x3f}\nadd b32 $r3 $r1 0x1\nexit\n", 0) == 0x3f, "an own byte is kept");
    CHECK(sb("mov b32 $r1 0x1 {0x21}\nadd b32 $r3 $r1 0x1\nexit\n", 1) == 0x20, "and counted: 2 cycles, the next free");
    CHECK(sb("mov b32 $r1 0x1\nadd b32 $r255 $r1 0x1\nadd b32 $r3 $r255 0x1\nexit\n", 1) == 0x20, "$r255 is not a register");
}

int main(void) {
    test_corpus();
    test_include();
    test_fixture();
    test_bar();
    test_layout();
    test_autosched();
    printf("kepas tests: %d checks, %d failed\n", checks, failures);
    free(g_corpus);
    return failures ? 1 : 0;
}
