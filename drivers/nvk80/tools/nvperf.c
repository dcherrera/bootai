/*
 * nvperf.c — print a VBIOS's performance tables (nv_pstate.c) from a ROM file: P-states, clock steps
 * with their voltages for a speedo and temperature, the regulator, its VID lines, the GPC PLL.
 * Nothing touches hardware.
 *
 *   nvperf [-s SPEEDO] [-t TEMP_C] VBIOS.rom
 */

#include "../nv_pstate.h"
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

static const char *dom_name(int d) {
    switch (d) {
    case NV_DOM_GPC: return "gpc";
    case NV_DOM_HUBK07: return "hubk07";
    case NV_DOM_ROP: return "rop";
    case NV_DOM_MEM: return "mem";
    case NV_DOM_HUBK06: return "hubk06";
    case NV_DOM_HUBK01: return "hubk01";
    case NV_DOM_VDEC: return "vdec";
    case NV_DOM_PMU: return "pmu";
    default: return "dom8";
    }
}

int main(int argc, char **argv) {
    int32_t speedo = -1, temp = 50;
    int a = 1;
    for (; a < argc && argv[a][0] == '-'; a++) {
        if (!strcmp(argv[a], "-s") && a + 1 < argc) speedo = (int32_t)strtol(argv[++a], 0, 0);
        else if (!strcmp(argv[a], "-t") && a + 1 < argc) temp = (int32_t)strtol(argv[++a], 0, 0);
        else break;
    }
    if (a >= argc) {
        fprintf(stderr, "usage: nvperf [-s SPEEDO] [-t TEMP_C] VBIOS.rom\n");
        return 2;
    }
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

    static nv_pstates ps;
    if (nv_pstates_read(&vb, &ps) != 0) { fprintf(stderr, "no perf table\n"); return 1; }
    for (int i = 0; i < ps.nperf; i++) {
        const nv_perf *p = &ps.perf[i];
        printf("P-state 0x%02x: voltage id %u, pcie %u\n   ", p->id, p->volt, p->pcie);
        for (int d = 0; d < NV_DOMS; d++) printf(" %s %u", dom_name(d), p->khz[d] / 1000);
        printf(" MHz\n");
        int nc = nv_cstate_count(&ps, p->id);
        for (int c = 0; c < nc; c++) {
            nv_cstate cs;
            if (nv_cstate_get(&ps, p->id, c, &cs) != 0) continue;
            printf("    cstate %2d: gpc %4u rop %4u hubk07 %4u hubk06 %4u MHz (SM %4u), volt id %2u",
                   c, cs.khz[NV_DOM_GPC] / 1000, cs.khz[NV_DOM_ROP] / 1000, cs.khz[NV_DOM_HUBK07] / 1000,
                   cs.khz[NV_DOM_HUBK06] / 1000, cs.khz[NV_DOM_GPC] / 2000, cs.volt);
            if (speedo >= 0) printf(" = %d uV", nv_volt_map(&ps, cs.volt, speedo, temp));
            printf("\n");
        }
    }
    const nv_volt *v = &ps.volt;
    printf("regulator: %s, %u..%u uV, base %u, step %d, vidmask 0x%02x%s\n",
           v->type == NV_VOLT_GPIO ? "GPIO VID" : v->type == NV_VOLT_PWM ? "PWM" : "none", v->min_uv, v->max_uv,
           v->base_uv, v->step_uv, v->vidmask, v->ranged ? ", ranged" : "");
    for (int b = 0; b < ps.nvid; b++)
        if (v->vidmask & (1u << b))
            printf("  VID bit %d: GPIO line %u, logic %u/%u\n", b, ps.vid[b].line, ps.vid[b].log0, ps.vid[b].log1);
    printf("vmap: %d entries, max0 id %u, max1 id %u", ps.nvmap, ps.vmap_max0, ps.vmap_max1);
    if (speedo >= 0) printf(" (max0 %d uV)", nv_volt_map(&ps, ps.vmap_max0, speedo, temp));
    printf("\n");
    nv_pll_limits l;
    if (nv_pll_limits_read(&vb, 0x137000, &l) == 0)
        printf("GPC PLL 0x137000: VBIOS refclk %u kHz, VCO %u..%u, input %u..%u, M %u..%u, N %u..%u, P %u..%u\n",
               l.refclk, l.vco_min, l.vco_max, l.in_min, l.in_max, l.m_min, l.m_max, l.n_min, l.n_max, l.p_min,
               l.p_max);
    return 0;
}
