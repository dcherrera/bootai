/*
 * test_falcon.c — host tests for nv_falcon.c / nv_fal_cmd.c against the fake engine
 *
 *   make test-nvk80
 */

#include "fake_nv.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

static const nv_gpu *board(int ngpc) {
    fake_k80_board();
    fake_gr_init(ngpc);
    nv_scan();
    return &g_nv.gpu[0];
}

/* a board after devinit and the power-gate override: what ctxctl needs */
static const nv_gpu *powered_board(int ngpc) {
    const nv_gpu *g = board(ngpc);
    nv_pgob_result pr;
    nv_gr_pgob(g, &pr);
    return g;
}

static void test_write_policy(void) {
    const nv_gpu *g = board(2);
    int w = fake.phys_writes;
    CHECK(nv_wr32(g, 0x100000, 1) == -1, "PFB refused");
    CHECK(nv_wr32(g, 0x420000, 1) == -1, "past PGRAPH refused (GR init owns 0x400000-0x41ffff, test_gr.c)");
    CHECK(nv_wr32(g, 0x580000, 1) == -1, "past the last GPC window refused");
    CHECK(nv_wr32(g, 0x3ffffc, 1) == -1, "below PGRAPH refused");
    CHECK(nv_wr32(g, NV_PSTRAPS, 1) == -1, "straps refused");
    CHECK(nv_wr32(g, NV_FECS + 2, 1) == -1, "unaligned refused");
    CHECK(fake.phys_writes == w, "a refused write reaches nothing");
    CHECK(nv_wr32(g, NV_PMC_ENABLE, 0x40001121u) == 0 && nv_wr32(g, NV_FECS + NV_FAL_MAILBOX0, 5) == 0 &&
          nv_wr32(g, NV_GPCCS_BCAST + NV_FAL_MAILBOX0, 6) == 0 && nv_wr32(g, NV_GPCCS(1) + NV_FAL_MAILBOX0, 7) == 0,
          "PMC_ENABLE, FECS, broadcast and unicast GPCCS allowed");
    CHECK(fake_gr.fecs.mbox0 == 5 && fake_gr.gpccs[0].mbox0 == 6 && fake_gr.gpccs[1].mbox0 == 7,
          "broadcast reaches GPC0, unicast only GPC1");
    fake_out_clear();
    nv_cmd("wr 0 0x100000 1");
    CHECK(fake_out_has("wr refused"), "gpu wr prints a refusal");
}

static void test_reset(void) {
    const nv_gpu *g = board(2);
    nv_falinfo fi;
    CHECK(nv_fal_info(g, NV_FECS, &fi) == -1 && nv_pri_err(fi.hwcfg), "PGRAPH off: FECS is a PRI error");
    CHECK(nv_gr_gpcs(g) == 0, "PGRAPH off: no GPC count");
    CHECK(nv_gr_reset(g) == 0 && fake_gr.on, "reset leaves PGRAPH on");
    CHECK(nv_fal_info(g, NV_FECS, &fi) == 0 && fi.imem == 0x4000 && fi.dmem == 0x1000, "FECS sizes from HWCFG");
    CHECK(nv_fal_info(g, NV_GPCCS(1), &fi) == 0 && fi.imem == 0x2000 && fi.dmem == 0x800, "GPCCS1 sizes");
    CHECK(nv_gr_gpcs(g) == 2, "two GPCs");
    fake_gr.fecs.imem[0] = 0x1234;
    CHECK(nv_gr_reset(g) == 0 && fake_gr.resets == 1 && fake_gr.fecs.imem[0] == 0xA5A5A5A5u, "a second reset clears the falcons");
}

static void test_upload(void) {
    const nv_gpu *g = board(2);
    nv_fw hub;
    uint32_t where = 0;
    nv_fw_fecs(&hub);
    nv_gr_reset(g);
    CHECK(nv_fal_upload(g, NV_FECS, &hub) == 0, "upload");
    CHECK(memcmp(fake_gr.fecs.imem, hub.code, hub.ncode * 4) == 0, "IMEM holds the code");
    CHECK(memcmp(fake_gr.fecs.dmem, hub.data, hub.ndata * 4) == 0, "DMEM holds the data");
    int tags = 1, pad = 1;
    for (uint32_t b = 0; b < (hub.ncode + 63) / 64; b++)
        tags &= fake_gr.fecs.tagged[b] && fake_gr.fecs.tag[b] == b;
    for (uint32_t i = hub.ncode; i < ((hub.ncode + 63) & ~63u); i++)
        pad &= fake_gr.fecs.imem[i] == 0;
    CHECK(tags, "a tag for every 256-byte block");
    CHECK(pad, "zero padding to a 64-word block");
    CHECK(nv_fal_verify(g, NV_FECS, &hub, &where) == 0, "read-back identical");

    uint32_t odd[70];
    for (int i = 0; i < 70; i++) odd[i] = 0x1000u + (uint32_t)i;
    nv_fw small = { odd, 70, odd, 2 };
    nv_gr_reset(g);
    CHECK(nv_fal_upload(g, NV_FECS, &small) == 0 && fake_gr.fecs.imem[69] == 0x1045u, "a 70-word image");
    pad = 1;
    for (int i = 70; i < 128; i++) pad &= fake_gr.fecs.imem[i] == 0;
    CHECK(pad && fake_gr.fecs.imem[128] == 0xA5A5A5A5u, "padded with zeros to word 128, no further");
    CHECK(fake_gr.fecs.tagged[1] && fake_gr.fecs.tag[1] == 1, "its second block tagged");
    CHECK(nv_fal_verify(g, NV_FECS, &small, &where) == 0, "padding reads back as zeros");

    fake_gr_init(2);
    nv_gr_reset(g);
    fake_gr.corrupt_gpc = -1;   /* FECS */
    fake_gr.corrupt_word = 100;
    nv_fal_upload(g, NV_FECS, &hub);
    CHECK(nv_fal_verify(g, NV_FECS, &hub, &where) == -1 && where == (0x80000000u | 400), "a bad IMEM word is found");
    fake_gr.fecs.imem[100] ^= 1;
    fake_gr.fecs.dmem[3] ^= 0x10;
    CHECK(nv_fal_verify(g, NV_FECS, &hub, &where) == -1 && where == 12, "a bad DMEM word is found");
}

static void test_probe(void) {
    const nv_gpu *g = board(2);
    fake_out_clear();
    nv_cmd("falcon 0 probe");
    CHECK(fake_out_has("probe OK") && fake_out_has("FECS   ANSWERED") && fake_out_has("GPCCS1 ANSWERED"),
          "every falcon answers");
    CHECK(fake_gr.fecs.mbox0 == 0x600dc0deu && fake_gr.gpccs[1].mbox1 == ((0x0BADCAFEu ^ (NV_GPCCS(1) << 4)) ^
          (0x5EED0000u ^ NV_GPCCS(1))), "mailboxes: done marker, nonce ^ key");
    CHECK(fake_gr.resets == 0 && fake_gr.on, "probe brought PGRAPH up");

    board(2);
    fake_gr.behaviour = FAKE_FAL_SILENT;
    fake.stalled_us = 0;
    nv_probe_result r;
    nv_gr_reset(g);
    CHECK(nv_fal_probe(g, NV_FECS, &r) == -1 && r.stage == NV_PROBE_HALT, "a silent falcon fails at halt");
    CHECK(fake.stalled_us >= 100000 && fake.stalled_us <= 101000, "and the wait is bounded (100 ms)");

    board(2);
    fake_gr.corrupt_gpc = 1;
    fake_gr.corrupt_word = 3;
    fake_out_clear();
    nv_cmd("falcon 0 probe");
    CHECK(fake_out_has("GPCCS1 FAIL: read-back differs at IMEM 000c") && fake_out_has("GPCCS0 ANSWERED") &&
          fake_out_has("probe FAILED"), "a corrupt GPCCS1 upload is reported, the rest answer");
    CHECK(fake_gr.gpccs[1].starts == 0, "a falcon that failed read-back is never started");
}

static void test_ctxctl(void) {
    const nv_gpu *g = powered_board(2);
    nv_ctxctl_result r;
    nv_fw gpc;
    nv_fw_gpccs(&gpc);
    CHECK(nv_ctxctl_run(g, 1000000, &r) == 0 && r.stage == NV_CTX_OK, "init done");
    CHECK(r.gpcs == 2 && r.ctx_size == 0x2a000 && (r.scratch0 & 0x80000000u), "ctx size and SCRATCH0 bit 31");
    CHECK(memcmp(fake_gr.gpccs[1].imem, gpc.code, gpc.ncode * 4) == 0, "the broadcast reached GPCCS1");
    CHECK(fake_gr.unk260 == 1, "0x260 back to 1");
    CHECK(fake_gr.fecs.starts == 1 && fake_gr.gpccs[0].starts == 0, "the host starts FECS only");

    /* the register lists, as gf100_gr_init_csdata packs them: runs of <= 32 registers 4 apart */
    nv_fw hub;
    nv_fw_fecs(&hub);
    uint32_t t = hub.data[1] / 4;        /* the hub list's old tail: the lists start there */
    CHECK(fake_gr.fecs.dmem[t] == ((1u << 26) | 0x400204u), "0x400204 x2: one word, count - 1 in [31:26]");
    CHECK(fake_gr.fecs.dmem[t + 1] == ((16u << 26) | 0x404004u), "0x404004..0x404044: 17 in a row, one run");
    CHECK(fake_gr.fecs.dmem[1] > hub.data[1] && fake_gr.fecs.dmem[0] == hub.data[0], "hub tail moved, head kept");
    uint32_t gt = gpc.data[3] / 4;
    CHECK(fake_gr.gpccs[1].dmem[gt] == (0x418380u - 0x418000u), "GPC lists are offsets from 0x418000");
    CHECK(fake_gr.gpccs[1].dmem[1] > gpc.data[1] && fake_gr.gpccs[1].dmem[2] > fake_gr.gpccs[1].dmem[1] &&
          fake_gr.gpccs[1].dmem[3] > fake_gr.gpccs[1].dmem[2], "GPC, TPC, PPC lists one after another");

    powered_board(2);
    fake_gr.behaviour = FAKE_FAL_HANG_INIT;
    fake.stalled_us = 0;
    CHECK(nv_ctxctl_run(g, 50000, &r) == -1 && r.stage == NV_CTX_INIT && r.trace == 4, "a hung init times out with its trace");
    CHECK(fake.stalled_us >= 50000 && fake.stalled_us <= 51000, "bounded wait");

    board(2);
    fake_gr.corrupt_gpc = 1;
    fake_gr.corrupt_word = 0;
    CHECK(nv_ctxctl_run(g, 50000, &r) == -1 && r.stage == NV_CTX_VERIFY && r.bad_falcon == NV_GPCCS(1),
          "a bad GPCCS1 copy stops the run before start");
    CHECK(fake_gr.fecs.starts == 0, "FECS not started");

    board(0);
    CHECK(nv_ctxctl_run(g, 50000, &r) == -1 && r.stage == NV_CTX_FIT, "no GPCs: refused");

    board(2);
    CHECK(nv_ctxctl_run(g, 50000, &r) == -1 && r.stage == NV_CTX_INIT && r.trace == 0x9,
          "power-gated: strand init waits (trace 0x9), as on the die");

    powered_board(2);
    fake_out_clear();
    nv_cmd("falcon 0 ctxctl");
    CHECK(fake_out_has("INIT DONE") && fake_out_has("read back identical"), "gpu falcon ctxctl reports init done");
    char want[16];
    snprintf(want, sizeof(want), "%08x", hub.code[1]);
    fake_out_clear();
    nv_cmd("falcon 0 dump fecs imem 0 4");
    CHECK(fake_out_has(want), "dump reads IMEM back");
    fake_out_clear();
    nv_cmd("falcon 0");
    CHECK(fake_out_has("PGRAPH on") && fake_out_has("2 GPC") && fake_out_has("GPCCS1"), "status lists the falcons");
}

static void test_pgob(void) {
    const nv_gpu *g = board(2);
    nv_gr_reset(g);
    CHECK(nv_rd32(g, 0x400100) == 0xBADF1002u && nv_rd32(g, 0x405800) == 0xBADF1002u,
          "before: PGRAPH's units time out");
    nv_pgob_result pr;
    CHECK(nv_gr_pgob(g, &pr) == 0 && pr.failed_step < 0, "pgob: every step acknowledged");
    CHECK(fake_gr.powered && nv_rd32(g, 0x400100) == 0, "after: the units answer");
    CHECK((pr.pmc & NV_PMC_ENABLE_GR) && !(pr.pmc & NV_PMC_ENABLE_PGOB), "PGRAPH back on, bit 27 released");
    CHECK(pr.last[15] == 0x7ffffffcu, "each step's register read back");
    CHECK(nv_gr_reset(g) == 0 && nv_rd32(g, 0x404000) == 0, "a PGRAPH reset keeps the power on");
    board(2);
    fake_out_clear();
    nv_cmd("gr 0 pgob");
    CHECK(fake_out_has("pgob: done") && fake_out_has("400100=00000000"), "gpu gr N pgob reports");
}

static void test_ring(void) {
    const nv_gpu *g = board(2);
    nv_ringinfo ri;
    fake_gr.ring_up = 0;
    nv_gr_reset(g);
    nv_falinfo fi;
    CHECK(nv_gr_gpcs(g) == 0 && nv_fal_info(g, NV_GPCCS(0), &fi) == -1, "ring down: no GPCs, GPCCS a PRI error");
    CHECK(nv_fal_info(g, NV_FECS, &fi) == 0, "ring down: FECS still answers");
    nv_ring_read(g, &ri);
    CHECK(ri.start == 0 && ri.gpcs == 0, "ring reads not started");
    CHECK(nv_ring_start(g) == 0 && fake_gr.ring_up, "the VBIOS sequence starts it");
    CHECK(fake_gr.ring_decode == 2 && fake_gr.ring_cmd == 1, "ends with decode 2, command 1");
    nv_ring_read(g, &ri);
    CHECK(ri.start == 1 && ri.gpcs == 2 && nv_gr_gpcs(g) == 2, "ring up: two GPCs enumerated");
    CHECK(nv_fal_info(g, NV_GPCCS(1), &fi) == 0, "GPCCS1 answers");

    board(2);
    fake_gr.ring_up = 0;
    fake_gr.ring_stuck = 1;
    fake.stalled_us = 0;
    CHECK(nv_ring_start(g) == -2 && !fake_gr.ring_up, "a command that never finishes: -2");
    CHECK(fake.stalled_us >= 2000000 && fake.stalled_us <= 2001000, "after a bounded 2 s");
    fake_out_clear();
    nv_cmd("ring 0");
    CHECK(fake_out_has("not started") && fake_out_has("PTOP"), "gpu ring prints the state");
}

int main(void) {
    test_write_policy();
    test_reset();
    test_upload();
    test_probe();
    test_pgob();
    test_ctxctl();
    test_ring();
    printf("nv falcon tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
