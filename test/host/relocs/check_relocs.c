/*
 * check_relocs — fails the build when the image holds a relocation BootAI would not apply
 *
 *   check_relocs bootai.so all_bootai.efi [input objects...]
 *
 * efi/reloc.c applies R_X86_64_RELATIVE entries from the one table .dynamic names (DT_RELA) at
 * entry, then calls efi_main. Anything else stays a link-time value at run time. So:
 *   - every dynamic relocation is R_X86_64_RELATIVE (or NONE), in that one table, into writable
 *     data (the stub writes there; .text may be mapped read-only);
 *   - no PLT relocations, no REL table, no TEXTREL, no needed libraries;
 *   - the image is linked at 0 (ImageBase symbol 0, PE ImageBase 0);
 *   - the PE carries the table and .dynamic byte for byte, and its entry point is ba_efi_start.
 *   - nothing was dropped on the way: reloc_probe (efi/reloc.c) has its RELATIVE entry, and there
 *     are at least as many dynamic relocations as R_X86_64_64 in the input objects (a linker
 *     script that discards .rela leaves the image with none, and every pointer at its RVA).
 * Exit 0 = pass, 1 = fail (each reason printed), 2 = unreadable input.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SHT_SYMTAB   2
#define SHT_RELA     4
#define SHT_DYNAMIC  6
#define SHT_NOBITS   8
#define SHT_REL      9
#define SHF_WRITE    0x1
#define SHF_ALLOC    0x2

#define DT_NULL      0
#define DT_NEEDED    1
#define DT_PLTRELSZ  2
#define DT_RELA      7
#define DT_RELASZ    8
#define DT_RELAENT   9
#define DT_REL       17
#define DT_TEXTREL   22
#define DT_JMPREL    23
#define DT_FLAGS     30
#define DF_TEXTREL   0x4

#define R_X86_64_NONE      0
#define R_X86_64_64        1
#define R_X86_64_RELATIVE  8

typedef struct { uint8_t *p; size_t n; } blob;

static int fails;

static void fail(const char *what, unsigned long long a, unsigned long long b) {
    printf("check-relocs: FAIL: %s (0x%llx, 0x%llx)\n", what, a, b);
    fails++;
}

static int load(const char *path, blob *b) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long n = ftell(f);
    if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    b->p = malloc((size_t)n);
    b->n = (size_t)n;
    if (!b->p || fread(b->p, 1, b->n, f) != b->n) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

/* Bounds-checked little-endian reads; out of range reads 0 and counts as a failure */
static int oob;
static uint64_t rd(const blob *b, uint64_t off, int size) {
    if (off > b->n || b->n - off < (uint64_t)size) { oob = 1; return 0; }
    uint64_t v = 0;
    for (int i = size - 1; i >= 0; i--) v = (v << 8) | b->p[off + (uint64_t)i];
    return v;
}

typedef struct { uint32_t name, type; uint64_t flags, addr, off, size, link, entsize; } shdr;

static shdr sh_at(const blob *e, uint64_t shoff, int i) {
    uint64_t o = shoff + (uint64_t)i * 64;
    shdr s = { (uint32_t)rd(e, o, 4), (uint32_t)rd(e, o + 4, 4), rd(e, o + 8, 8), rd(e, o + 16, 8),
               rd(e, o + 24, 8), rd(e, o + 32, 8), rd(e, o + 40, 4), rd(e, o + 56, 8) };
    return s;
}

/* R_X86_64_64 entries of an input object that patch loaded (SHF_ALLOC) sections */
static long count_abs64(const char *path) {
    blob o = {0};
    if (load(path, &o) || o.n < 64 || memcmp(o.p, "\177ELF\2\1", 6) != 0) return -1;
    uint64_t shoff = rd(&o, 40, 8);
    int shnum = (int)rd(&o, 60, 2);
    long n = 0;
    for (int i = 0; i < shnum; i++) {
        shdr s = sh_at(&o, shoff, i);
        if (s.type != SHT_RELA || !(sh_at(&o, shoff, (int)rd(&o, shoff + (uint64_t)i * 64 + 44, 4)).flags & SHF_ALLOC)) continue;
        for (uint64_t r = s.off; r + 24 <= s.off + s.size; r += 24)
            if ((uint32_t)rd(&o, r + 8, 8) == R_X86_64_64) n++;
    }
    free(o.p);
    return n;
}

int main(int argc, char **argv) {
    blob e = {0}, pe = {0};
    if (argc < 3) { fprintf(stderr, "usage: check_relocs <image.so> <image.efi> [objects...]\n"); return 2; }
    if (load(argv[1], &e) || load(argv[2], &pe)) { fprintf(stderr, "check-relocs: cannot read input\n"); return 2; }
    if (e.n < 64 || memcmp(e.p, "\177ELF\2\1", 6) != 0) { fprintf(stderr, "check-relocs: %s: not ELF64 LE\n", argv[1]); return 2; }

    uint64_t entry = rd(&e, 24, 8), shoff = rd(&e, 40, 8);
    int shnum = (int)rd(&e, 60, 2);

    /* The sections the rules look at */
    int nrela = 0;
    shdr rela = {0}, dyn = {0}, symtab = {0};
    for (int i = 0; i < shnum; i++) {
        shdr s = sh_at(&e, shoff, i);
        if (s.type == SHT_REL && (s.flags & SHF_ALLOC)) fail("REL table (BootAI applies RELA only)", s.addr, s.size);
        if (s.type == SHT_RELA && (s.flags & SHF_ALLOC)) { rela = s; nrela++; }
        if (s.type == SHT_DYNAMIC) dyn = s;
        if (s.type == SHT_SYMTAB) symtab = s;
    }
    if (nrela > 1) fail("more than one dynamic RELA table", (unsigned long long)nrela, 0);
    if (!dyn.size) fail("no .dynamic section", 0, 0);

    /* .dynamic: the stub reads DT_RELA/DT_RELASZ and nothing else */
    uint64_t dt_rela = 0, dt_relasz = 0, dt_relaent = 0;
    for (uint64_t o = dyn.off; o + 16 <= dyn.off + dyn.size; o += 16) {
        uint64_t tag = rd(&e, o, 8), val = rd(&e, o + 8, 8);
        if (tag == DT_NULL) break;
        if (tag == DT_RELA) dt_rela = val;
        if (tag == DT_RELASZ) dt_relasz = val;
        if (tag == DT_RELAENT) dt_relaent = val;
        if (tag == DT_NEEDED) fail("DT_NEEDED: the image needs a library", val, 0);
        if (tag == DT_REL) fail("DT_REL table", val, 0);
        if (tag == DT_JMPREL || tag == DT_PLTRELSZ) fail("PLT relocations (an undefined function?)", tag, val);
        if (tag == DT_TEXTREL || (tag == DT_FLAGS && (val & DF_TEXTREL))) fail("TEXTREL: relocations in code", tag, val);
    }
    if (nrela && (dt_rela != rela.addr || dt_relasz != rela.size))
        fail("the RELA table is not the one DT_RELA names", rela.addr, dt_rela);
    if (dt_rela && dt_relaent != 24) fail("DT_RELAENT is not 24", dt_relaent, 0);

    /* Each relocation: RELATIVE, into writable data */
    unsigned n = 0;
    for (uint64_t o = rela.off; nrela && o + 24 <= rela.off + rela.size; o += 24) {
        uint64_t where = rd(&e, o, 8), info = rd(&e, o + 8, 8);
        uint32_t type = (uint32_t)info;
        if (type == R_X86_64_NONE) continue;
        if (type != R_X86_64_RELATIVE) { fail("relocation BootAI doesn't apply (type, symbol)", type, info >> 32); continue; }
        int in_data = 0;
        for (int i = 0; i < shnum && !in_data; i++) {
            shdr s = sh_at(&e, shoff, i);
            if ((s.flags & (SHF_ALLOC | SHF_WRITE)) == (SHF_ALLOC | SHF_WRITE) &&
                where >= s.addr && where + 8 <= s.addr + s.size) in_data = 1;
        }
        if (!in_data) fail("relocation outside writable data (offset, info)", where, info);
        n++;
    }

    /* Linked at 0: the stub adds the load address to each addend */
    int have_base = 0;
    uint64_t start = ~0ull;
    uint64_t probe = ~0ull;
    shdr symstr = sh_at(&e, shoff, (int)symtab.link);
    for (uint64_t o = symtab.off; symtab.size && o + 24 <= symtab.off + symtab.size; o += 24) {
        uint64_t nm = symstr.off + rd(&e, o, 4), val = rd(&e, o + 8, 8);
        const char *name = nm < e.n ? (const char *)e.p + nm : "";
        if (strcmp(name, "ImageBase") == 0) { have_base = 1; if (val) fail("ImageBase is not 0", val, 0); }
        if (strcmp(name, "ba_efi_start") == 0) start = val;
        if (strcmp(name, "reloc_probe") == 0) probe = val;
    }
    if (probe == ~0ull) fail("no reloc_probe symbol (efi/reloc.c)", 0, 0);
    else {
        int covered = 0;
        for (uint64_t o = rela.off; nrela && o + 24 <= rela.off + rela.size; o += 24)
            if (rd(&e, o, 8) == probe && (uint32_t)rd(&e, o + 8, 8) == R_X86_64_RELATIVE) covered = 1;
        if (!covered) fail("reloc_probe has no RELATIVE entry: the relocations were dropped", probe, 0);
    }
    long abs64 = 0;
    for (int i = 3; i < argc; i++) {
        long c = count_abs64(argv[i]);
        if (c < 0) { fprintf(stderr, "check-relocs: %s: cannot read\n", argv[i]); return 2; }
        abs64 += c;
    }
    if ((long)n < abs64) fail("fewer dynamic relocations than R_X86_64_64 in the objects (dropped?)", n, (unsigned long long)abs64);
    if (!have_base) fail("no ImageBase symbol (efi/uefi.lds)", 0, 0);
    if (entry != start) fail("ELF entry is not ba_efi_start (efi/reloc.c)", entry, start);

    /* The PE: linked at 0, entry the stub, the table and .dynamic loaded byte for byte */
    if (pe.n < 0x40 || pe.p[0] != 'M' || pe.p[1] != 'Z') { fprintf(stderr, "check-relocs: %s: not PE\n", argv[2]); return 2; }
    uint64_t peo = rd(&pe, 0x3c, 4);
    if (rd(&pe, peo, 4) != 0x4550) { fprintf(stderr, "check-relocs: %s: no PE signature\n", argv[2]); return 2; }
    int nsec = (int)rd(&pe, peo + 6, 2);
    uint64_t opt = peo + 24, optsz = rd(&pe, peo + 20, 2);
    if (rd(&pe, opt, 2) != 0x20b) fail("PE is not PE32+", rd(&pe, opt, 2), 0);
    if (rd(&pe, opt + 16, 4) != entry) fail("PE entry is not the ELF entry", rd(&pe, opt + 16, 4), entry);
    if (rd(&pe, opt + 24, 8) != 0) fail("PE ImageBase is not 0", rd(&pe, opt + 24, 8), 0);
    struct { uint64_t addr, size; const char *what; } want[2] = {
        { dt_rela, dt_relasz, "RELA table" }, { dyn.addr, dyn.size, ".dynamic" } };
    const shdr *src[2] = { &rela, &dyn };
    for (int w = 0; w < 2; w++) {
        if (!want[w].size) continue;
        int found = 0;
        for (int i = 0; i < nsec && !found; i++) {
            uint64_t s = opt + optsz + (uint64_t)i * 40;
            uint64_t va = rd(&pe, s + 12, 4), rawsz = rd(&pe, s + 16, 4), raw = rd(&pe, s + 20, 4);
            if (want[w].addr < va || want[w].addr + want[w].size > va + rawsz) continue;
            uint64_t at = raw + (want[w].addr - va);
            if (at + want[w].size > pe.n || src[w]->off + want[w].size > e.n ||
                memcmp(pe.p + at, e.p + src[w]->off, want[w].size) != 0) continue;
            found = 1;
        }
        if (!found) fail(w ? ".dynamic not in the PE image" : "RELA table not in the PE image (objcopy -j .rela?)",
                         want[w].addr, want[w].size);
    }
    if (oob) fail("truncated input", 0, 0);

    if (fails) { printf("check-relocs: %s: %d problem(s)\n", argv[2], fails); return 1; }
    printf("check-relocs: %s: %u relocations (%ld R_X86_64_64 in %d objects), all R_X86_64_RELATIVE into data, applied at entry\n",
           argv[2], n, abs64, argc - 3);
    return 0;
}
