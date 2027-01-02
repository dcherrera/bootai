/*
 * fake_nv.c — the platform hooks of nv/nv_internal.h against a simulated board
 */

#include "fake_nv.h"
#include "fake_clk.h"

#include <stdlib.h>
#include <string.h>

fake_world fake;

fake_fn *fake_find(int bus, int dev, int fn) {
    if (fake.ghost_bus && bus == fake.ghost_bus && dev != 0) {
        fake.ghost_reads++;
        dev = 0;
    }
    for (int i = 0; i < FAKE_FNS; i++)
        if (fake.fns[i].used && fake.fns[i].bus == bus && fake.fns[i].dev == dev && fake.fns[i].fn == fn)
            return &fake.fns[i];
    return 0;
}

static fake_fn *add(int bus, int dev, int fn, uint16_t ven, uint16_t did, uint32_t class_rev, int hdr) {
    for (int i = 0; i < FAKE_FNS; i++) {
        fake_fn *f = &fake.fns[i];
        if (f->used) continue;
        memset(f, 0, sizeof(*f));
        f->used = 1;
        f->bus = (uint8_t)bus; f->dev = (uint8_t)dev; f->fn = (uint8_t)fn;
        f->cfg[0] = ven | ((uint32_t)did << 16);
        f->cfg[1] = 0x00100006u;          /* status: cap list; mem + master on */
        f->cfg[2] = class_rev;
        f->cfg[3] = (uint32_t)hdr << 16;
        f->cfg[0x34 / 4] = 0x60;          /* PCIe cap at 0x60 */
        f->cfg[0x60 / 4] = 0x00020010;    /* cap id 0x10, next 0 */
        f->cfg[0x6C / 4] = 0x00000102;    /* LnkCap: x16 gen2 */
        f->cfg[0x70 / 4] = 0x00110000;    /* LnkSta: x1 gen1 */
        f->handle = 1;
        return f;
    }
    return 0;
}

static void bridge(fake_fn *f, int pri, int sec, int sub, uint32_t mem, uint32_t pf, uint32_t pfhi_b, uint32_t pfhi_l,
                   int port) {
    f->cfg[0x60 / 4] = 0x00020010u | ((uint32_t)port << 20);   /* PCIe cap: port type */
    f->cfg[0x18 / 4] = (uint32_t)pri | ((uint32_t)sec << 8) | ((uint32_t)sub << 16);
    f->cfg[0x20 / 4] = mem;
    f->cfg[0x24 / 4] = pf;
    f->cfg[0x28 / 4] = pfhi_b;
    f->cfg[0x2C / 4] = pfhi_l;
    f->cfg[0x1C / 4] = 0x0000F0F0;        /* IO closed */
}

static void die_fn(fake_fn *f, uint32_t bar0, uint32_t bar3) {
    f->cfg[0x10 / 4] = bar0;              /* BAR0 mem32, 16 MB */
    f->bar_mask[0] = 0xFF000000u;
    f->cfg[0x14 / 4] = 0x0000000Cu;       /* BAR1 mem64 pref, unassigned, 16 GB */
    f->bar_mask[1] = 0x0000000Cu;
    f->bar_mask[2] = 0xFFFFFFFCu;
    f->cfg[0x1C / 4] = bar3 | 0xCu;       /* BAR3 mem64 pref, 32 MB */
    f->bar_mask[3] = 0xFE00000Cu;
    f->bar_mask[4] = 0xFFFFFFFFu;
    f->cfg[0x24 / 4] = 0x0000E001u;       /* BAR5 io, 128 B */
    f->bar_mask[5] = 0xFFFFFF81u;
    f->cfg[0x50 / 4] = 0x00000001u;       /* ROM shadow on */
}

void fake_k80_board(void) {
    memset(&fake, 0, sizeof(fake));
    fake_gr_init(2);
    fake_fn *hb = add(0, 0, 0, 0x8086, 0x0154, 0x06000009, 0);      /* host bridge */
    hb->cfg[0xBC / 4] = 0xD0000000u;                                /* TOLUD */
    hb->cfg[0x60 / 4] = 0xF8000005u;                                /* PCIEXBAR: 64 MB at f8000000 */
    fake_fn *vga = add(0, 2, 0, 0x8086, 0x0156, 0x03000009, 0);     /* iGPU */
    vga->cfg[0x10 / 4] = 0xF7800004u;                               /* GTT 4 MB, 64-bit */
    vga->fw_base[0] = 0xF7800000u; vga->fw_len[0] = 0x400000;
    vga->cfg[0x18 / 4] = 0xE000000Cu;                               /* aperture 256 MB */
    vga->fw_base[1] = 0xE0000000u; vga->fw_len[1] = 0x10000000;     /* firmware index 1 */
    vga->cfg[0x20 / 4] = 0x0000F001u;                               /* io */
    vga->fw_base[2] = 0xF000; vga->fw_len[2] = 64; vga->fw_io[2] = 1;
    fake_fn *rp = add(0, 0x1c, 0, 0x8086, 0x1e10, 0x060400c4, 1);   /* root port */
    rp->cfg[3] |= 0x00800000u;                                      /* multifunction */
    /* mem f0000000-f1ffffff, pref (64-bit) e0000000-e3ffffff */
    bridge(rp, 0, 1, 4, 0xF1F0F000u, 0xE3F1E001u, 0, 0, 4);
    fake_fn *up = add(1, 0, 0, 0x10b5, 0x8747, 0x060400ca, 1);      /* PLX upstream */
    bridge(up, 1, 2, 4, 0xF1F0F000u, 0xE3F1E001u, 0, 0, 5);
    fake_fn *d1 = add(2, 8, 0, 0x10b5, 0x8747, 0x060400ca, 1);      /* f0000000-f0ffffff */
    bridge(d1, 2, 3, 3, 0xF0F0F000u, 0xE1F1E001u, 0, 0, 6);
    fake_fn *d2 = add(2, 0x10, 0, 0x10b5, 0x8747, 0x060400ca, 1);   /* f1000000-f1ffffff */
    bridge(d2, 2, 4, 4, 0xF1F0F100u, 0xE3F1E201u, 0, 0, 6);
    fake_fn *rp2 = add(0, 0x1c, 2, 0x8086, 0x1e14, 0x060400c4, 1);  /* root port to the NIC */
    bridge(rp2, 0, 5, 5, 0xF2F0F200u, 0x0001FFF1u, 0, 0, 4);        /* f2000000-f2ffffff */
    fake_fn *smb = add(0, 0x1f, 0, 0x8086, 0x1c22, 0x0c050005, 0);  /* no firmware handle */
    smb->handle = 0;
    smb->cfg[0x10 / 4] = 0xF3000000u;

    fake_fn *g0 = add(3, 0, 0, 0x10de, 0x102d, 0x030200a1, 0);
    die_fn(g0, 0xF0000000u, 0xE0000000u);
    fake_fn *g1 = add(4, 0, 0, 0x10de, 0x102d, 0x030200a1, 0);
    die_fn(g1, 0xF1000000u, 0xE2000000u);
    g1->handle = 0;                       /* the firmware gave this die no handle */
    fake_fn *nic = add(5, 0, 0, 0x10ec, 0x8168, 0x02000015, 0);     /* NIC on another bus */
    nic->handle = 0;
    nic->cfg[0x18 / 4] = 0xF2000004u;                               /* BAR2 64-bit, no firmware resource */

    fake.ndie = 2;
    fake.die[0].base = 0xF0000000u;
    fake.die[0].fn = (int)(g0 - fake.fns);
    fake.die[1].base = 0xF1000000u;
    fake.die[1].fn = (int)(g1 - fake.fns);
    for (int d = 0; d < 2; d++) {
        fake_set_reg(d, NV_PMC_BOOT_0, NV_BOOT0_GK210);
        fake_set_reg(d, NV_PMC_ENABLE, 0x40000121u);
        fake_set_reg(d, NV_PSTRAPS, 0x00420040u | (8u << 14));   /* 25 MHz crystal, BAR1 strap 8 */
        fake_set_reg(d, NV_POSTED_REG, 0);
    }
}

void fake_k80_unassigned(void) {
    fake_k80_board();
    const int br[4][3] = { { 0, 0x1c, 0 }, { 1, 0, 0 }, { 2, 8, 0 }, { 2, 0x10, 0 } };
    for (int i = 0; i < 4; i++) {
        fake_fn *f = fake_find(br[i][0], br[i][1], br[i][2]);
        f->cfg[0x20 / 4] = 0x0000FFF0u;                             /* closed */
        f->cfg[0x24 / 4] = 0x0001FFF1u;
    }
    for (int d = 3; d <= 4; d++) {
        fake_fn *f = fake_find(d, 0, 0);
        f->cfg[1] &= 0xFFFF0000u;                                   /* decode off */
        f->cfg[0x10 / 4] = 0;
        f->cfg[0x1C / 4] = 0x0000000Cu;
        f->cfg[0x24 / 4] = 0;                                       /* BAR5 reads 0 on a real K80 */
        f->bar_mask[5] = 0;
    }
    fake.quiet_after_write = 6;
}

void fake_hash(const void *data, uint64_t n, uint8_t out[32]) {
    const uint8_t *p = data;
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(h >> (8 * (i & 7))) ^ (uint8_t)i;
}

void fake_set_reg(int die, uint32_t off, uint32_t val) {
    fake_die *d = &fake.die[die];
    for (int i = 0; i < d->nregs; i++)
        if (d->reg_off[i] == off) { d->reg_val[i] = val; return; }
    if (d->nregs < FAKE_REGS) {
        d->reg_off[d->nregs] = off;
        d->reg_val[d->nregs++] = val;
    }
}

void fake_out_clear(void) { fake.out_len = 0; fake.out[0] = 0; }
int  fake_out_has(const char *s) { return strstr(fake.out, s) != 0; }

/* ---- hooks ---- */

uint32_t nv_cfg_rd32(int bus, int dev, int fn, int off) {
    fake_fn *f = fake_find(bus, dev, fn);
    if (!f || off < 0 || off > 252) return 0xFFFFFFFFu;
    int i = off / 4;
    if (f->quiet > 0) {
        f->quiet--;
        return 0xFFFFFFFFu;
    }
    if (i >= 4 && i <= 9 && f->sizing[i - 4] && f->cfg[3] >> 16 == 0)
        return f->bar_mask[i - 4];
    return f->cfg[i];
}

void nv_cfg_wr32(int bus, int dev, int fn, int off, uint32_t v) {
    fake_fn *f = fake_find(bus, dev, fn);
    if (!f || off < 0 || off > 252) return;
    int i = off / 4;
    if (f->quiet > 0) {
        f->dropped++;
        return;
    }
    f->cfg_writes++;
    if ((f->cfg[0] & 0xFFFF) == 0x10de)
        f->quiet = fake.quiet_after_write;
    if (i >= 4 && i <= 9 && (f->cfg[3] >> 16) == 0) {
        if (v == 0xFFFFFFFFu) { f->sizing[i - 4] = 1; return; }
        f->sizing[i - 4] = 0;
    }
    if (i == 1) { f->cfg[1] = (f->cfg[1] & 0xFFFF0000u) | (v & 0xFFFFu); return; }
    f->cfg[i] = v;
}

static uint32_t g_vram[(FAKE_VRAM_MB << 20) / 4];
static uint64_t g_gen, g_page_gen[FAKE_VRAM_MB << 8];   /* host (PRAMIN) writes, per 4 KB page */
static uint32_t g_entry_gen[FAKE_VRAM_MB << 17];        /* ... and per 8-byte table entry */

uint32_t fake_vram_rd(uint64_t pa) { return pa < ((uint64_t)FAKE_VRAM_MB << 20) ? g_vram[pa / 4] : 0xFFFFFFFFu; }
void fake_vram_wr(uint64_t pa, uint32_t v) { if (pa < ((uint64_t)FAKE_VRAM_MB << 20)) g_vram[pa / 4] = v; }
uint64_t fake_vram_gen(void) { return g_gen; }
uint64_t fake_vram_page_gen(uint64_t pa) { return pa < ((uint64_t)FAKE_VRAM_MB << 20) ? g_page_gen[pa >> 12] : 0; }
uint64_t fake_vram_entry_gen(uint64_t pa) { return pa < ((uint64_t)FAKE_VRAM_MB << 20) ? g_entry_gen[pa >> 3] : 0; }

uint32_t fake_get_reg(int die, uint32_t off) {
    const fake_die *x = &fake.die[die];
    for (int i = 0; i < x->nregs; i++) if (x->reg_off[i] == off) return x->reg_val[i];
    return 0;
}

/* die 0's PRAMIN window: the VRAM word behind BAR0 offset off, 0 if off is not in it */
static uint32_t *vram_word(int d, uint32_t off, uint64_t *at) {
    if (d != 0 || !fake.vram_mb || off < 0x700000u || off >= 0x800000u) return 0;
    const fake_die *x = &fake.die[0];
    uint32_t base = 0;
    for (int i = 0; i < x->nregs; i++) if (x->reg_off[i] == 0x001700u) base = x->reg_val[i];
    uint64_t a = ((uint64_t)base << 16) + (off - 0x700000u);
    if (fake.vram_alias) a %= fake.vram_alias;
    static uint32_t none;
    *at = a;
    none = 0xFFFFFFFFu;
    return a < ((uint64_t)fake.vram_mb << 20) ? &g_vram[a / 4] : &none;
}

uint32_t nv_phys_rd32(uint64_t addr) {
    fake.phys_reads++;
    for (int d = 0; d < fake.ndie; d++) {
        fake_die *x = &fake.die[d];
        if (addr < x->base || addr >= x->base + 0x01000000u) continue;
        uint32_t off = (uint32_t)(addr - x->base);
        fake_fn *f = &fake.fns[x->fn];
        if (off >= NV_PROM && off < NV_PROM + 0x100000u) {
            uint32_t o = off - NV_PROM;
            if (f->cfg[0x50 / 4] & 1) return 0;     /* shadow on: not the PROM */
            if (!x->prom || o + 4 > x->prom_size) return 0xFFFFFFFFu;
            return (uint32_t)x->prom[o] | ((uint32_t)x->prom[o + 1] << 8) |
                   ((uint32_t)x->prom[o + 2] << 16) | ((uint32_t)x->prom[o + 3] << 24);
        }
        if (off >= NV_PBUS_PCI_CFG && off < NV_PBUS_PCI_CFG + 256)
            return f->cfg[(off - NV_PBUS_PCI_CFG) / 4];
        uint64_t va;
        uint32_t *w = vram_word(d, off, &va);
        if (w) return *w ^ (va == fake.flip_addr ? fake.flip_mask : 0);
        uint32_t gv;
        if (d == 0 && fake.clk && fake_clk_rd(off, &gv)) return gv;
        if (d == 0 && fake.fifo && fake_fifo_rd(off, &gv)) return gv;
        if (d == 0 && fake_gr_rd(off, &gv)) return gv;
        for (int i = 0; i < x->nregs; i++)
            if (x->reg_off[i] == off) return x->reg_val[i];
        return 0;
    }
    fake.stray_reads++;
    return 0xFFFFFFFFu;
}

void nv_phys_wr32(uint64_t addr, uint32_t v) {
    for (int d = 0; d < fake.ndie; d++) {
        fake_die *x = &fake.die[d];
        if (addr < x->base || addr >= x->base + 0x01000000u) continue;
        uint32_t off = (uint32_t)(addr - x->base);
        fake.phys_writes++;
        uint64_t va;
        uint32_t *w = vram_word(d, off, &va);
        if (w) {
            *w = v;
            if (va < ((uint64_t)FAKE_VRAM_MB << 20)) {
                g_page_gen[va >> 12] = ++g_gen;
                g_entry_gen[va >> 3] = (uint32_t)g_gen;
            }
            return;
        }
        if (d == 0 && fake.fifo && fake_fifo_wr(off, v)) return;
        if (d == 0 && fake_gr_wr(off, v)) return;
        fake_set_reg(d, off, v);
        if (d == 0 && fake.clk) fake_clk_wrote(off, v);
        return;
    }
    fake.stray_writes++;
}

int nv_has_handle(int bus, int dev, int fn) {
    fake_fn *f = fake_find(bus, dev, fn);
    return f && f->handle;
}

int nv_handle_rom(int bus, int dev, int fn, const uint8_t **rom, uint64_t *size) {
    fake_fn *f = fake_find(bus, dev, fn);
    if (!f || !f->handle || !f->rom) return -1;
    *rom = f->rom;
    *size = f->rom_size;
    return 0;
}

int nv_handle_bar(int bus, int dev, int fn, int idx, uint64_t *base, uint64_t *len, int *io) {
    fake_fn *f = fake_find(bus, dev, fn);
    if (!f || !f->handle || idx < 0 || idx > 5 || !f->fw_len[idx]) return -1;
    *base = f->fw_base[idx];
    *len = f->fw_len[idx];
    *io = f->fw_io[idx];
    return 0;
}

void nv_stall_us(uint32_t us) { fake.stalled_us += us; }
void nv_sha256(const void *data, uint64_t n, uint8_t out[32]) { fake_hash(data, n, out); }
void *nv_alloc(size_t n) { return malloc(n); }

/* DMA buffers: host memory at fake physical addresses from FAKE_DMA_BASE up */
#define FAKE_DMA_BASE 0x400000000ull
static struct { uint64_t pa, len; uint8_t *p; } g_dma[16];
static int g_ndma;
static uint64_t g_dma_next = FAKE_DMA_BASE;

void *nv_dma_alloc(size_t n, uint64_t *phys) {
    if (g_ndma >= 16 || fake.dma_fail) return 0;
    size_t len = (n + 4095) & ~(size_t)4095;
    uint8_t *p = aligned_alloc(4096, len);
    if (!p) return 0;
    memset(p, 0, len);
    g_dma[g_ndma].pa = g_dma_next;
    g_dma[g_ndma].len = len;
    g_dma[g_ndma++].p = p;
    *phys = g_dma_next;
    g_dma_next += len + 0x1000;
    fake.dma_allocs++;
    return p;
}

/* the host byte at a DMA address, 0 = not a DMA buffer */
uint8_t *fake_dma_ptr(uint64_t pa, uint64_t len) {
    for (int i = 0; i < g_ndma; i++)
        if (pa >= g_dma[i].pa && pa + len <= g_dma[i].pa + g_dma[i].len) return g_dma[i].p + (pa - g_dma[i].pa);
    return 0;
}

/* would a DMA from die d reach host memory: bus mastering on the die and every bridge above it */
int fake_can_dma(int d) {
    const fake_fn *f = &fake.fns[fake.die[d].fn];
    if (!(f->cfg[1] & 4u)) return 0;
    for (int b = f->bus; b > 0;) {
        const fake_fn *up = 0;
        for (int i = 0; i < FAKE_FNS; i++)
            if (fake.fns[i].used && (fake.fns[i].cfg[3] >> 16 & 0x7f) == 1 && (fake.fns[i].cfg[6] >> 8 & 0xff) == (uint32_t)b)
                up = &fake.fns[i];
        if (!up) break;
        if (!(up->cfg[1] & 4u)) return 0;
        b = up->bus;
    }
    return 1;
}

void nv_puts(const char *s) {
    size_t l = strlen(s);
    if (fake.out_len + l + 1 > sizeof(fake.out)) return;
    memcpy(fake.out + fake.out_len, s, l + 1);
    fake.out_len += l;
}
