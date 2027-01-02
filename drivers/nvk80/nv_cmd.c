/*
 * nv_cmd.c — the `gpu` commands (K80 Phase 0, read-only probing)
 *
 *   gpu                      list NVIDIA GPUs and the bridges above them
 *   gpu pci                  every PCI function: bridges with buses + windows, BARs (firmware resources)
 *   gpu host                 host bridge: TOLUD, ECAM window (where MMIO may go)
 *   gpu cfg N                the die's config space (256 bytes)
 *   gpu probe [N]            config space, BARs, windows, link; BAR0: chip id, straps, POST state
 *   gpu barsize [N]          size every BAR (config writes, restored; decode off meanwhile)
 *   gpu watch N MS           read-only: poll die N's id every ms for MS ms (<= 10000), print changes
 *   gpu map N ADDR           BAR0 of die N at ADDR: open the bridge windows, set BAR0, decode on
 *   gpu clocks [N]           PLL/divider registers and the clocks they give
 *   gpu vbios [N] [handle|prom]   read the VBIOS, walk its images, SHA-256
 *   gpu vbios N hex OFF LEN  hex of the image read last (LEN <= 65536)
 *   gpu rd N OFF [COUNT]     raw BAR0 dwords (COUNT <= 64)
 *   gpu decode N on          turn on memory decode on die N (only when the firmware left it off)
 *   gpu devinit N [parse|run [trace]]   the VBIOS init scripts (nv_devinit.c)
 *   gpu vram N [test [MB]]   VRAM size; PRAMIN pattern test (nv_vram.c)
 *   gpu pstate N             the VBIOS's P-states and clock steps, speedo, temperature, VID (nv_reclock.c)
 *   gpu clk N measure|boot   the SM clock timed by a kernel; back to the boot clocks
 *   gpu clk N set PSTATE [STEP]   a P-state's clock step (no STEP: the highest under the voltage cap)
 *   gpu ram N [pause|init|plan KHZ|set KHZ]   the GDDR5 memory clock (nv_ram_cmd.c)
 *   gpu reclock N [boot]     the fastest P-state (memory, then core), or back to boot
 */

#include "nv_internal.h"

static const char HEX[] = "0123456789abcdef";

void nv_put_hex(uint64_t v, int digits) {
    char b[17];
    if (digits < 1) digits = 1;
    if (digits > 16) digits = 16;
    for (int i = digits - 1; i >= 0; i--) {
        b[i] = HEX[v & 0xF];
        v >>= 4;
    }
    b[digits] = 0;
    nv_puts(b);
}

void nv_put_dec(uint64_t v) {
    char b[24];
    int n = 0;
    do {
        b[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && n < 23);
    char o[24];
    for (int i = 0; i < n; i++) o[i] = b[n - 1 - i];
    o[n] = 0;
    nv_puts(o);
}

void nv_put_size(uint64_t bytes) {
    /* no table of string pointers: the driver needs no relocations (make check-nvk80-got) */
    static const char unit[] = " KMGT";
    int k = 0;
    while (k < 4 && bytes >= 1024 && (bytes & 1023) == 0) {
        bytes >>= 10;
        k++;
    }
    nv_put_dec(bytes);
    char u[4] = { ' ', unit[k], 'B', 0 };
    if (k == 0) { u[1] = 'B'; u[2] = 0; }
    nv_puts(u);
}

void nv_put_bdf(const nv_pcidev *d) {
    nv_put_hex(d->bus, 2);
    nv_puts(":");
    nv_put_hex(d->dev, 2);
    nv_puts(".");
    nv_put_hex(d->fn, 1);
}

void nv_put_khz(uint32_t khz) {
    if (!khz) {
        nv_puts("off");
        return;
    }
    nv_put_dec(khz / 1000);
    nv_puts(".");
    nv_put_dec((khz % 1000) / 100);
    nv_puts(" MHz");
}

static void kv(const char *k, uint32_t v) {
    nv_puts(k);
    nv_puts("0x");
    nv_put_hex(v, 8);
}

/* ---- arguments ---- */

typedef struct { const char *w[8]; int len[8]; int n; } args_t;

static void split(const char *s, args_t *a) {
    a->n = 0;
    while (*s && a->n < 8) {
        while (*s == ' ') s++;
        if (!*s) break;
        a->w[a->n] = s;
        int l = 0;
        while (s[l] && s[l] != ' ') l++;
        a->len[a->n++] = l;
        s += l;
    }
}

static int is(const args_t *a, int i, const char *w) {
    if (i >= a->n) return 0;
    int l = 0;
    while (w[l]) l++;
    if (l != a->len[i]) return 0;
    for (int k = 0; k < l; k++)
        if (a->w[i][k] != w[k]) return 0;
    return 1;
}

static int num(const args_t *a, int i, uint64_t *out) {
    if (i >= a->n) return -1;
    const char *s = a->w[i];
    int l = a->len[i], k = 0, base = 10;
    uint64_t v = 0;
    if (l > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; k = 2; }
    if (k >= l) return -1;
    for (; k < l; k++) {
        char c = s[k];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = v * (uint64_t)base + (uint64_t)d;
    }
    *out = v;
    return 0;
}

/* die index from word i; -1 = all (word absent), -2 = bad */
static int die_arg(const args_t *a, int i) {
    uint64_t v;
    if (i >= a->n) return -1;
    if (num(a, i, &v) != 0 || v >= (uint64_t)g_nv.ngpu) {
        nv_puts("  gpu: no such die (run 'gpu' for the list)\r\n");
        return -2;
    }
    return (int)v;
}

/* ---- printing ---- */

static void put_id(const nv_pcidev *d) {
    nv_put_bdf(d);
    nv_puts(" [");
    nv_put_hex(d->vendor, 4);
    nv_puts(":");
    nv_put_hex(d->device, 4);
    nv_puts("]");
}

static void put_link(const nv_pcidev *d) {
    uint16_t cap = 0, sta = nv_link_status(d, &cap);
    if (!d->pcie_cap) {
        nv_puts("no PCIe cap");
        return;
    }
    nv_puts("x");
    nv_put_dec((sta >> 4) & 0x3F);
    nv_puts(" gen");
    nv_put_dec(sta & 0xF);
    nv_puts(" (cap x");
    nv_put_dec((cap >> 4) & 0x3F);
    nv_puts(" gen");
    nv_put_dec(cap & 0xF);
    nv_puts(")");
}

static void put_window(const char *name, uint64_t b, uint64_t l, int digits) {
    nv_puts(name);
    if (b > l) {
        nv_puts("closed");
        return;
    }
    nv_puts("0x");
    nv_put_hex(b, digits);
    nv_puts("-0x");
    nv_put_hex(l, digits);
}

static void put_bridge(const nv_pcidev *br) {
    nv_puts("      ");
    put_id(br);
    nv_puts(" bus ");
    nv_put_hex(br->sec, 2);
    nv_puts("-");
    nv_put_hex(br->sub, 2);
    nv_puts(" cmd 0x");
    nv_put_hex(br->command, 4);
    nv_puts(" link ");
    put_link(br);
    nv_puts("\r\n        ");
    put_window("mem ", br->mem_base, br->mem_limit, 8);
    put_window("  pref ", br->pf_base, br->pf_limit, br->pf_limit >> 32 ? 12 : 8);
    nv_puts("\r\n");
}

static void put_bar(int i, const nv_bar *x) {
    nv_puts("    BAR");
    nv_put_dec((uint64_t)i);
    if (x->is_io) nv_puts(" io    0x");
    else if (x->is_64) nv_puts(x->prefetch ? " mem64 pref 0x" : " mem64 0x");
    else nv_puts(x->prefetch ? " mem32 pref 0x" : " mem32 0x");
    nv_put_hex(x->base, x->is_64 ? 12 : 8);
    if (!x->is_io && x->base == 0) nv_puts(" (unassigned)");
    if (x->mute) nv_puts("  size: no answer while sized");
    if (x->stuck) nv_puts("  RESTORE FAILED (the die stopped answering): reboot to clear");
    if (x->size) {
        nv_puts("  size ");
        nv_put_size(x->size);
        nv_puts(" (read 0x");
        if (x->is_64) {
            nv_put_hex(x->probe_hi, 8);
            nv_puts("_");
        }
        nv_put_hex(x->probe_lo, 8);
        nv_puts(", settled in ");
        nv_put_dec(x->settle_us);
        nv_puts(" us)");
    }
    nv_puts("\r\n");
}

static void put_gpu_head(int n, const nv_gpu *g) {
    const nv_pcidev *d = &g_nv.d[g->dev];
    nv_puts("  gpu ");
    nv_put_dec((uint64_t)n);
    nv_puts(": ");
    put_id(d);
    nv_puts(d->vendor == NV_VENDOR && d->device == NV_DEV_K80 ? " Tesla K80 (GK210)" : "");
    nv_puts(" class ");
    nv_put_hex(d->class_rev >> 8, 6);
    nv_puts(" rev ");
    nv_put_hex(d->class_rev & 0xFF, 2);
    nv_puts(nv_has_handle(d->bus, d->dev, d->fn) ? "  handle: yes\r\n" : "  handle: NO\r\n");
}

static void put_gpu_bars(const nv_gpu *g) {
    for (int i = 0; i < 6; i++)   /* the upper half of a 64-bit BAR is not valid on its own */
        if (g->bar[i].valid) put_bar(i, &g->bar[i]);
    kv("    ROM  ", g->rom_bar);
    nv_puts(g->rom_bar & 1 ? " (enabled)\r\n" : " (disabled)\r\n");
}

static void cmd_list(void) {
    nv_scan();
    nv_puts("  gpu: ");
    nv_put_dec((uint64_t)g_nv.n);
    nv_puts(" PCI functions, ");
    nv_put_dec((uint64_t)g_nv.ngpu);
    nv_puts(" NVIDIA GPU(s)");
    nv_puts(g_nv.truncated ? " (scan truncated)\r\n" : "\r\n");
    for (int n = 0; n < g_nv.ngpu; n++) {
        const nv_gpu *g = &g_nv.gpu[n];
        put_gpu_head(n, g);
        nv_puts("    path:");
        for (int k = 0; k < g->npath; k++) {
            nv_puts(k ? " -> " : " ");
            nv_put_bdf(&g_nv.d[g->path[k]]);
        }
        nv_puts(g->npath ? "\r\n" : " root bus\r\n");
        const char *why = 0;
        int ok = nv_chip_ok(g, &why);
        kv("    BAR0 ", (uint32_t)g->bar[0].base);
        nv_puts(ok ? " reachable\r\n" : " NOT reachable: ");
        if (!ok) { nv_puts(why); nv_puts("\r\n"); }
    }
}

/* The BARs as programmed, then the firmware's resources (its own numbering) */
static void put_fw_bars(const nv_pcidev *d, int handle) {
    nv_bar bar[6];
    nv_decode_bars(d->bus, d->dev, d->fn, bar);
    for (int b = 0; b < 6; b++) {
        if (!bar[b].valid || bar[b].base == 0) continue;
        nv_puts("      BAR");
        nv_put_dec((uint64_t)b);
        nv_puts(bar[b].is_io ? " io   0x" : bar[b].prefetch ? " pref 0x" : " mem  0x");
        nv_put_hex(bar[b].base, bar[b].base >> 32 ? 12 : 8);
        nv_puts("\r\n");
    }
    for (int r = 0; handle && r < 6; r++) {
        uint64_t fb = 0, fl = 0;
        int io = 0;
        if (nv_handle_bar(d->bus, d->dev, d->fn, r, &fb, &fl, &io) != 0 || fl == 0) continue;
        nv_puts("      fw[");
        nv_put_dec((uint64_t)r);
        nv_puts(io ? "] io  0x" : "] mem 0x");
        nv_put_hex(fb, fb >> 32 ? 12 : 8);
        nv_puts(" len ");
        nv_put_size(fl);
        nv_puts("\r\n");
    }
}

static void cmd_host(void) {
    nv_host h;
    nv_host_read(&h);
    if (!h.intel) {
        nv_puts("  gpu: host bridge not recognised (not Intel)\r\n");
        return;
    }
    kv("  host: TOLUD ", h.tolud);
    nv_puts(" (RAM below, MMIO from here)\r\n");
    if (h.ecam_len) {
        nv_puts("  host: ECAM 0x");
        nv_put_hex(h.ecam_base, 8);
        nv_puts(" len ");
        nv_put_size(h.ecam_len);
        nv_puts("\r\n");
    } else {
        nv_puts("  host: ECAM off\r\n");
    }
}

static void cmd_map(int die, const args_t *a) {
    uint64_t addr;
    if (num(a, 2, &addr) != 0 || addr > 0xFFFFFFFFull) {
        nv_puts("  gpu: map N ADDR (32-bit, 16 MB aligned)\r\n");
        return;
    }
    const char *why = 0;
    if (nv_map_bar0(die, addr, &why) != 0) {
        nv_puts("  gpu: map refused: ");
        nv_puts(why);
        nv_puts("\r\n");
        return;
    }
    const nv_gpu *g = &g_nv.gpu[die];
    kv("  gpu: BAR0 of die ", (uint32_t)die);
    kv(" at ", (uint32_t)g->bar[0].base);
    nv_puts(nv_chip_ok(g, &why) ? ", reachable\r\n" : ", still NOT reachable: ");
    if (!nv_chip_ok(g, &why)) { nv_puts(why); nv_puts("\r\n"); }
}

static void cmd_pci(void) {
    nv_scan();
    for (int i = 0; i < g_nv.n; i++) {
        const nv_pcidev *d = &g_nv.d[i];
        nv_puts("  ");
        put_id(d);
        nv_puts(" class ");
        nv_put_hex(d->class_rev >> 8, 6);
        nv_puts(" cmd 0x");
        nv_put_hex(d->command, 4);
        if (d->hdr == 1) {
            nv_puts(" bridge bus ");
            nv_put_hex(d->sec, 2);
            nv_puts("-");
            nv_put_hex(d->sub, 2);
        }
        int handle = nv_has_handle(d->bus, d->dev, d->fn);
        nv_puts(handle ? "\r\n" : " (no handle)\r\n");
        if (d->hdr == 1) {
            nv_puts("      ");
            put_window("mem ", d->mem_base, d->mem_limit, 8);
            put_window("  pref ", d->pf_base, d->pf_limit, d->pf_limit >> 32 ? 12 : 8);
            nv_puts("\r\n");
            continue;
        }
        put_fw_bars(d, handle);
    }
    nv_puts("  gpu: ");
    nv_put_dec((uint64_t)g_nv.n);
    nv_puts(g_nv.truncated ? " PCI functions (scan truncated)\r\n" : " PCI functions\r\n");
}

static void cmd_cfg(int die) {
    const nv_pcidev *d = &g_nv.d[g_nv.gpu[die].dev];
    for (int off = 0; off < 256; off += 4) {
        if (off % 16 == 0) {
            nv_puts("    ");
            nv_put_hex((uint64_t)off, 2);
            nv_puts(":");
        }
        nv_puts(" ");
        nv_put_hex(nv_cfg_rd32(d->bus, d->dev, d->fn, off), 8);
        if (off % 16 == 12) nv_puts("\r\n");
    }
}

static void probe_one(int n) {
    nv_gpu *g = &g_nv.gpu[n];
    const nv_pcidev *d = &g_nv.d[g->dev];
    put_gpu_head(n, g);
    nv_puts("    bridges above (root first):\r\n");
    for (int k = 0; k < g->npath; k++)
        put_bridge(&g_nv.d[g->path[k]]);
    put_gpu_bars(g);
    if (nv_has_handle(d->bus, d->dev, d->fn)) {
        nv_puts("    firmware resources (its numbering):\r\n");
        put_fw_bars(d, 1);
    }
    nv_puts("    command 0x");
    nv_put_hex(d->command, 4);
    nv_puts(d->command & 2 ? " mem on" : " mem off");
    nv_puts(d->command & 1 ? ", io on" : ", io off");
    nv_puts(d->command & 4 ? ", master on" : ", master off");
    nv_puts("\r\n    link ");
    put_link(d);
    nv_puts("\r\n");

    const char *why = 0;
    if (!nv_chip_ok(g, &why)) {
        nv_puts("    BAR0 NOT reachable: ");
        nv_puts(why);
        nv_puts("\r\n");
        return;
    }
    nv_chipinfo ci;
    nv_chip_read(g, &ci);
    kv("    PMC_BOOT_0 ", ci.boot0);
    nv_puts(ci.boot0 == NV_BOOT0_GK210 ? " (GK210)" : ci.boot0 == 0xFFFFFFFFu ? " (no answer)" : "");
    nv_puts("  chipset 0x");
    nv_put_hex((ci.boot0 >> 20) & 0x1FF, 3);
    kv("\r\n    PMC_ENABLE ", ci.pmc_enable);
    kv("\r\n    PSTRAPS    ", ci.straps);
    nv_puts(": crystal ");
    nv_put_dec(ci.crystal_khz);
    nv_puts(" kHz, BAR1 strap [17:14] = ");
    nv_put_dec((uint64_t)ci.bar1_strap);
    nv_puts(ci.bar1_strap == 2 ? " (256 MB)" : "");
    nv_puts(ci.strap_override ? ", override set" : ", no override");
    kv("\r\n    0x2240c    ", ci.posted_reg);
    nv_puts(ci.posted ? ": devinit has run (POSTed)\r\n" : ": devinit NOT run (not POSTed)\r\n");
}

static void cmd_probe(int die) {
    nv_scan();
    if (g_nv.ngpu == 0) {
        nv_puts("  gpu: no NVIDIA GPU found\r\n");
        return;
    }
    for (int n = 0; n < g_nv.ngpu; n++)
        if (die < 0 || die == n) probe_one(n);
}

static void cmd_barsize(int die) {
    for (int n = 0; n < g_nv.ngpu; n++) {
        if (die >= 0 && die != n) continue;
        nv_gpu *g = &g_nv.gpu[n];
        for (int i = 0; i < 6; i++)
            if (g->bar[i].valid) nv_bar_size(g, i);
        put_gpu_head(n, g);
        put_gpu_bars(g);
    }
}

static const uint32_t CLK_REGS[] = {
    0x00e800, 0x00e804, 0x00e820, 0x00e824, 0x132000, 0x132004, 0x132020, 0x132024, 0x132030,
    0x137000, 0x137004, 0x137020, 0x137024, 0x137100, 0x137120, 0x137140, 0x137160, 0x1371d0,
    0x137250, 0x137254, 0x137258, 0x1373f4,
};

static void cmd_clocks(int die) {
    for (int n = 0; n < g_nv.ngpu; n++) {
        if (die >= 0 && die != n) continue;
        const nv_gpu *g = &g_nv.gpu[n];
        put_gpu_head(n, g);
        const char *why = 0;
        if (!nv_chip_ok(g, &why)) {
            nv_puts("    BAR0 NOT reachable: ");
            nv_puts(why);
            nv_puts("\r\n");
            continue;
        }
        uint32_t crystal = nv_crystal_khz(nv_rd32(g, NV_PSTRAPS));
        for (unsigned i = 0; i < sizeof(CLK_REGS) / sizeof(CLK_REGS[0]); i++) {
            nv_puts(i % 4 ? "  " : "    ");
            nv_put_hex(CLK_REGS[i], 6);
            nv_puts("=");
            nv_put_hex(nv_rd32(g, CLK_REGS[i]), 8);
            if (i % 4 == 3) nv_puts("\r\n");
        }
        nv_puts("\r\n");
        nv_clocks c;
        nv_clk_read(g, crystal, &c);
        nv_puts("    crystal ");  nv_put_khz(crystal);
        nv_puts("\r\n    mem     ");  nv_put_khz(c.mem);
        nv_puts("\r\n    gpc     ");  nv_put_khz(c.gpc);
        nv_puts("\r\n    rop     ");  nv_put_khz(c.rop);
        nv_puts("\r\n    hubk07  ");  nv_put_khz(c.hubk07);
        nv_puts("\r\n    hubk06  ");  nv_put_khz(c.hubk06);
        nv_puts("\r\n    hubk01  ");  nv_put_khz(c.hubk01);
        nv_puts("\r\n    pmu     ");  nv_put_khz(c.pmu);
        nv_puts("\r\n    vdec    ");  nv_put_khz(c.vdec);
        nv_puts("\r\n");
    }
}

/* the image read last, per die */
static uint8_t *g_rom_buf;
static nv_rom   g_rom;
static int      g_rom_die = -1;

static void put_rom(const nv_rom *r) {
    nv_puts("    source ");
    nv_puts(r->source);
    nv_puts(", read ");
    nv_put_dec(r->size);
    nv_puts(" bytes, chain ");
    nv_put_dec(r->used);
    nv_puts(" bytes in ");
    nv_put_dec((uint64_t)r->nimg);
    nv_puts(" image(s)\r\n");
    for (int i = 0; i < r->nimg; i++) {
        const nv_romimg *im = &r->img[i];
        nv_puts("    image ");
        nv_put_dec((uint64_t)i);
        kv(": at ", im->base);
        nv_puts(" size ");
        nv_put_dec(im->size);
        nv_puts(" type 0x");
        nv_put_hex(im->type, 2);
        nv_puts(im->type == 0 ? " (x86)" : im->type == 3 ? " (EFI)" : im->type == 0x70 ? " (NVIDIA)" : "");
        nv_puts(" [");
        nv_put_hex(im->vendor, 4);
        nv_puts(":");
        nv_put_hex(im->device, 4);
        nv_puts("] sum 0x");
        nv_put_hex(im->sum, 2);
        nv_puts(im->sum == 0 ? " ok" : "");
        nv_puts(im->last ? " last\r\n" : "\r\n");
    }
    if (r->bit_off) {
        kv("    BIT table at ", r->bit_off);
        nv_puts("\r\n");
    }
    if (r->have_version) {
        nv_puts("    VBIOS version ");
        for (int i = 0; i < 5; i++) {
            nv_put_hex(r->version[i], 2);
            if (i < 4) nv_puts(".");
        }
        nv_puts("\r\n");
    }
    nv_puts("    sha256 ");
    for (int i = 0; i < 32; i++) nv_put_hex(r->sha[i], 2);
    nv_puts("\r\n");
}

static void cmd_vbios(int die, const args_t *a, int wi) {
    nv_gpu *g = &g_nv.gpu[die];
    const nv_pcidev *d = &g_nv.d[g->dev];
    int want_prom = is(a, wi, "prom"), want_handle = is(a, wi, "handle");
    if (wi < a->n && !want_prom && !want_handle) {
        nv_puts("  gpu: vbios source is 'handle' or 'prom'\r\n");
        return;
    }
    put_gpu_head(die, g);

    const uint8_t *rom = 0;
    uint64_t rsz = 0;
    if (!want_prom && nv_handle_rom(d->bus, d->dev, d->fn, &rom, &rsz) == 0 && rom && rsz) {
        if (rsz > NV_ROM_MAX) rsz = NV_ROM_MAX;
        g_rom.source = "firmware PCI IO RomImage";
    } else if (want_handle) {
        nv_puts("    no ROM image on the PCI IO handle\r\n");
        return;
    } else {
        if (!g_rom_buf) g_rom_buf = nv_alloc(NV_ROM_MAX);
        if (!g_rom_buf) {
            nv_puts("    out of memory\r\n");
            return;
        }
        uint32_t got = 0;
        const char *why = 0;
        if (!nv_chip_ok(g, &why) || nv_rom_read_prom(g, g_rom_buf, NV_ROM_MAX, &got) != 0) {
            nv_puts("    PROM not readable: ");
            nv_puts(why ? why : "BAR0");
            nv_puts("\r\n");
            return;
        }
        rom = g_rom_buf;
        rsz = got;
        g_rom.source = "PROM (BAR0 + 0x300000)";
    }
    g_rom_die = -1;
    if (nv_rom_parse(rom, (uint32_t)rsz, &g_rom) != 0) {
        nv_puts("    no ROM image chain (no 55aa / PCIR); first bytes:");
        for (uint32_t i = 0; i < 16 && i < rsz; i++) {
            nv_puts(" ");
            nv_put_hex(rom[i], 2);
        }
        nv_puts("\r\n");
        return;
    }
    g_rom_die = die;
    put_rom(&g_rom);
}

static void cmd_vbios_hex(int die, const args_t *a, int wi) {
    uint64_t off, len;
    if (num(a, wi, &off) != 0 || num(a, wi + 1, &len) != 0 || len > 65536) {
        nv_puts("  gpu: vbios N hex OFF LEN (LEN <= 65536)\r\n");
        return;
    }
    if (g_rom_die != die) {
        nv_puts("  gpu: run 'gpu vbios N' first\r\n");
        return;
    }
    if (off > g_rom.used) off = g_rom.used;
    if (off + len > g_rom.used) len = g_rom.used - off;
    char line[2 * 32 + 2];   /* one console write per 32 bytes: the console is slow */
    int n = 0;
    for (uint64_t i = 0; i < len; i++) {
        uint8_t v = g_rom.data[off + i];
        line[n++] = HEX[v >> 4];
        line[n++] = HEX[v & 0xF];
        if ((i & 31) == 31 || i + 1 == len) {
            line[n++] = '\n';
            line[n] = 0;
            nv_puts(line);
            n = 0;
        }
    }
}

static void cmd_rd(int die, const args_t *a) {
    uint64_t off, cnt = 1;
    if (num(a, 2, &off) != 0 || (a->n > 3 && num(a, 3, &cnt) != 0) || cnt == 0 || cnt > 64 ||
        (off & 3) || off >= 0x01000000u) {
        nv_puts("  gpu: rd N OFF [COUNT] (OFF dword-aligned, < 16 MB, COUNT <= 64)\r\n");
        return;
    }
    const char *why = 0;
    if (!nv_chip_ok(&g_nv.gpu[die], &why)) {
        nv_puts("  gpu: BAR0 NOT reachable: ");
        nv_puts(why);
        nv_puts("\r\n");
        return;
    }
    for (uint64_t i = 0; i < cnt; i++) {
        uint32_t o = (uint32_t)(off + i * 4);
        if (o >= 0x01000000u) break;
        nv_puts(i % 4 ? "  " : "    ");
        nv_put_hex(o, 6);
        nv_puts("=");
        nv_put_hex(nv_rd32(&g_nv.gpu[die], o), 8);
        if (i % 4 == 3 || i + 1 == cnt) nv_puts("\r\n");
    }
}

static void cmd_decode(int die) {
    nv_pcidev *d = &g_nv.d[g_nv.gpu[die].dev];
    uint32_t v = nv_cfg_rd32(d->bus, d->dev, d->fn, 0x04) & 0xFFFFu;
    if (v & 2) {
        nv_puts("  gpu: memory decode is already on\r\n");
        return;
    }
    uint32_t t = 0;
    int rc = nv_cfg_write(d->bus, d->dev, d->fn, 0x04, v | 2, 0x2, &t);
    if (rc != 0) nv_puts(rc == -3 ? "  gpu: the die did not take it\r\n" : "  gpu: the die stopped answering\r\n");
    d->command = (uint16_t)nv_cfg_rd32(d->bus, d->dev, d->fn, 0x04);
    nv_puts("  gpu: command 0x");
    nv_put_hex(v, 4);
    nv_puts(" -> 0x");
    nv_put_hex(d->command, 4);
    nv_puts("\r\n");
}

int nv_cmd(const char *s) {
    args_t a;
    split(s ? s : "", &a);
    if (a.n == 0 || is(&a, 0, "list")) {
        cmd_list();
        return 0;
    }
    if (is(&a, 0, "pci")) {
        cmd_pci();
        return 0;
    }
    if (is(&a, 0, "host")) {
        cmd_host();
        return 0;
    }
    if (g_nv.n == 0)
        nv_scan();
    int die = die_arg(&a, 1);
    if (die == -2) return 0;

    if (is(&a, 0, "probe")) {
        cmd_probe(die);
        return 0;
    }
    if (is(&a, 0, "barsize")) {
        nv_scan();
        cmd_barsize(die);
        return 0;
    }
    if (is(&a, 0, "watch") && die >= 0) {
        uint64_t ms = 1000;
        if (a.n > 2 && (num(&a, 2, &ms) != 0 || ms == 0 || ms > 10000)) {
            nv_puts("  gpu: watch N MS (1..10000)\r\n");
            return 0;
        }
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_watch(&g_nv.gpu[die], (uint32_t)ms);
        return 0;
    }
    if (is(&a, 0, "map") && die >= 0) {
        cmd_map(die, &a);
        return 0;
    }
    if (is(&a, 0, "clocks")) {
        cmd_clocks(die);
        return 0;
    }
    if (is(&a, 0, "clk") && die >= 0 && a.n == 3 && is(&a, 2, "measure")) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_clk_measure(die);
        return 0;
    }
    if (is(&a, 0, "clk") && die >= 0 && a.n == 3 && is(&a, 2, "boot")) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_clk_set(die, 1, 0, 0);
        return 0;
    }
    if (is(&a, 0, "clk") && die >= 0 && (a.n == 4 || a.n == 5) && is(&a, 2, "set")) {
        uint64_t ps, cs = 0;
        if (num(&a, 3, &ps) != 0 || ps > 0xff || (a.n == 5 && (num(&a, 4, &cs) != 0 || cs > 63))) {
            nv_puts("  gpu: clk N set PSTATE [STEP]   (gpu pstate N lists them; no STEP = the highest under the cap)\r\n");
            return 0;
        }
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_clk_set(die, 0, (uint32_t)ps, a.n == 5 ? (int)cs : -1);
        return 0;
    }
    if (is(&a, 0, "ram") && die >= 0 && (a.n == 2 || (a.n == 3 && (is(&a, 2, "pause") || is(&a, 2, "init"))) ||
                                          (a.n == 4 && (is(&a, 2, "plan") || is(&a, 2, "set"))) ||
                                          (a.n == 6 && is(&a, 2, "set") && is(&a, 4, "stop")))) {
        uint64_t khz = 0, stop = 0;
        if (a.n == 6 && (num(&a, 5, &stop) != 0 || stop == 0 || stop > NV_MX_MAX_OPS)) {
            nv_puts("  gpu: ram N set KHZ stop K   (bring-up: the first K ops, then the leave)\r\n");
            return 0;
        }
        nv_ram_stop_at = (int)stop;
        if (a.n >= 4 && (num(&a, 3, &khz) != 0 || khz < 100000 || khz > 4000000)) {
            nv_ram_stop_at = 0;
            nv_puts("  gpu: ram N plan|set KHZ   (100000..4000000, e.g. 2505000)\r\n");
            return 0;
        }
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_ram(die, a.n == 2 ? "" : is(&a, 2, "pause") ? "pause" : is(&a, 2, "init") ? "init" : is(&a, 2, "plan") ? "plan" : "set",
                   (uint32_t)khz);
        return 0;
    }
    if (is(&a, 0, "reclock") && die >= 0 && (a.n == 2 || (a.n == 3 && is(&a, 2, "boot")))) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_reclock(die, a.n == 3);
        return 0;
    }
    if (is(&a, 0, "pstate") && die >= 0 && a.n == 2) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_pstate(die);
        return 0;
    }
    if (is(&a, 0, "vbios")) {
        if (die < 0) die = 0;
        if (die >= g_nv.ngpu) {
            nv_puts("  gpu: no NVIDIA GPU found\r\n");
            return 0;
        }
        if (is(&a, 2, "hex")) cmd_vbios_hex(die, &a, 3);
        else cmd_vbios(die, &a, 2);
        return 0;
    }
    if (is(&a, 0, "cfg") && die >= 0) {
        cmd_cfg(die);
        return 0;
    }
    if (is(&a, 0, "rd") && die >= 0) {
        cmd_rd(die, &a);
        return 0;
    }
    if (is(&a, 0, "decode") && die >= 0 && is(&a, 2, "on")) {
        cmd_decode(die);
        return 0;
    }
    if (is(&a, 0, "wr") && die >= 0) {
        uint64_t off, val;
        if (num(&a, 2, &off) != 0 || num(&a, 3, &val) != 0 || (off & 3) || off >= 0x01000000u ||
            val > 0xFFFFFFFFu) {
            nv_puts("  gpu: wr N OFF VAL (OFF dword-aligned, < 16 MB)\r\n");
            return 0;
        }
        nv_cmd_wr(die, (uint32_t)off, (uint32_t)val);
        return 0;
    }
    if (is(&a, 0, "gr") && die >= 0 && a.n == 3 && (is(&a, 2, "ctx") || is(&a, 2, "compute"))) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_grctx(die, is(&a, 2, "compute"));
        return 0;
    }
    if (is(&a, 0, "gr") && die >= 0 && (a.n == 4 || a.n == 6) && is(&a, 2, "mvpatch")) {
        uint64_t kk, lo = 0x001c003cu, hi = 0x18000000u;   /* default: exit */
        if (num(&a, 3, &kk) != 0 || kk > 400 || (a.n == 6 && (num(&a, 4, &lo) != 0 || num(&a, 5, &hi) != 0)) ||
            lo > 0xffffffffu || hi > 0xffffffffu) {
            nv_puts("  gpu: gr N mvpatch K [LO HI]   (debug; default word: exit; K 0 = off)\r\n");
            return 0;
        }
        nv_mv_patch(die, (uint32_t)kk, (uint32_t)lo, (uint32_t)hi);
        return 0;
    }
    if (is(&a, 0, "gr") && die >= 0 && a.n >= 3 && a.n <= 5 && is(&a, 2, "kernel")) {
        uint64_t nl = 1;
        int one = a.n == 5 && is(&a, 4, "oneword");
        if ((a.n >= 4 && (num(&a, 3, &nl) != 0 || nl < 1 || nl > NV_KLAUNCH_MAX)) || (a.n == 5 && !one)) {
            nv_puts("  gpu: gr N kernel [LAUNCHES 1..16 [oneword]]\r\n");
            return 0;
        }
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_kernel(die, (uint32_t)nl, one);
        return 0;
    }
    if (is(&a, 0, "gr") && die >= 0 && (a.n == 2 || is(&a, 2, "on") || is(&a, 2, "off") || is(&a, 2, "reset") || is(&a, 2, "pgob"))) {
        nv_cmd_gr(die, a.n > 2 ? a.w[2] : "");
        return 0;
    }
    if (is(&a, 0, "ring") && die >= 0 && (a.n == 2 || is(&a, 2, "start"))) {
        nv_cmd_ring(die, a.n > 2);
        return 0;
    }
    if (is(&a, 0, "devinit") && die >= 0 &&
        (a.n == 2 || (a.n == 3 && (is(&a, 2, "parse") || is(&a, 2, "run"))) ||
         (a.n == 4 && is(&a, 2, "run") && is(&a, 3, "trace")))) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_devinit(die, a.n > 2 ? a.w[2] : "");
        return 0;
    }
    if (is(&a, 0, "vram") && die >= 0 && (a.n == 2 || (is(&a, 2, "test") && a.n <= 4))) {
        uint64_t mb = 4;
        if (a.n == 4 && (num(&a, 3, &mb) != 0 || mb > 0x10000u)) {
            nv_puts("  gpu: vram N test [MB] (dense MB, default 4)\r\n");
            return 0;
        }
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_vram(die, a.n > 2, (uint32_t)mb);
        return 0;
    }
    if (is(&a, 0, "mmu") && die >= 0 && a.n == 2) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_mmu(die);
        return 0;
    }
    if (is(&a, 0, "fifo") && die >= 0 && (a.n == 2 || is(&a, 2, "init") || is(&a, 2, "test"))) {
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_fifo(die, a.n > 2 ? a.w[2] : "");
        return 0;
    }
    if (is(&a, 0, "ce") && die >= 0 && (is(&a, 2, "test") || is(&a, 2, "vram")) && a.n <= 4) {
        uint64_t mb = 0;
        if (a.n == 4 && (num(&a, 3, &mb) != 0 || mb == 0 || mb > 0x10000u)) {
            nv_puts("  gpu: ce N test|vram [MB]\r\n");
            return 0;
        }
        put_gpu_head(die, &g_nv.gpu[die]);
        nv_cmd_ce(die, a.w[2], (uint32_t)mb);
        return 0;
    }
    if (is(&a, 0, "falcon") && die >= 0 && (a.n == 2 || is(&a, 2, "probe") || is(&a, 2, "ctxctl"))) {
        nv_cmd_falcon(die, a.n > 2 ? a.w[2] : "");
        return 0;
    }
    if (is(&a, 0, "falcon") && die >= 0 && is(&a, 2, "dump")) {
        uint64_t gpc = 0, off, cnt;
        int fecs = is(&a, 3, "fecs");
        int ok = fecs || (a.n > 3 && a.len[3] > 3 && a.w[3][0] == 'g' && a.w[3][1] == 'p' &&
                          a.w[3][2] == 'c');
        if (ok && !fecs) {
            args_t t = a;
            t.w[3] += 3;
            t.len[3] -= 3;
            ok = num(&t, 3, &gpc) == 0 && gpc < NV_MAX_GPC;
        }
        if (!ok || !(is(&a, 4, "imem") || is(&a, 4, "dmem")) || num(&a, 5, &off) != 0 ||
            num(&a, 6, &cnt) != 0) {
            nv_puts("  gpu: falcon N dump fecs|gpcI imem|dmem OFF COUNT\r\n");
            return 0;
        }
        nv_cmd_fal_dump(die, fecs ? NV_FECS : NV_GPCCS(gpc), is(&a, 4, "imem"), (uint32_t)off,
                        (uint32_t)cnt);
        return 0;
    }
    nv_puts("  usage: gpu | gpu pci | gpu host | gpu probe|barsize|clocks [N]\r\n"
            "         gpu watch N MS | gpu map N ADDR | gpu vbios [N] [handle|prom] | gpu vbios N hex OFF LEN\r\n"
            "         gpu cfg N | gpu rd N OFF [COUNT] | gpu decode N on\r\n"
            "         gpu wr N OFF VAL | gpu gr N [on|off|reset|pgob] | gpu ring N [start] | gpu falcon N [probe|ctxctl]\r\n"
            "         gpu falcon N dump fecs|gpcI imem|dmem OFF COUNT\r\n"
            "         gpu devinit N [parse|run [trace]] | gpu vram N [test [MB]]\r\n"
            "         gpu pstate N | gpu clk N measure|boot | gpu clk N set PSTATE [STEP]\r\n"
            "         gpu ram N [pause|init] | gpu ram N plan|set KHZ | gpu reclock N [boot]\r\n"
            "         gpu mmu N | gpu fifo N [init|test] | gpu ce N test|vram [MB] | gpu gr N ctx|compute|kernel [LAUNCHES [oneword]]\r\n");
    return -1;
}
