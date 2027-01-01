/*
 * nv_pci.c — PCI scan for NVIDIA GPUs and the bridges above them
 *
 * Reads config space directly (nv_cfg_rd32), so dies the firmware gave no
 * PCI IO handle are still found. Read-only except nv_bar_size().
 */

#include "nv_internal.h"

nv_scan_t g_nv;

static uint64_t bridge_pf(uint32_t v, uint32_t hi, int limit) {
    uint64_t r = limit ? ((uint64_t)(v & 0xFFF00000u) | 0xFFFFF)
                       : ((uint64_t)(v & 0xFFF0u) << 16);
    return r | ((uint64_t)hi << 32);
}

static void read_bridge(nv_pcidev *d) {
    int b = d->bus, s = d->dev, f = d->fn;
    uint32_t v = nv_cfg_rd32(b, s, f, 0x18);
    d->sec = (uint8_t)(v >> 8);
    d->sub = (uint8_t)(v >> 16);

    v = nv_cfg_rd32(b, s, f, 0x20);
    d->mem_base  = (uint64_t)(v & 0xFFF0u) << 16;
    d->mem_limit = (uint64_t)(v & 0xFFF00000u) | 0xFFFFF;

    v = nv_cfg_rd32(b, s, f, 0x24);
    uint32_t bhi = 0, lhi = 0;
    if ((v & 0xF) == 1) {
        bhi = nv_cfg_rd32(b, s, f, 0x28);
        lhi = nv_cfg_rd32(b, s, f, 0x2C);
    }
    d->pf_base  = bridge_pf(v, bhi, 0);
    d->pf_limit = bridge_pf(v >> 16 << 16, lhi, 1);

    v = nv_cfg_rd32(b, s, f, 0x1C);
    uint32_t up = nv_cfg_rd32(b, s, f, 0x30);
    d->io_base  = ((v & 0xF0u) << 8);
    d->io_limit = ((v & 0xF000u)) | 0xFFF;
    if ((v & 0xF) == 1) {
        d->io_base  |= (up & 0xFFFFu) << 16;
        d->io_limit |= (up & 0xFFFF0000u);
    }
}

static uint8_t find_cap(int b, int s, int f, uint8_t id) {
    if (!(nv_cfg_rd32(b, s, f, 0x04) & (1u << 20)))   /* status: capability list */
        return 0;
    uint8_t p = (uint8_t)(nv_cfg_rd32(b, s, f, 0x34) & 0xFC);
    for (int guard = 0; p >= 0x40 && guard < 48; guard++) {
        uint32_t v = nv_cfg_rd32(b, s, f, p);
        if ((v & 0xFF) == id)
            return p;
        p = (uint8_t)((v >> 8) & 0xFC);
    }
    return 0;
}

uint16_t nv_link_status(const nv_pcidev *d, uint16_t *cap) {
    if (!d->pcie_cap) {
        if (cap) *cap = 0;
        return 0;
    }
    if (cap) *cap = (uint16_t)nv_cfg_rd32(d->bus, d->dev, d->fn, d->pcie_cap + 0x0C);
    return (uint16_t)(nv_cfg_rd32(d->bus, d->dev, d->fn, d->pcie_cap + 0x10) >> 16);
}

void nv_decode_bars(int b, int s, int f, nv_bar bar[6]) {
    for (int i = 0; i < 6; i++) {
        nv_bar *x = &bar[i];
        x->base = 0; x->size = 0; x->is_io = 0; x->is_64 = 0; x->prefetch = 0; x->valid = 0;
    }
    for (int i = 0; i < 6; i++) {
        uint32_t v = nv_cfg_rd32(b, s, f, 0x10 + 4 * i);
        nv_bar *x = &bar[i];
        x->valid = 1;
        if (v & 1) {
            x->is_io = 1;
            x->base = v & ~3u;
            continue;
        }
        x->prefetch = (v >> 3) & 1;
        x->base = v & ~0xFu;
        if (((v >> 1) & 3) == 2 && i < 5) {
            x->is_64 = 1;
            x->base |= (uint64_t)nv_cfg_rd32(b, s, f, 0x10 + 4 * (i + 1)) << 32;
            i++;   /* the upper half is not a BAR of its own */
        }
    }
}

/* A config write that is checked: the function must answer before it (else
 * nothing is written, so values read as all ones are never written back), must
 * answer again after it (polled up to NV_SETTLE_MAX_US), and the register must
 * hold the value (mask = bits that must match). 0 = ok; *settle_us = the wait.
 * A K80 under DUET answers at once (settle 0 us); the wait is for a function that
 * drops off the link, which must not turn into garbage written back. */
int nv_cfg_write(int b, int s, int f, int off, uint32_t v, uint32_t mask, uint32_t *settle_us) {
    uint32_t id = 0, t0 = 0;
    for (uint32_t step = 10; (id = nv_cfg_rd32(b, s, f, 0x00)) == 0xFFFFFFFFu; ) {
        if (t0 >= NV_SETTLE_MAX_US)
            return -1;                   /* not answering before we start: write nothing */
        nv_stall_us(step);
        t0 += step;
        if (step < 20000) step *= 2;
    }
    nv_cfg_wr32(b, s, f, off, v);
    uint32_t t = 0, step = 10;
    while (nv_cfg_rd32(b, s, f, 0x00) != id) {
        if (t >= NV_SETTLE_MAX_US) {
            if (settle_us) *settle_us = t;
            return -2;
        }
        nv_stall_us(step);
        t += step;
        if (step < 20000) step *= 2;
    }
    if (settle_us) *settle_us = t;
    return (nv_cfg_rd32(b, s, f, off) & mask) == (v & mask) ? 0 : -3;
}

/* Size one BAR the way firmware does: decode off, all ones, read back, restore,
 * each write checked (nv_cfg_write). Config space only. */
int nv_bar_size(nv_gpu *g, int idx) {
    if (idx < 0 || idx > 5 || !g->bar[idx].valid)
        return -1;
    nv_pcidev *d = &g_nv.d[g->dev];
    int b = d->bus, s = d->dev, f = d->fn;
    nv_bar *x = &g->bar[idx];
    int off = 0x10 + 4 * idx;
    uint32_t t = 0, worst = 0;
    x->mute = 0;
    x->size = 0;
    x->settle_us = 0;

    uint32_t id = nv_cfg_rd32(b, s, f, 0x00);
    if (id == 0xFFFFFFFFu) { x->mute = 1; return -1; }
    uint32_t cmd = nv_cfg_rd32(b, s, f, 0x04) & 0xFFFFu;
    uint32_t lo = nv_cfg_rd32(b, s, f, off);
    uint32_t hi = x->is_64 ? nv_cfg_rd32(b, s, f, off + 4) : 0;
    int rc = 0;

#define STEP(o, v, m) do {                                  \
        int r_ = nv_cfg_write(b, s, f, (o), (v), (m), &t);      \
        if (t > worst) worst = t;                               \
        if (r_ == -1 || r_ == -2) rc = r_;                      \
    } while (0)
    if (cmd & 3) STEP(0x04, cmd & ~3u, 0x3);           /* IO + MEM decode off; status untouched */
    if (!rc) STEP(off, 0xFFFFFFFFu, 0);
    if (!rc && x->is_64) STEP(off + 4, 0xFFFFFFFFu, 0);
    uint32_t mlo = rc ? 0 : nv_cfg_rd32(b, s, f, off);
    uint32_t mhi = rc ? 0 : (x->is_64 ? nv_cfg_rd32(b, s, f, off + 4) : 0xFFFFFFFFu);
    x->probe_id = rc ? 0xFFFFFFFFu : nv_cfg_rd32(b, s, f, 0x00);
    rc = 0;                                            /* restore whatever happened */
    STEP(off, lo, 0xFFFFFFFFu);
    if (x->is_64) STEP(off + 4, hi, 0xFFFFFFFFu);
    if (cmd & 3) STEP(0x04, cmd, 0xFFFFu);
#undef STEP
    x->stuck = rc != 0;                  /* the restore did not land: a reboot clears it */
    x->settle_us = worst;
    x->probe_lo = mlo;
    x->probe_hi = x->is_64 ? mhi : 0;
    if (x->probe_id != id) {
        x->mute = 1;                     /* no trustworthy read-back */
        return -1;
    }
    uint32_t low = mlo & (x->is_io ? ~3u : ~0xFu);
    uint64_t mask = ((uint64_t)mhi << 32) | low;
    if (x->is_io) mask |= 0xFFFF0000u;   /* 16-bit I/O BARs read 0 up there */
    x->size = (!x->is_64 && low == 0) ? 0 : (~mask + 1);   /* 0 = BAR not implemented */
    return 0;
}

static int in_window(uint64_t a, uint64_t len, uint64_t base, uint64_t limit) {
    return base <= limit && a >= base && a + len - 1 <= limit;
}

int nv_reachable(const nv_gpu *g, uint64_t a, uint64_t len, const char **why) {
    const nv_pcidev *d = &g_nv.d[g->dev];
    if (!(d->command & 2)) {
        if (why) *why = "memory decode is off on the die (gpu decode N)";
        return 0;
    }
    for (int i = g->npath - 1; i >= 0; i--) {
        const nv_pcidev *br = &g_nv.d[g->path[i]];
        if (!(br->command & 2)) {
            if (why) *why = "a bridge above the die has memory decode off";
            return 0;
        }
        if (!in_window(a, len, br->mem_base, br->mem_limit) &&
            !in_window(a, len, br->pf_base, br->pf_limit)) {
            if (why) *why = "a bridge window above the die does not cover it";
            return 0;
        }
    }
    return 1;
}

static int is_nv_gpu(const nv_pcidev *d) {
    return d->vendor == NV_VENDOR && d->hdr == 0 && (d->class_rev >> 24) == 0x03;
}

static void add_fn(int b, int s, int f, uint32_t id) {
    if (g_nv.n >= NV_MAX_DEVS) {
        g_nv.truncated = 1;
        return;
    }
    nv_pcidev *d = &g_nv.d[g_nv.n];
    uint8_t *z = (uint8_t *)d;
    for (size_t i = 0; i < sizeof(*d); i++) z[i] = 0;
    d->bus = (uint8_t)b; d->dev = (uint8_t)s; d->fn = (uint8_t)f;
    d->vendor = (uint16_t)id;
    d->device = (uint16_t)(id >> 16);
    d->class_rev = nv_cfg_rd32(b, s, f, 0x08);
    d->command = (uint16_t)nv_cfg_rd32(b, s, f, 0x04);
    d->hdr = (uint8_t)((nv_cfg_rd32(b, s, f, 0x0C) >> 16) & 0x7F);
    d->parent = -1;
    d->pcie_cap = find_cap(b, s, f, 0x10);
    if (d->hdr == 1)
        read_bridge(d);
    g_nv.n++;
}

static int valid_id(uint32_t id) {
    return id != 0xFFFFFFFFu && (id & 0xFFFF) != 0xFFFF && id != 0;
}

/* PCIe port type (PCIe capability bits 7:4): 4 root port, 5 switch up, 6 switch down */
static int port_type(const nv_pcidev *d) {
    if (!d->pcie_cap) return -1;
    return (int)((nv_cfg_rd32(d->bus, d->dev, d->fn, d->pcie_cap) >> 20) & 0xF);
}

/* Walk the tree from bus 0 through bridges. Below a PCIe root or downstream
 * port only device 0 exists, so only device 0 is read there (Linux:
 * only_one_child): some devices answer every device number as device 0. */
static void scan_bus(int b, int one_dev, int depth, uint8_t *seen) {
    if (seen[b]) return;
    seen[b] = 1;
    for (int s = 0; s < (one_dev ? 1 : 32); s++) {
        uint32_t id = nv_cfg_rd32(b, s, 0, 0x00);
        if (!valid_id(id)) continue;
        int multi = (nv_cfg_rd32(b, s, 0, 0x0C) >> 23) & 1;
        for (int f = 0; f < (multi ? 8 : 1); f++) {
            uint32_t fid = f ? nv_cfg_rd32(b, s, f, 0x00) : id;
            if (!valid_id(fid) || g_nv.n >= NV_MAX_DEVS) {
                if (g_nv.n >= NV_MAX_DEVS) g_nv.truncated = 1;
                continue;
            }
            int idx = g_nv.n;
            add_fn(b, s, f, fid);
            nv_pcidev *d = &g_nv.d[idx];
            if (d->hdr != 1 || d->sec <= b || depth >= NV_MAX_PATH) continue;
            int t = port_type(d);
            scan_bus(d->sec, t == 4 || t == 6, depth + 1, seen);
        }
    }
}

void nv_scan(void) {
    uint8_t *z = (uint8_t *)&g_nv;
    for (size_t i = 0; i < sizeof(g_nv); i++) z[i] = 0;
    uint8_t seen[256];
    for (int i = 0; i < 256; i++) seen[i] = 0;
    scan_bus(0, 0, 0, seen);

    /* parent = the bridge whose secondary bus is this bus */
    for (int i = 0; i < g_nv.n; i++) {
        nv_pcidev *d = &g_nv.d[i];
        if (d->bus == 0) continue;
        for (int j = 0; j < g_nv.n; j++)
            if (j != i && g_nv.d[j].hdr == 1 && g_nv.d[j].sec == d->bus) {
                d->parent = j;
                break;
            }
    }

    for (int i = 0; i < g_nv.n && g_nv.ngpu < NV_MAX_GPUS; i++) {
        nv_pcidev *d = &g_nv.d[i];
        if (!is_nv_gpu(d)) continue;
        nv_gpu *g = &g_nv.gpu[g_nv.ngpu++];
        g->dev = i;
        int chain[NV_MAX_PATH], n = 0;
        for (int p = d->parent; p >= 0 && n < NV_MAX_PATH; p = g_nv.d[p].parent)
            chain[n++] = p;
        g->npath = n;
        for (int k = 0; k < n; k++)
            g->path[k] = chain[n - 1 - k];
        nv_decode_bars(d->bus, d->dev, d->fn, g->bar);
        g->rom_bar = nv_cfg_rd32(d->bus, d->dev, d->fn, 0x30);
    }
}
