/*
 * reloc.c — BootAI applies its own relocations at entry (what gnu-efi's _relocate does)
 *
 * The image is linked -shared -Bsymbolic at base 0 (efi/uefi.lds), so every pointer in static
 * data (string tables, codec vtables, the constant pools gcc -O3 builds for vectorised pointer
 * stores) is an R_X86_64_RELATIVE entry in .rela: its value is load address + addend. The
 * firmware loads the PE image anywhere and applies only PE base relocations, and the .reloc
 * section below is an empty block, so ba_efi_start writes each pointer before efi_main runs.
 * Nothing here may read a pointer from static data until the loop is done.
 * `make check-relocs` (run on every image link) fails on any relocation this loop can't apply.
 */

#include "efi.h"

/* UEFI firmware expects a .reloc section in PE images; one empty block */
__asm__(
    ".pushsection .reloc, \"a\"\n"
    "dummy_reloc:\n"
    ".long 0\n"    /* VirtualAddress (page RVA) */
    ".long 10\n"   /* SizeOfBlock (header + 2 bytes padding) */
    ".word 0\n"    /* Type=0 (IMAGE_REL_BASED_ABSOLUTE = padding) */
    ".popsection\n"
);

typedef struct { int64_t tag; uint64_t val; } ba_elf_dyn;
typedef struct { uint64_t offset, info; int64_t addend; } ba_elf_rela;

#define DT_NULL            0
#define DT_RELA            7
#define DT_RELASZ          8
#define DT_RELAENT         9
#define R_X86_64_NONE      0
#define R_X86_64_RELATIVE  8

/* Both resolve RIP-relative (hidden), so they give run-time addresses without a relocation */
extern char ImageBase[] __attribute__((visibility("hidden")));          /* efi/uefi.lds: VA 0 */
extern ba_elf_dyn _DYNAMIC[] __attribute__((visibility("hidden")));     /* the linker's */

EFI_STATUS __attribute__((ms_abi)) efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable);

/* A pointer to itself: right only once the relocations are applied */
static void *reloc_probe = &reloc_probe;

unsigned ba_reloc_count;   /* relocations applied this boot (printed at boot) */

static int ba_relocate(uint64_t base) {
    uint64_t rela = 0, relasz = 0, relaent = 0;
    for (ba_elf_dyn *d = _DYNAMIC; d->tag != DT_NULL; d++) {
        if (d->tag == DT_RELA) rela = d->val;
        else if (d->tag == DT_RELASZ) relasz = d->val;
        else if (d->tag == DT_RELAENT) relaent = d->val;
    }
    if (!rela) return relasz ? -1 : 0;
    if (relaent != sizeof(ba_elf_rela)) return -1;
    unsigned n = 0;
    for (uint64_t off = 0; off < relasz; off += relaent) {
        ba_elf_rela *r = (ba_elf_rela *)(base + rela + off);
        uint32_t type = (uint32_t)r->info;
        if (type == R_X86_64_NONE) continue;
        if (type != R_X86_64_RELATIVE) return -1;
        /* B + A (not +=), so a second pass changes nothing */
        *(uint64_t *)(base + r->offset) = base + (uint64_t)r->addend;
        n++;
    }
    ba_reloc_count = n;
    return 0;
}

/* The PE entry point (efi/uefi.lds) */
EFI_STATUS __attribute__((ms_abi)) ba_efi_start(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    int bad = ba_relocate((uint64_t)ImageBase);
    if (bad || *(void *volatile *)&reloc_probe != (void *)&reloc_probe) {
        CHAR16 msg[] = { 'B','o','o','t','A','I',':',' ','r','e','l','o','c','a','t','i','o','n','s',' ',
                         'n','o','t',' ','a','p','p','l','i','e','d','\r','\n', 0 };
        SystemTable->ConOut->OutputString(SystemTable->ConOut, msg);
        return EFI_ERROR(1);   /* EFI_LOAD_ERROR */
    }
    return efi_main(ImageHandle, SystemTable);
}
