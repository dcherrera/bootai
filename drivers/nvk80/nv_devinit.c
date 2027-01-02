/*
 * nv_devinit.c — devinit on a die: read its VBIOS from the PROM, run the init scripts (nv_init.c)
 *
 *   gpu devinit N            POST state (0x2240c), PMC_ENABLE
 *   gpu devinit N parse      walk every script without running it: opcodes counted, nothing touched
 *   gpu devinit N run [trace]   run them on the die (nouveau nvbios_post order); trace = every opcode
 *
 * What nouveau's gf100 devinit does for an un-POSTed Kepler (preinit: POSTed = 0x2240c bit 1; post:
 * nvbios_post). The writes go where the die's own VBIOS says, not through nv_wr_allowed; the only
 * refusals are the die's own PCI identity in the config mirror (BARs, command, ROM BAR) and the
 * PROM, so a script can never move BAR0 away from us. Run once per boot: nouveau warns that running
 * the scripts twice can hurt, so a POSTed die is refused.
 */

#include "nv_internal.h"
#include "nv_init.h"

#define NV_PCI_MIRROR 0x088000u

int nv_devinit_wr_ok(uint32_t off) {
    if (off >= 0x01000000u || (off & 3)) return 0;
    if (off >= NV_PCI_MIRROR + 0x04 && off < NV_PCI_MIRROR + 0x28) return 0;   /* command .. BAR5 */
    if (off == NV_PCI_MIRROR + 0x30) return 0;                                 /* ROM BAR */
    if (off >= NV_PROM && off < NV_PROM + 0x100000u) return 0;
    return 1;
}

typedef struct {
    const nv_gpu *g;
    uint32_t refused, first_refused;
} dv_ctx;

static uint32_t dv_rd(void *c, uint32_t reg) {
    return nv_rd32(((dv_ctx *)c)->g, reg);
}

static void dv_wr(void *c, uint32_t reg, uint32_t v) {
    dv_ctx *x = c;
    if (!nv_devinit_wr_ok(reg) || !nv_chip_ok(x->g, 0)) {
        if (!x->refused++) x->first_refused = reg;
        return;
    }
    nv_phys_wr32(x->g->bar[0].base + reg, v);
}

static void dv_delay(void *c, uint32_t us) {
    (void)c;
    nv_stall_us(us);
}

static void dv_trace(void *c, const char *line) {
    (void)c;
    nv_puts("    ");
    nv_puts(line);
    nv_puts("\r\n");
}

static uint8_t *g_dv_buf;

/* The die's own VBIOS from its PROM, split into images, as the scripts address it, into *buf
 * (NV_ROM_MAX bytes, allocated on the first call). Also the reclock's (nv_reclock.c). */
int nv_vbios_load(const nv_gpu *g, uint8_t **buf, nv_rom *rom, nv_vbios *vb) {
    if (!*buf) *buf = nv_alloc(NV_ROM_MAX);
    uint8_t *b = *buf;
    if (!b) {
        nv_puts("    out of memory\r\n");
        return -1;
    }
    uint32_t got = 0;
    rom->source = "PROM";
    if (nv_rom_read_prom(g, b, NV_ROM_MAX, &got) != 0 || nv_rom_parse(b, got, rom) != 0) {
        nv_puts("    VBIOS: no image chain in the PROM\r\n");
        return -1;
    }
    uint32_t imaged = 0;
    for (int i = 1; i < rom->nimg; i++)
        if (rom->img[i].type == 0xe0) { imaged = rom->img[i].base; break; }
    nv_vbios_set(vb, b, rom->used, rom->img[0].size, imaged, rom->bit_off);
    nv_puts("    VBIOS ");
    for (int i = 0; i < 5; i++) {
        nv_put_hex(rom->version[i], 2);
        if (i < 4) nv_puts(".");
    }
    nv_puts(", ");
    nv_put_dec(rom->used);
    nv_puts(" bytes, sha256 ");
    for (int i = 0; i < 4; i++) nv_put_hex(rom->sha[i], 2);
    nv_puts("..");
    uint16_t len = 0;
    if (!nv_init_table(vb, &len)) {
        nv_puts(", no BIT 'I' init table\r\n");
        return -1;
    }
    nv_puts(", ramcfg ");
    nv_put_dec(nv_ramcfg_count(vb));
    nv_puts("\r\n");
    return 0;
}

static void put_state(const nv_gpu *g) {
    nv_chipinfo ci;
    nv_chip_read(g, &ci);
    nv_puts("    POSTed ");
    nv_puts(ci.posted ? "yes" : "no");
    nv_puts(" (0x2240c 0x");
    nv_put_hex(ci.posted_reg, 8);
    nv_puts("), PMC_ENABLE 0x");
    nv_put_hex(ci.pmc_enable, 8);
    nv_puts("\r\n");
}

static void put_counts(const nv_init *in, const dv_ctx *x) {
    nv_puts("    result ");
    nv_puts(in->err == NV_INIT_OK ? "ok" : in->err == NV_INIT_EUNKNOWN ? "unknown opcode" :
            in->err == NV_INIT_ESTEPS ? "too many steps" : in->err == NV_INIT_ENEST ? "nested too deep" :
            "no init table");
    if (in->err) {
        nv_puts(" at 0x");
        nv_put_hex(in->err_at, 4);
    }
    nv_puts(": steps ");
    nv_put_dec(in->steps);
    nv_puts(", reads ");
    nv_put_dec(in->reads);
    nv_puts(", writes ");
    nv_put_dec(in->writes);
    if (x) {
        nv_puts(" (refused ");
        nv_put_dec(x->refused);
        if (x->refused) {
            nv_puts(", first 0x");
            nv_put_hex(x->first_refused, 6);
        }
        nv_puts(")");
    }
    nv_puts(", waited ");
    nv_put_dec(in->delay_us / 1000u);
    nv_puts(" ms, conditions false ");
    nv_put_dec(in->cond_false);
    nv_puts("\r\n    not done (no such bus on this die): ");
    nv_put_dec(in->unsupported);
    for (int i = 0; i < in->nunsup; i++) {
        nv_puts(i ? ", " : " at ");
        nv_put_hex(in->unsup_at[i], 4);
        nv_puts(" ");
        nv_puts(nv_init_opname(nv_vb_rd08(in->vb, in->unsup_at[i])));
    }
    nv_puts("\r\n    opcodes:");
    int k = 0;
    for (int op = 0; op < 256; op++) {
        if (!in->op_count[op]) continue;
        nv_puts((k++ % 6) ? "  " : "\r\n     ");
        nv_put_hex((uint64_t)op, 2);
        nv_puts("x");
        nv_put_dec(in->op_count[op]);
    }
    nv_puts("\r\n");
}

static nv_init g_in;   /* 1 KB of counters: not on the stack */

void nv_cmd_devinit(int die, const char *op) {
    nv_gpu *g = &g_nv.gpu[die];
    const char *why = 0;
    if (!nv_chip_ok(g, &why)) {
        nv_puts("    BAR0: ");
        nv_puts(why);
        nv_puts(" (gpu map first)\r\n");
        return;
    }
    int parse = op[0] == 'p', run = op[0] == 'r';
    int trace = run && op[3] == ' ' && op[4] == 't';
    put_state(g);
    if (!parse && !run) return;

    nv_chipinfo ci;
    nv_chip_read(g, &ci);
    if (run && ci.posted) {
        nv_puts("    already POSTed: the scripts run once per boot (reboot to run them again)\r\n");
        return;
    }
    nv_rom rom;
    nv_vbios vb;
    if (nv_vbios_load(g, &g_dv_buf, &rom, &vb) != 0) return;

    dv_ctx x = { .g = g };
    /* One store per pointer: gcc -O3 would pair adjacent pointer stores into a load from a
     * constant pool of absolute addresses, which a host that applies no relocations can't use (make check-nvk80-got). */
    nv_init_ops ops = { .ctx = &x };
    ops.rd32 = dv_rd;
    __asm__ volatile("" ::: "memory");
    ops.wr32 = dv_wr;
    __asm__ volatile("" ::: "memory");
    ops.delay_us = dv_delay;
    __asm__ volatile("" ::: "memory");
    ops.trace = dv_trace;
    nv_init_begin(&g_in, &vb, &ops, run);
    g_in.trace = trace;
    if (run) nv_puts("    running the init scripts\r\n");
    nv_init_post(&g_in);
    put_counts(&g_in, run ? &x : 0);
    if (run) put_state(g);
}
