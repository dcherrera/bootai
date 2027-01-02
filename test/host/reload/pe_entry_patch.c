/*
 * pe_entry_patch.c — test images for hot reload (ssh plan 5.5): a copy of a PE32+ EFI image whose
 * entry point is overwritten, so LoadImage takes it but it misbehaves when started.
 *
 *   pe_entry_patch IN OUT hang     entry = jmp $ (spins: the reload watchdog must reset the board)
 *   pe_entry_patch IN OUT return   entry = return EFI_LOAD_ERROR (StartImage comes back at once)
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

int main(int argc, char **argv) {
    if (argc != 4 || (strcmp(argv[3], "hang") && strcmp(argv[3], "return"))) {
        fprintf(stderr, "usage: %s IN OUT hang|return\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    static uint8_t b[64 << 20];
    size_t n = fread(b, 1, sizeof(b), f);
    fclose(f);
    if (n < 0x200 || b[0] != 'M' || b[1] != 'Z') { fprintf(stderr, "not a PE image\n"); return 1; }
    uint32_t pe = rd32(b + 0x3c);
    if ((size_t)pe + 24 + 240 > n || memcmp(b + pe, "PE\0\0", 4) != 0) { fprintf(stderr, "bad PE header\n"); return 1; }
    uint32_t nsec = rd16(b + pe + 6), opt = rd16(b + pe + 20);
    uint32_t entry = rd32(b + pe + 24 + 16);
    const uint8_t *sec = b + pe + 24 + opt;
    long off = -1;
    for (uint32_t i = 0; i < nsec && (size_t)(sec + 40 - b) <= n; i++, sec += 40) {
        uint32_t va = rd32(sec + 12), raw = rd32(sec + 16), ptr = rd32(sec + 20);
        if (entry >= va && entry + 16 <= va + raw) { off = (long)ptr + (long)(entry - va); break; }
    }
    if (off < 0 || (size_t)off + 16 > n) { fprintf(stderr, "entry 0x%x not in a section's file data\n", entry); return 1; }
    static const uint8_t hang[] = { 0xeb, 0xfe };
    static const uint8_t ret[] = { 0x48, 0xb8, 1, 0, 0, 0, 0, 0, 0, 0x80, 0xc3 };   /* movabs rax, EFI_LOAD_ERROR; ret */
    if (!strcmp(argv[3], "hang")) memcpy(b + off, hang, sizeof(hang));
    else memcpy(b + off, ret, sizeof(ret));
    f = fopen(argv[2], "wb");
    if (!f || fwrite(b, 1, n, f) != n || fclose(f) != 0) { perror(argv[2]); return 2; }
    printf("%s: entry rva 0x%x at file offset 0x%lx patched (%s)\n", argv[2], entry, off, argv[3]);
    return 0;
}
