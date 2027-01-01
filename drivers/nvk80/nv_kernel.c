/*
 * nv_kernel.c — the first kernel on the die: a launch descriptor (QMD) for a tiny Kepler kernel on
 * KEPLER_COMPUTE_B, its output read back
 *
 *   gpu gr N kernel     (after gpu gr N ctx) 16 CTAs of 128 threads; thread i of the grid writes
 *                       pattern ^ i to out[i]; all 2048 words compared, the grid's end seen by the
 *                       QMD's release semaphore
 *
 * The kernel is a test fixture, not a kernel path: its machine code is the 11 words below, written
 * in envytools' GK110 assembly (envyas -m gk110, envytools commit f102b823, MIT) and checked by
 * disassembling the words back with envydis, which printed the same program. The listing is in
 * K_PATTERN. How later kernels get their code is a later decision.
 *
 * The launch is Mesa's for this class (src/gallium/drivers/nouveau/nvc0/nve4_compute.c,
 * nve4_screen_compute_setup + nve4_launch_grid + nve4_compute_setup_launch_desc, MIT): local
 * memory (TEMP) and the per-MP TEMP sizes, the local and shared windows, the code address, method
 * 0x310 and the 64 writes to 0x248 that Mesa makes for GK110, then LAUNCH_DESC_ADDRESS (QMD >> 8),
 * LAUNCH = 3, SERIALIZE. The QMD layout (version 00_06) is NVIDIA's open-gpu-doc cla1c0qmd.h (MIT);
 * the field values are Mesa's. Mesa's notice (Copyright 2012 Nouveau Project):
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Christoph Bumiller
 */

#include "nv_internal.h"

#define PTIMER_LO   0x009400u
#define PTIMER_HI   0x009410u
#define SUBC_CP     1
/* push buffer method header, non-incrementing (NVA06F_DMA_SEC_OP_NON_INC_METHOD) */
#define PB_NINC(subc, mthd, n) (0x60000000u | ((uint32_t)(n) << 16) | ((uint32_t)(subc) << 13) | ((uint32_t)(mthd) >> 2))

/* KEPLER_COMPUTE_B methods (Mesa nve4_compute.xml.h, nv_object.xml.h) */
#define CP_SERIALIZE           0x0110
#define CP_SHARED_BASE         0x0214
#define CP_FIRMWARE_0248       0x0248
#define CP_LAUNCH_DESC_ADDRESS 0x02b4
#define CP_LAUNCH              0x02bc
#define CP_MP_TEMP_SIZE(i)     (0x02e4u + 0xcu * (i))   /* HIGH, LOW, MASK */
#define CP_UNK0310             0x0310
#define CP_LOCAL_BASE          0x077c
#define CP_TEMP_ADDRESS        0x0790                   /* HIGH, LOW */
#define CP_CODE_ADDRESS        0x1608                   /* HIGH, LOW */
#define CP_TEX_CB_INDEX        0x2608

#define K_CTAS        16
#define K_THREADS     128      /* the kernel's shl 0x7: one CTA is 128 threads */
#define K_WORDS       (K_CTAS * K_THREADS)
#define K_PATTERN_XOR 0x5a5a0000u
#define K_REGS        8        /* $r0..$r4 used; allocated in 8s */
#define TLS_PER_MP    0x20000u /* 64 warps x a 0x800 call/return stack, Mesa's CRS size, no local memory */
#define TLS_MPS       16       /* room for every MP id of a GK110-class die (15 SMX) */

/* The fixture. Each 64-byte group starts with a scheduling word: 0x08 << 56 plus 7 issue delays, one
 * per instruction (Mesa's emitter: byte i at bit 2 + 8i, 0x20 | stall cycles); 0x3f for all, the
 * longest stall, as nothing here is timing-critical. Words as 64-bit instructions, low word first. */
static const uint32_t K_PATTERN[] = {
    0xfcfcfcfc, 0x08fcfcfc,   /* sched 0x3f 0x3f 0x3f 0x3f 0x3f 0x3f 0x3f */
    0x109c0002, 0x86400000,   /* mov b32 $r0 $tidx                         thread in the CTA */
    0x129c0006, 0x86400000,   /* mov b32 $r1 $ctaidx                       CTA in the grid */
    0x001c000a, 0x64c03c00,   /* mov b32 $r2 c0[0x0]                       out (VA, below 4 GB) */
    0x011c0012, 0x64c03c00,   /* mov b32 $r4 c0[0x8]                       pattern */
    0x001c0402, 0xe0c01c00,   /* add b32 $r0 (shl $r1 0x7) $r0             i = ctaid * 128 + tid */
    0x011c000a, 0xe0c00800,   /* add b32 $r2 (shl $r0 0x2) $r2             &out[i] */
    0x001c1012, 0xe2002000,   /* xor b32 $r4 $r4 $r0                       pattern ^ i */
    0xfcfcfcfc, 0x08fcfcfc,   /* sched 0x3f 0x3f 0x3f 0x3f 0x3f 0x3f 0x3f */
    0x001c0810, 0xe4000000,   /* st b32 wb g[$r2] $r4                      out[i] = pattern ^ i */
    0x001c003c, 0x18000000,   /* exit */
};
#define K_PATTERN_N (sizeof(K_PATTERN) / sizeof(K_PATTERN[0]))

void nv_kernel_fixture(const uint32_t **words, uint32_t *n) {
    *words = K_PATTERN;
    *n = (uint32_t)K_PATTERN_N;
}

static uint64_t ptimer_ns(const nv_gpu *g) {
    uint32_t hi, lo;
    do {
        hi = nv_rd32(g, PTIMER_HI);
        lo = nv_rd32(g, PTIMER_LO);
    } while (hi != nv_rd32(g, PTIMER_HI));
    return ((uint64_t)hi << 32) | lo;
}

/* a QMD field: bits [hi:lo] of the 2048-bit descriptor (open-gpu-doc's MW(hi:lo)), within one word */
static void mw(uint32_t q[NV_QMD_WORDS], uint32_t hi, uint32_t lo, uint32_t v) {
    uint32_t w = lo / 32u, s = lo % 32u, bits = hi - lo + 1u;
    uint32_t m = bits >= 32u ? 0xffffffffu : ((1u << bits) - 1u) << s;
    q[w] = (q[w] & ~m) | ((v << s) & m);
}

/* nve4_compute_setup_launch_desc's fields (QMD version 00_06; every other bit 0) */
void nv_qmd_build(uint32_t q[NV_QMD_WORDS], uint64_t cb0, uint32_t cb0_size, uint64_t sem, uint32_t payload,
                  uint32_t ctas, uint32_t threads, uint32_t regs) {
    for (uint32_t i = 0; i < NV_QMD_WORDS; i++) q[i] = 0;
    for (uint32_t b = 250; b <= 255; b++)   /* invalidate the texture, shader data, instruction, constant caches */
        mw(q, b, b, 1);
    mw(q, 202, 202, 1);                    /* SEMAPHORE_RELEASE_ENABLE0 */
    mw(q, 287, 256, 0);                    /* PROGRAM_OFFSET: the kernel starts at CODE_ADDRESS */
    mw(q, 366, 366, 1);                    /* RELEASE_MEMBAR_TYPE: FE_SYSMEMBAR */
    mw(q, 369, 368, 1);                    /* CWD_MEMBAR_TYPE: L1_SYSMEMBAR */
    mw(q, 378, 378, 1);                    /* API_VISIBLE_CALL_LIMIT: NO_CHECK */
    mw(q, 415, 384, ctas);                 /* CTA_RASTER_WIDTH */
    mw(q, 431, 416, 1);                    /* CTA_RASTER_HEIGHT */
    mw(q, 447, 432, 1);                    /* CTA_RASTER_DEPTH */
    mw(q, 561, 544, 0);                    /* SHARED_MEMORY_SIZE */
    mw(q, 607, 592, threads);              /* CTA_THREAD_DIMENSION0 */
    mw(q, 623, 608, 1);
    mw(q, 639, 624, 1);
    mw(q, 640, 640, 1);                    /* CONSTANT_BUFFER_VALID(0) */
    mw(q, 671, 669, 1);                    /* L1_CONFIGURATION: 16 KB directly addressable */
    mw(q, 767, 736, (uint32_t)sem);        /* RELEASE0_ADDRESS */
    mw(q, 775, 768, (uint32_t)(sem >> 32) & 0xffu);
    mw(q, 799, 799, 1);                    /* RELEASE0_STRUCTURE_SIZE: ONE_WORD */
    mw(q, 831, 800, payload);              /* RELEASE0_PAYLOAD */
    mw(q, 959, 928, (uint32_t)cb0);        /* CONSTANT_BUFFER_ADDR_LOWER(0) */
    mw(q, 967, 960, (uint32_t)(cb0 >> 32) & 0xffu);
    mw(q, 974, 974, 1);                    /* CONSTANT_BUFFER_INVALIDATE(0) */
    mw(q, 991, 975, cb0_size);             /* CONSTANT_BUFFER_SIZE(0), bytes */
    mw(q, 1463, 1440, 0);                  /* SHADER_LOCAL_MEMORY_LOW_SIZE */
    mw(q, 1495, 1472, 0);                  /* SHADER_LOCAL_MEMORY_HIGH_SIZE */
    mw(q, 1503, 1496, regs);               /* REGISTER_COUNT */
    mw(q, 1527, 1504, 0x800);              /* SHADER_LOCAL_MEMORY_CRS_SIZE */
    mw(q, 1535, 1528, 0x30);               /* SASS_VERSION */
}

/* nve4_screen_compute_setup's methods, once per channel */
static uint32_t cp_setup(const nv_kernel *k, uint32_t *w) {
    uint32_t n = 0;
    uint64_t tls = nv_arena_va(k->tls), code = nv_arena_va(k->code);
    w[n++] = NV_PB_INC(SUBC_CP, CP_TEMP_ADDRESS, 2);
    w[n++] = (uint32_t)(tls >> 32);
    w[n++] = (uint32_t)tls;
    for (uint32_t i = 0; i < 2; i++) {
        w[n++] = NV_PB_INC(SUBC_CP, CP_MP_TEMP_SIZE(i), 3);
        w[n++] = 0;
        w[n++] = TLS_PER_MP & ~0x7fffu;
        w[n++] = 0xff;
    }
    w[n++] = NV_PB_INC(SUBC_CP, CP_LOCAL_BASE, 1);
    w[n++] = 0xffu << 24;
    w[n++] = NV_PB_INC(SUBC_CP, CP_SHARED_BASE, 1);
    w[n++] = 0xfeu << 24;
    w[n++] = NV_PB_INC(SUBC_CP, CP_CODE_ADDRESS, 2);
    w[n++] = (uint32_t)(code >> 32);
    w[n++] = (uint32_t)code;
    w[n++] = NV_PB_INC(SUBC_CP, CP_UNK0310, 1);
    w[n++] = 0x400;   /* GK110 and later (Mesa: 0x300 before) */
    w[n++] = PB_NINC(SUBC_CP, CP_FIRMWARE_0248, 64);
    for (int i = 63; i >= 0; i--) w[n++] = 0x38000u | (uint32_t)i;
    w[n++] = NV_PB_INC(SUBC_CP, CP_SERIALIZE, 1);
    w[n++] = 0;
    w[n++] = NV_PB_INC(SUBC_CP, CP_TEX_CB_INDEX, 1);
    w[n++] = 7;
    return n;
}

static nv_kernel g_kernel[NV_MAX_GPUS];

nv_kernel *nv_kernel_of(const nv_gpu *g) { return &g_kernel[g - g_nv.gpu]; }

/* Launch the fixture on the compute channel of r (nv_gr_golden made it) and check every word.
 * 0 = all K_WORDS words right; k says what happened. */
int nv_gr_kernel(const nv_gpu *g, nv_grctx *r, nv_kernel *k) {
    uint32_t q[NV_QMD_WORDS], w[128], n = 0;
    k->stage = NV_KERNEL_ALLOC;
    if (!r->ready || !r->cchan) return -1;
    if (!k->code) {
        k->code = nv_vram_alloc(g, 0x1000, 0x1000);
        k->cb0 = nv_vram_alloc(g, 0x100, 0x100);
        k->qmd = nv_vram_alloc(g, 0x100, 0x100);
        k->sem = nv_vram_alloc(g, 0x100, 0x100);
        k->out = nv_vram_alloc(g, K_WORDS * 4u, 0x1000);
        k->tls = nv_vram_alloc(g, TLS_PER_MP * TLS_MPS, 0x20000);
        if (!k->code || !k->cb0 || !k->qmd || !k->sem || !k->out || !k->tls) { k->code = 0; return -1; }
    }
    k->words = K_WORDS;
    k->good = k->first_bad = 0;
    k->seq++;
    k->stage = NV_KERNEL_UPLOAD;
    for (uint32_t i = 0; i < K_PATTERN_N; i++) nv_vram_wr32(g, k->code + i * 4u, K_PATTERN[i]);
    uint64_t out = nv_arena_va(k->out);
    nv_vram_wr32(g, k->cb0 + 0x0, (uint32_t)out);
    nv_vram_wr32(g, k->cb0 + 0x4, (uint32_t)(out >> 32));
    nv_vram_wr32(g, k->cb0 + 0x8, K_PATTERN_XOR);
    nv_vram_fill(g, k->out, K_WORDS * 4u, 0xdeaddeadu);
    nv_vram_wr32(g, k->sem, 0);
    nv_qmd_build(q, nv_arena_va(k->cb0), 0x100, nv_arena_va(k->sem), k->seq, K_CTAS, K_THREADS, K_REGS);
    for (uint32_t i = 0; i < NV_QMD_WORDS; i++) nv_vram_wr32(g, k->qmd + i * 4u, q[i]);

    k->stage = NV_KERNEL_LAUNCH;
    if (!r->bound_class) {
        w[n++] = NV_PB_INC(SUBC_CP, 0x000, 1);
        w[n++] = 0xa1c0u;
        r->bound_class = 1;
    }
    if (!k->setup_done) {
        n += cp_setup(k, w + n);
        k->setup_done = 1;
    }
    w[n++] = NV_PB_INC(SUBC_CP, CP_LAUNCH_DESC_ADDRESS, 1);
    w[n++] = (uint32_t)(nv_arena_va(k->qmd) >> 8);
    w[n++] = NV_PB_INC(SUBC_CP, CP_LAUNCH, 1);
    w[n++] = 3;
    w[n++] = NV_PB_INC(SUBC_CP, CP_SERIALIZE, 1);
    w[n++] = 0;
    uint64_t t0 = ptimer_ns(g);
    if (nv_chan_push(g, r->cchan, w, n) != 0 || nv_chan_kick(g, r->cchan) != 0) return -1;

    k->stage = NV_KERNEL_WAIT;
    if (nv_vram_wait(g, k->sem, k->seq, 2000000, &k->sem_seen) != 0) return -1;
    k->ns = ptimer_ns(g) - t0;

    k->stage = NV_KERNEL_CHECK;
    for (uint32_t i = 0; i < K_WORDS; i++) {
        uint32_t v = nv_vram_rd32(g, k->out + i * 4u);
        if (v == (K_PATTERN_XOR ^ i)) k->good++;
        else if (k->good == i) { k->first_bad = i; k->bad_val = v; }
    }
    if (k->good != K_WORDS) return -1;
    k->stage = NV_KERNEL_OK;
    return 0;
}

static void hx(const char *s, uint64_t v, int digits) {
    nv_puts(s);
    nv_puts("0x");
    nv_put_hex(v, digits);
}

void nv_cmd_kernel(int die) {
    const nv_gpu *g = &g_nv.gpu[die];
    nv_grctx *r = nv_grctx_of(g);
    nv_kernel *k = nv_kernel_of(g);
    if (!nv_chip_ok(g, 0)) { nv_puts("  gpu: BAR0 not reachable\r\n"); return; }
    if (!r->ready) { nv_puts("  gpu: no compute channel: run gpu gr N ctx first\r\n"); return; }
    nv_pramin_forget(g);
    int rc = nv_gr_kernel(g, r, k);
    if (k->code) {
        hx("    code at VA ", nv_arena_va(k->code), 10);
        hx(", QMD at VA ", nv_arena_va(k->qmd), 10);
        hx(", out at VA ", nv_arena_va(k->out), 10);
        nv_puts("\r\n");
    }
    if (k->stage >= NV_KERNEL_CHECK) {
        nv_puts("    grid done (QMD release semaphore) ");
        nv_put_dec(k->ns / 1000u);
        nv_puts(" us after the kick; ");
        nv_put_dec(k->good);
        nv_puts(" of ");
        nv_put_dec(k->words);
        nv_puts(" words = pattern ^ i");
        if (k->good != k->words) {
            hx("; first bad out[", k->first_bad, 4);
            hx("] = ", k->bad_val, 8);
        }
        nv_puts("\r\n");
    } else if (k->stage == NV_KERNEL_WAIT) {
        hx("    the grid never finished: release semaphore ", k->sem_seen, 8);
        hx(" (wanted ", k->seq, 8);
        nv_puts(")\r\n");
    }
    hx("    GR status 0x400700 ", nv_rd32(g, 0x400700), 8);
    hx(" intr 0x400100 ", nv_rd32(g, 0x400100), 8);
    hx(" trapped 0x400704 ", nv_rd32(g, 0x400704), 8);
    hx(" 0x400708 ", nv_rd32(g, 0x400708), 8);
    hx(" exception 0x400108 ", nv_rd32(g, 0x400108), 8);
    hx("\r\n    GPC0 exception 0x502c90 ", nv_rd32(g, 0x502c90), 8);
    hx(" TPC0 0x504508 ", nv_rd32(g, 0x504508), 8);
    hx(" MP warp error 0x504648 ", nv_rd32(g, 0x504648), 8);
    hx(" global error 0x504650 ", nv_rd32(g, 0x504650), 8);
    nv_puts(rc ? "\r\n    KERNEL FAILED\r\n"
               : "\r\n    KERNEL OK: our kernel ran on the die and wrote every word\r\n");
}
