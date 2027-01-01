/*
 * nv_ce.c — the copy engine (KEPLER_DMA_COPY_A, class 0xa0b5) on CE0's channel: host RAM <-> VRAM
 * and VRAM <-> VRAM copies by physical address, and the dense all-VRAM pattern pass through it
 *
 *   gpu ce N test [MB]      MB (default 16) of host RAM -> VRAM -> host RAM, compared on the CPU,
 *                           plus VRAM -> VRAM; MB/s each way (PTIMER, kick to semaphore)
 *   gpu ce N vram [MB]      every dword of VRAM (or the first MB) outside the driver's arena:
 *                           a pattern, then its inverse, written by CE from host RAM, read back by CE
 *                           into host RAM and compared on the CPU
 *
 * Methods as NVIDIA's open-gpu-doc cla0b5.h documents them (MIT) and nouveau uses them (nve0 copy
 * in nouveau_bo.c): SET_SRC/DST_PHYS_MODE, OFFSET_IN/OUT, PITCH, LINE_LENGTH/COUNT, LAUNCH_DMA
 * (non-pipelined, flush, pitch layouts, multi-line, physical source and destination) with a
 * one-word semaphore release when the copy is done. The semaphore address is a VA in the channel's
 * VM. DMA to host RAM needs bus mastering on the die and every bridge above it (nv_bus_master).
 */

#include "nv_internal.h"

#define SUBC_CE        4
#define CE_CLASS       0xa0b5u
#define LAUNCH_COPY    0x00003386u   /* NON_PIPELINED | FLUSH | SRC/DST PITCH | MULTI_LINE | SRC/DST PHYSICAL */
#define LAUNCH_SEM     0x00000008u   /* RELEASE_ONE_WORD_SEMAPHORE */
#define SYSMEM_FLUSH   0x100c10

static nv_ce g_ce[NV_MAX_GPUS];

int nv_ce_reg(uint32_t off) { return off == SYSMEM_FLUSH; }

/* Bus mastering on the die and every bridge on its path (config command bit 2), each write checked. */
int nv_bus_master(const nv_gpu *g) {
    for (int i = 0; i <= g->npath; i++) {
        const nv_pcidev *d = &g_nv.d[i < g->npath ? g->path[i] : g->dev];
        uint32_t c = nv_cfg_rd32(d->bus, d->dev, d->fn, 0x04);
        if (c == 0xFFFFFFFFu) return -1;
        if (!(c & 4u) && nv_cfg_write(d->bus, d->dev, d->fn, 0x04, (c & 0xFFFFu) | 4u, 4u, 0) != 0) return -1;
    }
    return 0;
}

/* CE0's channel (id 2) and its semaphore; once per die after nv_fifo_init. 0 ok. */
nv_ce *nv_ce_up(const nv_gpu *g) {
    nv_ce *ce = &g_ce[g - g_nv.gpu];
    nv_fifo *f = nv_fifo_of(g);
    if (ce->ready && f->ready && ce->chan && ce->chan->used) return ce;
    ce->ready = 0;
    if (!f->ready && nv_fifo_init(g) != 0) return 0;
    const nv_topdev *e = nv_top_find(&f->top, NV_TOP_CE0);
    if (!e || nv_engine_on(g, e) != 0 || nv_bus_master(g) != 0) return 0;
    ce->sem = nv_vram_alloc(g, 0x1000, 0x1000);
    ce->flush_page = 0;
    if (!ce->sem || nv_chan_new(g, 2, e->runl, &ce->chan) != 0) return 0;
    /* the page the FB's sysmem flush reads (nouveau gf100_fb_sysmem_flush_page_init) */
    void *fp = nv_dma_alloc(0x1000, &ce->flush_page);
    if (!fp || nv_wr32(g, SYSMEM_FLUSH, (uint32_t)(ce->flush_page >> 8))) return 0;
    uint32_t w[2] = { NV_PB_INC(SUBC_CE, 0x000, 1), CE_CLASS };   /* SET_OBJECT */
    if (nv_chan_push(g, ce->chan, w, 2) != 0) return 0;
    ce->seq = 0;
    ce->ready = 1;
    return ce;
}

/* Copy bytes (a multiple of 4 KB) from src to dst, each in VRAM (NV_CE_VRAM) or host RAM
 * (NV_CE_HOST, a physical address from nv_dma_alloc), and wait for it. 0 ok, -1 bad size or
 * push buffer full, -2 the semaphore never came (timeout_us). */
int nv_ce_copy(const nv_gpu *g, nv_ce *ce, uint64_t dst, int dst_t, uint64_t src, int src_t,
               uint64_t bytes, uint32_t timeout_us) {
    if (!bytes || (bytes & 0xFFFu)) return -1;
    uint64_t line = bytes >= 0x100000u ? 0x100000u : bytes;
    if (bytes % line) return -1;
    nv_chan *c = ce->chan;
    uint64_t sva = nv_arena_va(ce->sem);
    uint32_t v = ++ce->seq, w[24], n = 0;
    w[n++] = NV_PB_INC(SUBC_CE, 0x260, 2);
    w[n++] = (uint32_t)src_t;                  /* SET_SRC_PHYS_MODE: 0 local FB, 1 coherent sysmem */
    w[n++] = (uint32_t)dst_t;
    w[n++] = NV_PB_INC(SUBC_CE, 0x400, 8);
    w[n++] = (uint32_t)(src >> 32) & 0xFFu;    /* OFFSET_IN_UPPER */
    w[n++] = (uint32_t)src;
    w[n++] = (uint32_t)(dst >> 32) & 0xFFu;    /* OFFSET_OUT_UPPER */
    w[n++] = (uint32_t)dst;
    w[n++] = (uint32_t)line;                   /* PITCH_IN */
    w[n++] = (uint32_t)line;                   /* PITCH_OUT */
    w[n++] = (uint32_t)line;                   /* LINE_LENGTH_IN */
    w[n++] = (uint32_t)(bytes / line);         /* LINE_COUNT */
    w[n++] = NV_PB_INC(SUBC_CE, 0x240, 3);
    w[n++] = (uint32_t)(sva >> 32) & 0xFFu;
    w[n++] = (uint32_t)sva;
    w[n++] = v;
    w[n++] = NV_PB_INC(SUBC_CE, 0x300, 1);
    w[n++] = LAUNCH_COPY | LAUNCH_SEM;
    if (nv_chan_push(g, c, w, n) != 0 || nv_chan_kick(g, c) != 0) return -1;
    return nv_vram_wait(g, ce->sem, v, timeout_us, 0);
}

/* ---- the commands ---- */

static uint64_t ptimer_ns(const nv_gpu *g) {
    uint32_t hi, lo;
    do {
        hi = nv_rd32(g, 0x009410);
        lo = nv_rd32(g, 0x009400);
    } while (hi != nv_rd32(g, 0x009410));
    return ((uint64_t)hi << 32) | lo;
}

static void hx(const char *k, uint64_t v, int digits) {
    nv_puts(k);
    nv_puts("0x");
    nv_put_hex(v, digits);
}

static void put_rate(const char *what, uint64_t bytes, uint64_t ns) {
    nv_puts(what);
    nv_put_dec(bytes >> 20);
    nv_puts(" MB in ");
    nv_put_dec(ns / 1000u);
    nv_puts(" us");
    if (ns) {
        nv_puts(" = ");
        nv_put_dec(bytes * 1000u / ns);   /* bytes/ns * 1000 = MB/s (decimal) */
        nv_puts(" MB/s");
    }
    nv_puts("\r\n");
}

/* host buffers for the commands, allocated once per size class (never freed) */
static uint32_t *g_buf[2];
static uint64_t g_buf_pa[2], g_buf_len;

static int bufs(uint64_t bytes) {
    if (g_buf_len >= bytes) return 0;
    for (int i = 0; i < 2; i++) {
        g_buf[i] = nv_dma_alloc(bytes, &g_buf_pa[i]);
        if (!g_buf[i]) { g_buf_len = 0; return -1; }
    }
    g_buf_len = bytes;
    return 0;
}

static uint64_t vram_bytes(const nv_gpu *g) {
    uint32_t fbp[NV_MAX_FBP];
    int n;
    return (uint64_t)nv_vram_mb(g, fbp, &n) << 20;
}

static const nv_gpu *die_ce(int die, nv_ce **ce) {
    const nv_gpu *g = &g_nv.gpu[die];
    nv_chipinfo ci;
    if (!nv_chip_ok(g, 0)) { nv_puts("  gpu: BAR0 not reachable\r\n"); return 0; }
    nv_pramin_forget(g);
    nv_chip_read(g, &ci);
    if (!ci.posted) { nv_puts("  gpu: not POSTed: run gpu devinit N run first\r\n"); return 0; }
    *ce = nv_ce_up(g);
    if (!*ce) { nv_puts("    CE FAILED: PFIFO, CE0 reset, bus mastering or the channel\r\n"); return 0; }
    hx("    CE0 channel 2, bus mastering on, sysmem flush page ", (*ce)->flush_page, 10);
    nv_puts("\r\n");
    return g;
}

static void cmd_test(const nv_gpu *g, nv_ce *ce, uint32_t mb) {
    uint64_t bytes = (uint64_t)(mb ? mb : 16) << 20, t0, t1;
    uint64_t r1 = 0, r2 = NV_ARENA_BASE + NV_ARENA_SIZE;   /* below and above the arena */
    if (bytes > NV_ARENA_BASE || r2 + bytes > vram_bytes(g)) { nv_puts("    too big: at most 16 MB\r\n"); return; }
    if (bufs(bytes) != 0) { nv_puts("    no host RAM for the buffers\r\n"); return; }
    uint32_t *a = g_buf[0], *b = g_buf[1], n = (uint32_t)(bytes / 4u), bad = 0;
    for (uint32_t i = 0; i < n; i++) { a[i] = nv_vram_pattern((uint64_t)i * 4u, 0); b[i] = 0; }
    t0 = ptimer_ns(g);
    int rc = nv_ce_copy(g, ce, r1, NV_CE_VRAM, g_buf_pa[0], NV_CE_HOST, bytes, 5000000);
    t1 = ptimer_ns(g);
    if (rc) { nv_puts("    host -> VRAM: the copy never finished\r\n"); return; }
    put_rate("    host -> VRAM: ", bytes, t1 - t0);
    for (uint32_t k = 0; k < 3; k++) {   /* what PRAMIN reads there */
        uint64_t o = k == 0 ? 0 : k == 1 ? bytes / 2 : bytes - 4;
        bad += nv_vram_rd32(g, r1 + o) != a[o / 4];
    }
    t0 = ptimer_ns(g);
    rc = nv_ce_copy(g, ce, r2, NV_CE_VRAM, r1, NV_CE_VRAM, bytes, 5000000);
    t1 = ptimer_ns(g);
    if (rc) { nv_puts("    VRAM -> VRAM: the copy never finished\r\n"); return; }
    put_rate("    VRAM -> VRAM: ", bytes, t1 - t0);
    t0 = ptimer_ns(g);
    rc = nv_ce_copy(g, ce, g_buf_pa[1], NV_CE_HOST, r2, NV_CE_VRAM, bytes, 5000000);
    t1 = ptimer_ns(g);
    if (rc) { nv_puts("    VRAM -> host: the copy never finished\r\n"); return; }
    put_rate("    VRAM -> host: ", bytes, t1 - t0);
    uint32_t diff = 0;
    for (uint32_t i = 0; i < n; i++) diff += b[i] != a[i];
    nv_puts("    PRAMIN spot reads: ");
    nv_puts(bad ? "WRONG" : "ok");
    nv_puts(", host buffer after the round trip: ");
    nv_put_dec(diff);
    nv_puts(" of ");
    nv_put_dec(n);
    nv_puts(" words differ\r\n");
    nv_puts(bad || diff ? "    CE FAILED\r\n" : "    CE OK: host -> VRAM -> VRAM -> host, every word back\r\n");
}

/* every dword outside the arena, or the first limit bytes of VRAM */
static void cmd_vram(const nv_gpu *g, nv_ce *ce, uint32_t mb) {
    uint64_t end = vram_bytes(g);
    if (mb && ((uint64_t)mb << 20) < end) end = (uint64_t)mb << 20;
    if (!end || bufs(NV_CE_CHUNK) != 0) { nv_puts("    no VRAM size or no host RAM\r\n"); return; }
    uint64_t wr_ns = 0, rd_ns = 0, moved = 0, errors = 0, bad_at = 0;
    uint32_t bad_want = 0, bad_got = 0;
    uint64_t start = ptimer_ns(g);
    for (int inv = 0; inv < 2; inv++)
        for (int phase = 0; phase < 2; phase++)
            for (uint64_t at = 0; at < end;) {
                if (at >= NV_ARENA_BASE && at < NV_ARENA_BASE + NV_ARENA_SIZE) { at = NV_ARENA_BASE + NV_ARENA_SIZE; continue; }
                uint64_t len = end - at, stop = at < NV_ARENA_BASE ? NV_ARENA_BASE : end;
                if (len > stop - at) len = stop - at;
                if (len > NV_CE_CHUNK) len = NV_CE_CHUNK;
                uint32_t n = (uint32_t)(len / 4u), *a = g_buf[0], *b = g_buf[1];
                if (phase == 0)
                    for (uint32_t i = 0; i < n; i++) a[i] = nv_vram_pattern(at + (uint64_t)i * 4u, inv);
                uint64_t t0 = ptimer_ns(g);
                int rc = phase == 0 ? nv_ce_copy(g, ce, at, NV_CE_VRAM, g_buf_pa[0], NV_CE_HOST, len, 5000000)
                                    : nv_ce_copy(g, ce, g_buf_pa[1], NV_CE_HOST, at, NV_CE_VRAM, len, 5000000);
                uint64_t t1 = ptimer_ns(g);
                if (rc) { hx("    copy FAILED at ", at, 10); nv_puts("\r\n"); return; }
                if (phase == 0) wr_ns += t1 - t0; else rd_ns += t1 - t0;
                moved += len;
                if (phase == 1)
                    for (uint32_t i = 0; i < n; i++)
                        if (b[i] != nv_vram_pattern(at + (uint64_t)i * 4u, inv)) {
                            if (!errors++) {
                                bad_at = at + (uint64_t)i * 4u;
                                bad_want = nv_vram_pattern(bad_at, inv);
                                bad_got = b[i];
                            }
                        }
                at += len;
            }
    uint64_t tested = end > NV_ARENA_BASE + NV_ARENA_SIZE ? end - NV_ARENA_SIZE : (end < NV_ARENA_BASE ? end : NV_ARENA_BASE);
    nv_puts("    tested ");
    nv_put_dec(tested >> 20);
    nv_puts(" MiB (all but the driver's arena), pattern + inverse, ");
    nv_put_dec((ptimer_ns(g) - start) / 1000000u);
    nv_puts(" ms in all\r\n");
    put_rate("    CE host -> VRAM: ", moved / 2, wr_ns);
    put_rate("    CE VRAM -> host: ", moved / 2, rd_ns);
    if (errors) {
        hx("    first BAD at ", bad_at, 10);
        hx(": wrote ", bad_want, 8);
        hx(" read ", bad_got, 8);
        nv_puts("\r\n    VRAM FAILED: ");
        nv_put_dec(errors);
        nv_puts(" words differ\r\n");
    } else {
        nv_puts("    VRAM OK: every dword read back as written, twice\r\n");
    }
}

void nv_cmd_ce(int die, const char *op, uint32_t mb) {
    nv_ce *ce = 0;
    const nv_gpu *g = die_ce(die, &ce);
    if (!g) return;
    if (op[0] == 't') cmd_test(g, ce, mb);
    else cmd_vram(g, ce, mb);
}
