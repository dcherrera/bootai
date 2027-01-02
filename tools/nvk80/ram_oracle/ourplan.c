/* our port's plan (nv_ram.c) on a VBIOS file + register snapshot, through the test fake, printed as the oracle prints */
#include "../../../drivers/nvk80/tests/fake_nv.h"
#include "../../../drivers/nvk80/nv_ram.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int nv_ram_ctor(nv_ram *r, const nv_gpu *g, const nv_vbios *vb, uint32_t crystal, const char **why);
int nv_ram_calc(nv_ram *r, uint32_t cur_khz, uint32_t khz);
int nv_ram_prog(nv_ram *r, int exec, int *timeouts);
void nv_ram_tidy(nv_ram *r);
static nv_ram R;
int main(int argc, char **argv) {
    static uint8_t rom[NV_ROM_MAX];
    FILE *f = fopen(argv[1], "rb"); uint32_t n = (uint32_t)fread(rom, 1, sizeof rom, f); fclose(f);
    fake_k80_board();
    FILE *rf = fopen(argv[2], "r"); unsigned a, v; while (fscanf(rf, "%x %x", &a, &v) == 2) fake_set_reg(0, a, v); fclose(rf);
    nv_scan();
    nv_rom ro; ro.source = "f"; nv_rom_parse(rom, n, &ro);
    uint32_t imaged = 0; for (int i = 1; i < ro.nimg; i++) if (ro.img[i].type == 0xe0) { imaged = ro.img[i].base; break; }
    static nv_vbios vb; nv_vbios_set(&vb, rom, n, ro.img[0].size, imaged, ro.bit_off);
    const char *why = "";
    int rc = nv_ram_ctor(&R, &g_nv.gpu[0], &vb, 27000, &why);
    printf("ctor %d %s: parts %u pmask %x pnuts %x cfgs %d mv %d 2e %d\n", rc, rc ? why : "", R.parts, R.pmask, R.pnuts, R.ncfg, R.have_mv, R.have_2e);
    for (int i = 0; i < R.ncfg; i++) printf("  cfg %d: %u-%u MHz timing %u\n", i, R.cfg[i].bios.rammap_min, R.cfg[i].bios.rammap_max, R.cfg[i].bios.ramcfg_timing);
    uint32_t cur = (uint32_t)strtoul(argv[3], 0, 0), khz = (uint32_t)strtoul(argv[4], 0, 0);
    for (int pass = 0; pass < 4; pass++) {
        rc = nv_ram_calc(&R, cur, khz);
        printf("== calc pass %d: %d\n", pass, rc);
        if (rc) break;
        printf("== memx script, %d ops\n", R.nops);
        for (int i = 0; i < R.nops; i++) {
            nv_mx_op *o = &R.ops[i];
            switch (o->op) {
            case NV_MX_WR: printf("M  wr %06x %08x\n", o->a, o->b); fake_set_reg(0, o->a, o->b); break;
            case NV_MX_WAIT: printf("M  wait %06x & %08x == %08x, %u ns\n", o->a, o->b, o->c, o->d); break;
            case NV_MX_NSEC: printf("M  nsec %u\n", o->a); break;
            case NV_MX_ENTER: printf("M  enter\n"); break;
            default: printf("M  leave\n"); break;
            }
        }
        int to; rc = nv_ram_prog(&R, argc > 5, &to);
        if (argc > 5) { printf("   exec timeouts %d; prog_0:", to); const unsigned p0[] = { 0x10f468, 0x10f420, 0x10f430, 0x10f400, 0x10f410, 0x10f440, 0x10f444 }; for (int k = 0; k < 7; k++) printf(" %x=%08x", p0[k], fake_get_reg(0, p0[k])); printf("\n"); }
        printf("== prog pass %d: %d\n", pass, rc);
        if (rc <= 0) break;
    }
    nv_ram_tidy(&R);
    return 0;
}
