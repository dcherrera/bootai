/*
 * nv_map.c — give a die's BAR0 an address when the firmware left it unassigned
 *
 * Config space only: the memory windows of the bridges above the die, the die's
 * BAR0 and the memory-decode bits. The die's own registers are not written.
 * The address must be free: above TOLUD, below the APIC/flash region, outside
 * the ECAM window, every firmware-known BAR (EFI GetBarAttributes) and every
 * other bridge's window. A reboot undoes it.
 */

#include "nv_internal.h"

#define BAR0_LEN   0x01000000u
#define HIGH_FIXED 0xFEC00000u   /* IOAPIC, HPET, LAPIC, flash up to 4 GB */
#define NO_HANDLE_GUESS 0x01000000u   /* a programmed BAR of unknown size: assume 16 MB */

void nv_host_read(nv_host *h) {
    h->intel = 0;
    h->tolud = 0;
    h->ecam_base = h->ecam_len = 0;
    if ((nv_cfg_rd32(0, 0, 0, 0x00) & 0xFFFF) != 0x8086 || (nv_cfg_rd32(0, 0, 0, 0x08) >> 8) != 0x060000)
        return;
    h->intel = 1;   /* Sandy/Ivy Bridge and later host bridge layout */
    h->tolud = nv_cfg_rd32(0, 0, 0, 0xBC) & 0xFFF00000u;
    uint64_t px = nv_cfg_rd32(0, 0, 0, 0x60) | ((uint64_t)nv_cfg_rd32(0, 0, 0, 0x64) << 32);
    if (px & 1) {
        static const uint32_t mb[4] = { 256, 128, 64, 0 };
        h->ecam_len  = (uint64_t)mb[(px >> 1) & 3] << 20;
        h->ecam_base = px & 0x7FFC000000ull;
    }
}

static int overlap(uint64_t a, uint64_t alen, uint64_t b, uint64_t blen) {
    return alen && blen && a < b + blen && b < a + alen;
}

static int on_path(const nv_gpu *g, int idx) {
    if (idx == g->dev) return 1;
    for (int k = 0; k < g->npath; k++)
        if (g->path[k] == idx) return 1;
    return 0;
}

/* Is [a, a+len) used by anything other than die g, the bridges above it and
 * (when widening bridge `under`'s window) whatever sits below that bridge? */
static const char *busy(const nv_gpu *g, uint64_t a, uint64_t len, const nv_pcidev *under) {
    for (int i = 0; i < g_nv.n; i++) {
        const nv_pcidev *d = &g_nv.d[i];
        if (on_path(g, i)) continue;
        if (under && d->bus >= under->sec && d->bus <= under->sub) continue;
        if (d->hdr == 1) {
            if (d->mem_base <= d->mem_limit &&
                overlap(a, len, d->mem_base, d->mem_limit - d->mem_base + 1))
                return "overlaps another bridge's memory window";
            if (d->pf_base <= d->pf_limit &&
                overlap(a, len, d->pf_base, d->pf_limit - d->pf_base + 1))
                return "overlaps another bridge's prefetchable window";
            continue;
        }
        if (nv_has_handle(d->bus, d->dev, d->fn)) {
            for (int r = 0; r < 6; r++) {
                uint64_t fb = 0, fl = 0;
                int io = 0;
                if (nv_handle_bar(d->bus, d->dev, d->fn, r, &fb, &fl, &io) == 0 && !io && fb &&
                    overlap(a, len, fb, fl))
                    return "overlaps a device BAR (firmware resource)";
            }
        }
        nv_bar bar[6];   /* the BARs as programmed too: firmware resources can be incomplete */
        nv_decode_bars(d->bus, d->dev, d->fn, bar);
        for (int b = 0; b < 6; b++)
            if (bar[b].valid && !bar[b].is_io && bar[b].base &&
                overlap(a, len, bar[b].base, NO_HANDLE_GUESS))
                return "too close to a programmed device BAR";
    }
    return 0;
}

static int set_mem_window(const nv_pcidev *br, uint64_t base, uint64_t limit) {
    uint32_t v = (uint32_t)((base >> 16) & 0xFFF0u) | (uint32_t)(((limit >> 16) & 0xFFF0u) << 16);
    return nv_cfg_write(br->bus, br->dev, br->fn, 0x20, v, 0xFFF0FFF0u, 0);
}

static int mem_on(const nv_pcidev *d) {
    uint32_t c = nv_cfg_rd32(d->bus, d->dev, d->fn, 0x04) & 0xFFFFu;
    return (c & 2) ? 0 : nv_cfg_write(d->bus, d->dev, d->fn, 0x04, c | 2, 0x2, 0);
}

int nv_map_bar0(int n, uint64_t addr, const char **why) {
    if (n < 0 || n >= g_nv.ngpu) { *why = "no such die"; return -1; }
    const nv_gpu *g = &g_nv.gpu[n];
    if (addr & (BAR0_LEN - 1)) { *why = "ADDR must be 16 MB aligned"; return -1; }
    if (g->bar[0].is_io || g->bar[0].is_64) { *why = "BAR0 is not a 32-bit memory BAR"; return -1; }
    if (g->bar[0].base) { *why = "BAR0 is already assigned"; return -1; }
    nv_host h;
    nv_host_read(&h);
    if (!h.intel) { *why = "unknown host bridge: can't tell RAM from MMIO"; return -1; }
    if (addr < h.tolud) { *why = "below TOLUD: that is RAM"; return -1; }
    if (addr + BAR0_LEN > HIGH_FIXED) { *why = "overlaps the APIC/flash region"; return -1; }
    if (overlap(addr, BAR0_LEN, h.ecam_base, h.ecam_len)) { *why = "overlaps the ECAM window"; return -1; }
    const char *b = busy(g, addr, BAR0_LEN, 0);
    if (b) { *why = b; return -1; }

    uint64_t lim = addr + BAR0_LEN - 1;
    for (int k = 0; k < g->npath; k++) {   /* root first: each window covers its own and the new range */
        const nv_pcidev *br = &g_nv.d[g->path[k]];
        uint64_t nb = addr, nl = lim;
        if (br->mem_base <= br->mem_limit) {
            if (br->mem_base < nb) nb = br->mem_base;
            if (br->mem_limit > nl) nl = br->mem_limit;
            if ((b = busy(g, nb, nl - nb + 1, br)) != 0) { *why = "widening a bridge window would overlap"; return -1; }
        }
        if (set_mem_window(br, nb, nl) != 0 || mem_on(br) != 0) {
            *why = "a bridge did not take its window";
            nv_scan();
            return -1;
        }
    }
    const nv_pcidev *d = &g_nv.d[g->dev];
    int rc = nv_cfg_write(d->bus, d->dev, d->fn, 0x10, (uint32_t)addr, 0xFF000000u, 0);
    if (rc == 0) rc = mem_on(d);
    nv_scan();
    if (rc != 0) {
        *why = rc == -3 ? "the die did not take BAR0 / decode" : "the die stopped answering";
        return -1;
    }
    return 0;
}

/* Read-only: poll the die's id every millisecond; print when it changes. */
void nv_watch(const nv_gpu *g, uint32_t ms) {
    const nv_pcidev *d = &g_nv.d[g->dev];
    uint32_t ok = 0, silent = 0, last = 2;
    for (uint32_t t = 0; t < ms; t++) {
        int up = nv_cfg_rd32(d->bus, d->dev, d->fn, 0x00) != 0xFFFFFFFFu;
        if (up) ok++; else silent++;
        if ((uint32_t)up != last) {
            nv_puts("    +");
            nv_put_dec(t);
            nv_puts(up ? " ms: answering\r\n" : " ms: silent\r\n");
            last = (uint32_t)up;
        }
        nv_stall_us(1000);
    }
    nv_puts("    ");
    nv_put_dec(ok);
    nv_puts(" reads answered, ");
    nv_put_dec(silent);
    nv_puts(" silent\r\n");
}
