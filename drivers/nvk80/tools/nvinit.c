/*
 * nvinit — run a VBIOS's devinit scripts on the host, against a register file in memory
 *
 *   nvinit [-t] [-p] [-s STRAPS] VBIOS.rom
 *
 * Splits the ROM into images (nv_rom.c), finds BIT 'I', runs every init script with the same
 * interpreter the driver uses (nv_init.c), and prints what it did: opcodes by count, register
 * writes by block, delays, and anything a K80 die can't do (VGA/I2C/GPIO/PLL). -t traces each
 * opcode and register access; -p only parses (no condition is evaluated, nothing is "written").
 * Reads return what was last written, else a K80 boot value (PSTRAPS, PMC_BOOT_0), else 0.
 * Nothing here touches hardware: it shows what devinit will do before it runs on a die.
 */

#include "../nv_init.h"
#include "../nv_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* nv_rom.c's PROM reader needs the driver; the tool only parses files. */
nv_scan_t g_nv;
int nv_chip_ok(const nv_gpu *g, const char **why) { (void)g; if (why) *why = "host tool"; return 0; }
uint32_t nv_rd32(const nv_gpu *g, uint32_t off) { (void)g; (void)off; return 0xFFFFFFFFu; }
uint32_t nv_cfg_rd32(int b, int d, int f, int o) { (void)b; (void)d; (void)f; (void)o; return ~0u; }
int nv_cfg_write(int b, int d, int f, int o, uint32_t v, uint32_t m, uint32_t *s) {
    (void)b; (void)d; (void)f; (void)o; (void)v; (void)m; (void)s; return -1;
}
void nv_sha256(const void *data, uint64_t n, uint8_t out[32]) { (void)data; (void)n; memset(out, 0, 32); }

#define NREG 4096
typedef struct {
    uint32_t reg[NREG], val[NREG];
    int n;
    uint32_t straps;
    uint32_t blk_writes[256];   /* writes per 64 KB block (reg >> 16) */
} regfile;

static uint32_t rf_rd(void *ctx, uint32_t reg) {
    regfile *rf = ctx;
    for (int i = 0; i < rf->n; i++) if (rf->reg[i] == reg) return rf->val[i];
    if (reg == 0x101000) return rf->straps;
    if (reg == 0x000000) return 0x0f22d0a1u;
    return 0;
}

static void rf_wr(void *ctx, uint32_t reg, uint32_t v) {
    regfile *rf = ctx;
    rf->blk_writes[(reg >> 16) & 0xff]++;
    for (int i = 0; i < rf->n; i++) if (rf->reg[i] == reg) { rf->val[i] = v; return; }
    if (rf->n < NREG) { rf->reg[rf->n] = reg; rf->val[rf->n] = v; rf->n++; }
}

static void rf_trace(void *ctx, const char *line) { (void)ctx; puts(line); }

int main(int argc, char **argv) {
    int trace = 0, parse = 0;
    uint32_t straps = 0xc0423492u;   /* a K80 die's PSTRAPS: 27 MHz crystal, ramcfg strap 4 */
    int a = 1;
    for (; a < argc && argv[a][0] == '-'; a++) {
        if (!strcmp(argv[a], "-t")) trace = 1;
        else if (!strcmp(argv[a], "-p")) parse = 1;
        else if (!strcmp(argv[a], "-s") && a + 1 < argc) straps = (uint32_t)strtoul(argv[++a], 0, 0);
        else { fprintf(stderr, "usage: nvinit [-t] [-p] [-s STRAPS] VBIOS.rom\n"); return 2; }
    }
    if (a >= argc) { fprintf(stderr, "usage: nvinit [-t] [-p] [-s STRAPS] VBIOS.rom\n"); return 2; }

    FILE *f = fopen(argv[a], "rb");
    if (!f) { perror(argv[a]); return 1; }
    static uint8_t buf[NV_ROM_MAX];
    uint32_t n = (uint32_t)fread(buf, 1, sizeof(buf), f);
    fclose(f);

    nv_rom rom;
    rom.source = argv[a];
    if (nv_rom_parse(buf, n, &rom) != 0) { fprintf(stderr, "no image chain\n"); return 1; }
    uint32_t imaged = 0;
    for (int i = 1; i < rom.nimg; i++) if (rom.img[i].type == 0xe0) { imaged = rom.img[i].base; break; }
    nv_vbios vb;
    nv_vbios_set(&vb, buf, n, rom.img[0].size, imaged, rom.bit_off);

    uint16_t len = 0, it = nv_init_table(&vb, &len);
    printf("images %d, image0 %u B, 0xe0 image at 0x%x, BIT at 0x%x, version major 0x%02x\n",
           rom.nimg, rom.img[0].size, imaged, rom.bit_off, vb.ver_major);
    printf("BIT 'I' at 0x%04x len %u: scripts 0x%04x macros 0x%04x conditions 0x%04x\n", it, len,
           nv_init_table_ptr(&vb, 0), nv_init_table_ptr(&vb, 4), nv_init_table_ptr(&vb, 6));
    for (int i = 0; nv_init_script(&vb, i); i++) printf("  script %d at 0x%04x\n", i, nv_init_script(&vb, i));
    printf("  unknown script at 0x%04x\n", nv_init_unknown_script(&vb));
    printf("ramcfg: %u configs, strap %u -> index %u\n", nv_ramcfg_count(&vb), (straps & 0x3c) >> 2,
           nv_ramcfg_index(&vb, (uint8_t)((straps & 0x3c) >> 2)));

    static regfile rf;
    rf.straps = straps;
    nv_init_ops ops = { .ctx = &rf, .rd32 = rf_rd, .wr32 = rf_wr, .trace = rf_trace };
    static nv_init in;
    nv_init_begin(&in, &vb, &ops, !parse);
    in.trace = trace;
    int rc = nv_init_post(&in);

    printf("result %d", rc);
    if (rc) printf(" at 0x%04x (opcode 0x%02x)", in.err_at, nv_vb_rd08(&vb, in.err_at));
    printf("\nsteps %u, reads %u, writes %u (%d registers), delay %u us, conditions false %u\n",
           in.steps, in.reads, in.writes, rf.n, in.delay_us, in.cond_false);
    printf("unsupported %u (last at 0x%04x), PLL opcodes %u\n", in.unsupported, in.last_unsupported_at,
           in.pll_unimpl);
    printf("opcodes:\n");
    for (int op = 0; op < 256; op++)
        if (in.op_count[op]) printf("  0x%02x %-26s %u\n", op, nv_init_opname((uint8_t)op), in.op_count[op]);
    printf("writes by block (reg >> 16):\n");
    for (int b = 0; b < 256; b++) if (rf.blk_writes[b]) printf("  0x%02x0000 %u\n", b, rf.blk_writes[b]);
    return rc ? 1 : 0;
}
