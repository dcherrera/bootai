/*
 * nv_vram.c — VRAM through PRAMIN (BAR0 + 0x700000, a 1 MB window moved by 0x1700), after devinit
 *
 *   gpu vram N              size (per FBP), the window
 *   gpu vram N test [MB]    every 1 MB of VRAM: a 4 KB block written, then all read back (finds
 *                           dead partitions, aliasing, a wrong size); then the first MB megabytes
 *                           dense, a pattern and its inverse (default 4). Timed by the die's PTIMER.
 *
 * Sizes as nouveau reads them (subdev/fb/ramgf100.c: 0x022438 FBP count, 0x022554 disabled mask,
 * 0x11020c + FBP * 0x1000 MiB each). PRAMIN as nouveau's instmem uses it (0x1700 = address >> 16,
 * target VRAM). The test only writes VRAM through the window, and 0x1700.
 */

#include "nv_internal.h"

#define PRAMIN      0x700000u
#define PRAMIN_SPAN 0x100000u
#define PTIMER_LO   0x009400u
#define PTIMER_HI   0x009410u

int nv_pramin_reg(uint32_t off) {
    return off == NV_PRAMIN_BASE || (off >= PRAMIN && off < PRAMIN + PRAMIN_SPAN);
}

uint32_t nv_vram_mb(const nv_gpu *g, uint32_t fbp_mb[NV_MAX_FBP], int *nfbp) {
    uint32_t n = nv_rd32(g, 0x022438), mask = nv_rd32(g, 0x022554), total = 0;
    if (nv_pri_err(n) || nv_pri_err(mask) || n > NV_MAX_FBP) n = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t mb = (mask & (1u << i)) ? 0 : nv_rd32(g, 0x11020c + i * 0x1000u);
        if (nv_pri_err(mb) || mb > 0x10000u) mb = 0;
        fbp_mb[i] = mb;
        total += mb;
    }
    *nfbp = (int)n;
    return total;
}

static uint64_t ptimer_ns(const nv_gpu *g) {
    uint32_t hi, lo;
    do {
        hi = nv_rd32(g, PTIMER_HI);
        lo = nv_rd32(g, PTIMER_LO);
    } while (hi != nv_rd32(g, PTIMER_HI));
    return ((uint64_t)hi << 32) | lo;
}

/* Point the window at the 1 MB holding addr; the offset into it. */
static uint32_t window(const nv_gpu *g, uint64_t addr, uint32_t *cur) {
    uint32_t base = (uint32_t)(addr >> 16) & ~0xFu;
    if (base != *cur) {
        nv_wr32(g, NV_PRAMIN_BASE, base);
        (void)nv_rd32(g, NV_PRAMIN_BASE);
        *cur = base;
    }
    return PRAMIN + (uint32_t)(addr & 0xFFFFFu);
}

/* A value no two VRAM dwords share in one pass; inv flips it for the second pass. */
uint32_t nv_vram_pattern(uint64_t addr, int inv) {
    uint32_t v = (uint32_t)(addr >> 2) * 0x9E3779B1u ^ (uint32_t)(addr >> 34) ^ 0x5A5AA5A5u;
    return inv ? ~v : v;
}

static void miss(nv_vram_result *r, uint64_t addr, uint32_t want, uint32_t got) {
    if (r->nbad < NV_VRAM_BAD_KEEP) {
        r->bad_addr[r->nbad] = addr;
        r->bad_want[r->nbad] = want;
        r->bad_got[r->nbad] = got;
        r->nbad++;
    }
    r->errors++;
}

int nv_vram_test(const nv_gpu *g, uint32_t dense_mb, nv_vram_result *r) {
    for (uint32_t i = 0; i < sizeof(*r); i++) ((uint8_t *)r)[i] = 0;
    uint32_t fbp[NV_MAX_FBP];
    int nfbp;
    r->mb = nv_vram_mb(g, fbp, &nfbp);
    if (!r->mb) return -1;
    if (dense_mb > r->mb) dense_mb = r->mb;
    r->dense_mb = dense_mb;
    uint32_t saved = nv_rd32(g, NV_PRAMIN_BASE), cur = ~0u;
    if (nv_pri_err(saved)) return -1;

    /* sparse: a 4 KB block at the start of every MB, all written before any is read */
    uint64_t t0 = ptimer_ns(g);
    for (uint32_t mb = 0; mb < r->mb; mb++)
        for (uint32_t o = 0; o < NV_VRAM_BLOCK; o += 4) {
            uint64_t a = ((uint64_t)mb << 20) + o;
            nv_wr32(g, window(g, a, &cur), nv_vram_pattern(a, 0));
        }
    uint64_t t1 = ptimer_ns(g);
    for (uint32_t mb = 0; mb < r->mb; mb++)
        for (uint32_t o = 0; o < NV_VRAM_BLOCK; o += 4) {
            uint64_t a = ((uint64_t)mb << 20) + o;
            uint32_t v = nv_rd32(g, window(g, a, &cur));
            if (v != nv_vram_pattern(a, 0)) miss(r, a, nv_vram_pattern(a, 0), v);
        }
    uint64_t t2 = ptimer_ns(g);
    r->sparse_wr_ns = t1 - t0;
    r->sparse_rd_ns = t2 - t1;

    /* dense: every dword of the first dense_mb MB, the pattern then its inverse */
    for (int inv = 0; inv < 2; inv++) {
        for (uint64_t a = 0; a < ((uint64_t)dense_mb << 20); a += 4)
            nv_wr32(g, window(g, a, &cur), nv_vram_pattern(a, inv));
        for (uint64_t a = 0; a < ((uint64_t)dense_mb << 20); a += 4) {
            uint32_t v = nv_rd32(g, window(g, a, &cur));
            if (v != nv_vram_pattern(a, inv)) miss(r, a, nv_vram_pattern(a, inv), v);
        }
    }
    r->dense_ns = ptimer_ns(g) - t2;
    nv_wr32(g, NV_PRAMIN_BASE, saved);
    nv_pramin_forget(g);
    return r->errors ? -2 : 0;
}

static void put_rate(uint64_t bytes, uint64_t ns) {
    nv_put_dec(ns / 1000000u);
    nv_puts(" ms");
    if (ns) {
        nv_puts(" (");
        nv_put_dec(bytes * 1000000000u / ns / 1024u);
        nv_puts(" KB/s)");
    }
}

void nv_cmd_vram(int die, int test, uint32_t dense_mb) {
    const nv_gpu *g = &g_nv.gpu[die];
    const char *why = 0;
    if (!nv_chip_ok(g, &why)) {
        nv_puts("    BAR0: ");
        nv_puts(why);
        nv_puts("\r\n");
        return;
    }
    uint32_t fbp[NV_MAX_FBP];
    int nfbp;
    uint32_t mb = nv_vram_mb(g, fbp, &nfbp);
    nv_puts("    VRAM ");
    nv_put_dec(mb);
    nv_puts(" MiB:");
    for (int i = 0; i < nfbp; i++) {
        nv_puts(" FBP");
        nv_put_dec((uint64_t)i);
        nv_puts(" ");
        nv_put_dec(fbp[i]);
    }
    nv_puts(mb ? "\r\n" : " (none: run gpu devinit first)\r\n");
    nv_puts("    PRAMIN window 0x1700 = 0x");
    nv_put_hex(nv_rd32(g, NV_PRAMIN_BASE), 8);
    nv_puts("\r\n");
    if (!test || !mb) return;

    static nv_vram_result r;   /* not on the stack */
    int rc = nv_vram_test(g, dense_mb, &r);
    nv_puts("    sparse (4 KB per MB, ");
    nv_put_dec((uint64_t)r.mb * NV_VRAM_BLOCK / 1024u);
    nv_puts(" KB): write ");
    put_rate((uint64_t)r.mb * NV_VRAM_BLOCK, r.sparse_wr_ns);
    nv_puts(", read ");
    put_rate((uint64_t)r.mb * NV_VRAM_BLOCK, r.sparse_rd_ns);
    nv_puts("\r\n    dense (first ");
    nv_put_dec(r.dense_mb);
    nv_puts(" MB, pattern + inverse): ");
    put_rate((uint64_t)r.dense_mb << 22, r.dense_ns);
    nv_puts("\r\n");
    for (int i = 0; i < r.nbad; i++) {
        nv_puts("    BAD at 0x");
        nv_put_hex(r.bad_addr[i], 10);
        nv_puts(": wrote 0x");
        nv_put_hex(r.bad_want[i], 8);
        nv_puts(" read 0x");
        nv_put_hex(r.bad_got[i], 8);
        nv_puts("\r\n");
    }
    nv_puts(rc == 0 ? "    VRAM OK: every word read back as written\r\n" : "    VRAM FAILED: ");
    if (rc != 0) {
        nv_put_dec(r.errors);
        nv_puts(" words differ\r\n");
    }
}
