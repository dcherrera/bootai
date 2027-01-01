/*
 * nv_mem.c — VRAM as the driver's own memory: word access through PRAMIN, a bump arena for the
 * GPU's own structures (page tables, instance blocks, GPFIFOs, push buffers), and the BAR flush
 *
 * The arena starts at NV_ARENA_BASE in VRAM, above anything devinit or the VBIOS touch, and hands
 * out 4 KB-aligned blocks, zeroed. It is reset with the die's MMU/FIFO state (nv_arena_reset); the
 * structures in it live until then. PRAMIN (BAR0 + 0x700000, 1 MB, base 0x1700 = address >> 16)
 * is how the host writes them: nouveau's instmem does the same before BAR2 exists. After host
 * writes the GPU will read, nv_bar_flush (nouveau g84_bar_flush) makes them visible.
 */

#include "nv_internal.h"

#define PRAMIN 0x700000u

static uint32_t g_win[NV_MAX_GPUS];     /* PRAMIN base last written per die; 0xffffffff = unknown */
static uint64_t g_next[NV_MAX_GPUS];    /* next free arena byte per die; 0 = not reset yet */
static uint32_t g_gen[NV_MAX_GPUS];     /* arena resets so far: what was allocated before one is gone */

static int die_of(const nv_gpu *g) { return (int)(g - g_nv.gpu); }

void nv_pramin_forget(const nv_gpu *g) { g_win[die_of(g)] = 0xFFFFFFFFu; }

static uint32_t at(const nv_gpu *g, uint64_t pa) {
    uint32_t base = (uint32_t)(pa >> 16) & ~0xFu, *cur = &g_win[die_of(g)];
    if (base != *cur) {
        nv_wr32(g, NV_PRAMIN_BASE, base);
        (void)nv_rd32(g, NV_PRAMIN_BASE);
        *cur = base;
    }
    return PRAMIN + (uint32_t)(pa & 0xFFFFFu);
}

uint32_t nv_vram_rd32(const nv_gpu *g, uint64_t pa) { return nv_rd32(g, at(g, pa)); }
void nv_vram_wr32(const nv_gpu *g, uint64_t pa, uint32_t v) { nv_wr32(g, at(g, pa), v); }

void nv_vram_fill(const nv_gpu *g, uint64_t pa, uint32_t bytes, uint32_t v) {
    for (uint32_t o = 0; o < bytes; o += 4) nv_vram_wr32(g, pa + o, v);
}

/* nouveau g84_bar_flush: 0x070000 = 1, done when bit 1 reads clear (bounded at 2 s) */
int nv_bar_flush(const nv_gpu *g) {
    if (nv_wr32(g, NV_BAR_FLUSH, 1) != 0) return -1;
    return nv_poll(g, NV_BAR_FLUSH, 0x2u, 0, 2000000, 0);
}

void nv_arena_reset(const nv_gpu *g) {
    g_next[die_of(g)] = NV_ARENA_BASE;
    g_gen[die_of(g)]++;
    nv_pramin_forget(g);
}

uint32_t nv_arena_gen(const nv_gpu *g) { return g_gen[die_of(g)]; }

uint64_t nv_arena_used(const nv_gpu *g) {
    uint64_t n = g_next[die_of(g)];
    return n ? n - NV_ARENA_BASE : 0;
}

/* bytes rounded up to 4 KB, aligned to align (a power of two, >= 4 KB), zeroed; 0 = full */
uint64_t nv_vram_alloc(const nv_gpu *g, uint32_t bytes, uint32_t align) {
    uint64_t *next = &g_next[die_of(g)];
    if (!*next) nv_arena_reset(g);
    if (align < 0x1000u) align = 0x1000u;
    uint64_t pa = (*next + align - 1) & ~(uint64_t)(align - 1);
    uint64_t len = ((uint64_t)bytes + 0xFFFu) & ~(uint64_t)0xFFFu;
    if (pa + len > NV_ARENA_BASE + NV_ARENA_SIZE) return 0;
    *next = pa + len;
    nv_vram_fill(g, pa, (uint32_t)len, 0);
    return pa;
}
