/*
 * test_kbin.c — NVKB images checked, loaded and launched (nv_kbin.c) on the fake die, the grid run by
 * the functional SM (fake_sm.c)
 *
 *   make test-nvk80
 */

#include "fake_nv.h"
#include "fake_pgraph.h"
#include "fixture.h"
#include "kitchen.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

static const nv_gpu *board(void) {
    fake_k80_board();
    fake_fifo_init();
    fake_gr_init(5);
    fake.fifo = 1;
    fake.vram_mb = FAKE_VRAM_MB;
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    fake_set_reg(0, 0x100800, 6);
    nv_scan();
    const nv_gpu *g = &g_nv.gpu[0];
    nv_fifo_of(g)->ready = 0;
    nv_pramin_forget(g);
    nv_pgob_result pr;
    nv_gr_pgob(g, &pr);
    return g;
}

/* ---- parse: each rule, on a copy of the fixture with one field changed and the checksum made good ---- */

static uint8_t g_img[4096];
static uint32_t g_n;

static void img_reset(void) {
    g_n = sizeof nvkb_fixture;
    memcpy(g_img, nvkb_fixture, g_n);
}
static uint32_t rd(uint32_t off) { uint32_t v; memcpy(&v, g_img + off, 4); return v; }
static void wr(uint32_t off, uint32_t v) { memcpy(g_img + off, &v, 4); }
static void seal(void) { wr(NVKB_H_CHECKSUM * 4u, nvkb_fnv1a(g_img, g_n)); }
static int parse(void) { nv_kbin k; return nv_kbin_parse(g_img, g_n, &k); }
static int with_hdr(int word, uint32_t v) { img_reset(); wr((uint32_t)word * 4u, v); seal(); return parse(); }

static void test_parse(void) {
    nv_kbin k;
    img_reset();
    CHECK(nv_kbin_parse(g_img, g_n, &k) == NV_KBIN_OK, "the fixture image parses");
    CHECK(k.regs == 8 && k.block[0] == 128 && k.nparams == 2 && k.code_bytes == 88 && !strcmp(k.name, "fixture"),
          "its header: 8 registers, 128 threads, 2 parameters, 88 bytes of code");
    CHECK(nv_kbin_parse(g_img, NVKB_HDR_BYTES - 4, &k) == NV_KBIN_SHORT, "short");
    CHECK(with_hdr(NVKB_H_MAGIC, 0x12345678u) == NV_KBIN_MAGIC, "magic");
    CHECK(with_hdr(NVKB_H_VERSION, 2u | NVKB_ISA_GK110 << 16) == NV_KBIN_VERSION, "version");
    CHECK(with_hdr(NVKB_H_VERSION, NVKB_VERSION | 0x50u << 16) == NV_KBIN_VERSION, "another ISA");
    CHECK(with_hdr(NVKB_H_FLAGS, 1) == NV_KBIN_VERSION, "flags we don't know");
    CHECK(with_hdr(NVKB_H_SIZE, g_n + 8) == NV_KBIN_SIZE, "size");
    img_reset();
    g_img[NVKB_HDR_BYTES + 20] ^= 1;   /* a code byte, checksum left as it was */
    CHECK(parse() == NV_KBIN_SUM, "a flipped code byte: checksum");
    CHECK(with_hdr(NVKB_H_CODE_BYTES, 84) == NV_KBIN_CODE, "code not whole instructions");
    CHECK(with_hdr(NVKB_H_CODE_BYTES, 0) == NV_KBIN_CODE, "no code");
    CHECK(with_hdr(NVKB_H_CODE_OFF, 4000) == NV_KBIN_CODE, "code past the end");
    img_reset();
    wr(NVKB_HDR_BYTES + 64 + 4, 0x18000000u);   /* the second group's sched word replaced */
    seal();
    CHECK(parse() == NV_KBIN_SCHED, "a group without its sched word");
    CHECK(with_hdr(NVKB_H_REGS, 0) == NV_KBIN_REGS, "0 registers");
    CHECK(with_hdr(NVKB_H_REGS, 256) == NV_KBIN_REGS, "256 registers");
    CHECK(with_hdr(NVKB_H_REGS, 255) == NV_KBIN_OK, "255 registers at 128 threads: 32,640 fit");
    img_reset();
    wr(NVKB_H_REGS * 4u, 128);
    wr(NVKB_H_BLOCK_X * 4u, 1024);
    seal();
    CHECK(parse() == NV_KBIN_REGS, "1024 threads x 128 registers: past 64K");
    CHECK(with_hdr(NVKB_H_BLOCK_X, 0) == NV_KBIN_BLOCK, "no threads");
    CHECK(with_hdr(NVKB_H_BLOCK_X, 1025) == NV_KBIN_BLOCK, "1025 threads");
    CHECK(with_hdr(NVKB_H_SHARED, 48 * 1024 + 4) == NV_KBIN_SHARED, "shared past 48 KB");
    CHECK(with_hdr(NVKB_H_SHARED, 48 * 1024) == NV_KBIN_OK, "48 KB shared");
    CHECK(with_hdr(NVKB_H_LOCAL, 16) == NV_KBIN_LOCAL, "local memory");
    CHECK(with_hdr(NVKB_H_CB0_BYTES, 0) == NV_KBIN_CB0, "no cb0");
    CHECK(with_hdr(NVKB_H_CB0_BYTES, 20) == NV_KBIN_CB0, "cb0 not a multiple of 16");
    CHECK(with_hdr(NVKB_H_NPARAMS, 40) == NV_KBIN_PARAMS, "more parameters than allowed");
    img_reset();
    uint32_t p = rd(NVKB_H_PARAM_OFF * 4u);
    wr(p + 16 + NVKB_P_CB0 * 4u, 4);   /* pattern (u32) onto out's high word */
    seal();
    CHECK(parse() == NV_KBIN_PARAMS, "parameters overlapping");
    img_reset();
    wr(p + NVKB_P_CB0 * 4u, 12);       /* out (u64) at 12: past cb0's 16 bytes, and unaligned */
    seal();
    CHECK(parse() == NV_KBIN_PARAMS, "a u64 parameter outside cb0");
    img_reset();
    wr(p + NVKB_P_KIND * 4u, 9);
    seal();
    CHECK(parse() == NV_KBIN_PARAMS, "an unknown parameter kind");
    img_reset();
    wr(p + NVKB_P_NAME * 4u, g_n + 10);
    seal();
    CHECK(parse() == NV_KBIN_PARAMS, "a parameter name outside the image");
    img_reset();
    wr(NVKB_H_CONST_BYTES * 4u, 4);
    wr(NVKB_H_CONST_CB0 * 4u, 8);      /* onto pattern */
    seal();
    CHECK(parse() == NV_KBIN_CONST, "constant data over a parameter");
    CHECK(with_hdr(NVKB_H_NAME_OFF, g_n) == NV_KBIN_NAME, "no name");
    CHECK(!strcmp(nv_kbin_why(NV_KBIN_SCHED), "a code group without its sched word"), "reasons are words");
}

/* ---- load and launch ---- */

static uint32_t f2u(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }

#define KX 3
#define KY 2
#define KT (KX * KY * 64)

/* what kitchen.kas computes, in C */
static void kitchen_want(const uint32_t *in, uint32_t add, float scale, uint32_t *want) {
    for (uint32_t i = 0; i < KT; i++) {
        uint32_t v = in[(i & ~63u) | (63u - (i & 63u))], s = 0;
        for (int b = 0; b < 4; b++) s += (v >> (8 * b)) & 0xffu;
        volatile float f = (float)s;
        volatile float fs = f * scale;
        want[4 * i] = v + add + 7;
        want[4 * i + 1] = s;
        want[4 * i + 2] = f2u(fs);
        want[4 * i + 3] = i ^ 1u;
    }
}

static void test_launch(void) {
    const nv_gpu *g = board();
    nv_cmd("gr 0 ctx");
    nv_grctx *r = nv_grctx_of(g);
    nv_kernel *k = nv_kernel_of(g);
    CHECK(r->ready, "golden context and compute channel");
    fake_out_clear();
    nv_cmd("gr 0 kernel");
    CHECK(fake_out_has("2048 of 2048 words") && k->fixture.code_at == 0, "the fixture first, at PROGRAM_OFFSET 0");

    nv_kmod m;
    CHECK(nv_kmod_load(g, k, &m, nvkb_kitchen, sizeof nvkb_kitchen) == NV_KBIN_OK, "kitchen loads");
    CHECK(m.code_at == 0x100 && k->code_used > 0x100, "second kernel after the first, 256-aligned");
    CHECK(nv_vram_rd32(g, m.cb0 + m.kb.const_cb0) == 7, "its constant copied into cb0");
    uint64_t in = nv_vram_alloc(g, KT * 4u, 0x1000), out = nv_vram_alloc(g, KT * 16u, 0x1000);
    static uint32_t hin[KT], want[4 * KT];
    for (uint32_t i = 0; i < KT; i++) {
        hin[i] = i * 0x01030507u + 0x89abcdefu;
        nv_vram_wr32(g, in + 4u * i, hin[i]);
    }
    kitchen_want(hin, 0x1000, 0.375f, want);
    nv_klaunch l;
    memset(&l, 0, sizeof l);
    l.grid[0] = KX;
    l.grid[1] = KY;
    l.grid[2] = 1;
    l.arg[0] = nv_arena_va(in) | 0xab00000000ull;   /* a high word the kernel ignores (it addresses with 32 bits) */
    l.arg[1] = nv_arena_va(out);
    l.arg[2] = 0x1000;
    l.arg[3] = f2u(0.375f);
    l.arg[4] = KX;
    l.nargs = 5;
    l.launches = 3;
    int rc = nv_kmod_launch(g, r, k, &m, &l);
    if (fake_pgraph.launch_err) printf("    launch_err %d sm %s at 0x%llx\n", fake_pgraph.launch_err,
                                       fake_sm_why(fake_pgraph.sm.err), (unsigned long long)fake_pgraph.sm.err_pc);
    CHECK(rc == 0 && l.stage == NV_KERNEL_CHECK, "three launches in one kick, the last released");
    int good = 0;
    for (uint32_t i = 0; i < 4 * KT; i++) good += nv_vram_rd32(g, out + 4u * i) == want[i];
    CHECK(good == 4 * KT, "every output word: parameters, constant, shared + barrier, loop, f32, shfl, 2D grid");
    CHECK(l.ts[0] && l.ts[1] > l.ts[0] && l.ts[2] > l.ts[1], "each release carries a later timestamp");
    CHECK(l.ts[2] == fake_pgraph.clock, "the last timestamp, read from words 2-3 of its release");
    CHECK(nv_vram_rd32(g, m.cb0) == (uint32_t)nv_arena_va(in) && nv_vram_rd32(g, m.cb0 + 4) == 0xab,
          "a u64 parameter: both words in cb0");
    CHECK(fake_vram_rd(k->sem + 32) == k->seq && fake_vram_rd(k->sem) == k->seq - 2, "payloads in launch order");
    uint32_t q[64];
    for (int i = 0; i < 64; i++) q[i] = nv_vram_rd32(g, k->qmd + 2u * 256u + 4u * (uint32_t)i);
    CHECK(q[8] == 0x100 && q[12] == KX && (q[13] & 0xffff) == KY && (q[18] >> 16) == 64, "QMD: offset, grid, block");
    CHECK((q[17] & 0x3ffff) == 0x6000 && ((q[20] >> 29) & 7) == 2 && (q[46] >> 24) == m.kb.regs,
          "QMD: 24 KB shared, the 32 KB L1 split, the image's registers");
    CHECK(!(q[24] >> 31), "QMD: four-word releases");
    CHECK(((q[45] >> 27) & 0x1f) == 1 && m.kb.barriers == 1, "QMD: one barrier (kitchen's bar sync 0)");

    l.nargs = 4;
    CHECK(nv_kmod_launch(g, r, k, &m, &l) != 0 && l.stage == NV_KERNEL_ALLOC, "wrong argument count: refused");
    l.nargs = 5;
    l.launches = NV_KLAUNCH_MAX + 1;
    CHECK(nv_kmod_launch(g, r, k, &m, &l) != 0, "too many launches: refused");
    l.launches = 1;
    l.grid[1] = 0;
    CHECK(nv_kmod_launch(g, r, k, &m, &l) != 0, "an empty grid: refused");
    l.grid[1] = KY;

    /* the SM refuses a register past the QMD's count: an image that says fewer than its code uses */
    static uint8_t few[sizeof nvkb_kitchen];
    memcpy(few, nvkb_kitchen, sizeof few);
    uint32_t v = 8;
    memcpy(few + NVKB_H_REGS * 4u, &v, 4);
    v = nvkb_fnv1a(few, sizeof few);
    memcpy(few + NVKB_H_CHECKSUM * 4u, &v, 4);
    nv_kmod mf;
    CHECK(nv_kmod_load(g, k, &mf, few, sizeof few) == NV_KBIN_OK, "an image claiming 8 registers loads");
    l.timeout_us = 1000;
    CHECK(nv_kmod_launch(g, r, k, &mf, &l) != 0 && l.stage == NV_KERNEL_WAIT && fake_pgraph.sm.err == FSM_REG,
          "its grid faults on $r8 and never releases");
    l.timeout_us = 0;

    /* the channel made again resets the arena: the loaded kernels are gone, launching one is refused,
     * the fixture is loaded again by itself */
    uint32_t gen = k->gen;
    nv_cmd("gr 0 ctx");
    CHECK(nv_kmod_launch(g, r, k, &m, &l) != 0, "a module from before the arena reset: refused");
    fake_out_clear();
    nv_cmd("gr 0 kernel 4");
    CHECK(k->gen != gen && k->fixture.gen == k->gen && fake_out_has("2048 of 2048 words"), "fixture reloaded");
    CHECK(fake_out_has("4 launches") && fake_out_has("launch to launch"), "gr 0 kernel 4: timestamps printed");
    fake_out_clear();
    nv_cmd("gr 0 kernel 17");
    CHECK(fake_out_has("LAUNCHES 1..16"), "17 launches: usage");
}

int main(void) {
    test_parse();
    test_launch();
    printf("nv kbin tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
