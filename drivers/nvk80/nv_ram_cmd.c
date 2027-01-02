/*
 * nv_ram_cmd.c — `gpu ram N ...`: the memory reclock on a die (nv_ram.c), checked before and after
 *
 *   gpu ram N             the board's memory configs, the clock now
 *   gpu ram N pause       the FB pause alone (set, read back, clear): what the script's ENTER needs
 *   gpu ram N init        nouveau's one-time init: the rammap scripts, the link-training patterns
 *   gpu ram N plan KHZ    the script(s) toward KHZ, printed, nothing written
 *   gpu ram N set KHZ     run them; read back the PLLs, VRAM kept (samples), VRAM written and read at
 *                         the new clock, the SMs still running kernels; any miss: back to the clock before
 */

#include "nv_ram.h"
#include "nvk80.h"

#define SAMPLES      256
#define SCRATCH_DW   4096     /* 16 KB written and read at the new clock, in the top MB of VRAM */
#define TEMP_LIMIT_C 85

typedef struct {
    int    have, inited;
    nv_ram r;
} ram_die;

static ram_die g_rd[NV_MAX_GPUS];

static void say(const char *s) { nv_puts(s); }
static void put_mhz(uint32_t khz) {
    nv_put_dec(khz / 1000);
    say(".");
    nv_put_dec(khz / 100 % 10);
    say(" MHz");
}

static nv_ram *ram_of(int die) {
    if (die < 0 || die >= g_nv.ngpu || die >= NV_MAX_GPUS) return 0;
    ram_die *d = &g_rd[die];
    if (d->have) return &d->r;
    const nv_vbios *vb;
    uint32_t crystal;
    if (nv_reclock_tables(die, &vb, &crystal, 0) != 0) return 0;
    const char *why = "";
    if (nv_ram_ctor(&d->r, &g_nv.gpu[die], vb, crystal, &why) != 0) {
        say("    ram: ");
        say(why);
        say("\r\n");
        return 0;
    }
    d->have = 1;
    return &d->r;
}

static uint32_t mem_khz(const nv_gpu *g, uint32_t crystal) {
    nv_clocks c;
    nv_clk_read(g, crystal, &c);
    return c.mem;
}

static void put_ops(const nv_ram *r) {
    for (int i = 0; i < r->nops; i++) {
        const nv_mx_op *o = &r->ops[i];
        switch (o->op) {
        case NV_MX_WR:
            say("      wr ");
            nv_put_hex(o->a, 6);
            say(" ");
            nv_put_hex(o->b, 8);
            break;
        case NV_MX_WAIT:
            say("      wait ");
            nv_put_hex(o->a, 6);
            say(" & ");
            nv_put_hex(o->b, 8);
            say(" == ");
            nv_put_hex(o->c, 8);
            say(", ");
            nv_put_dec(o->d);
            say(" ns");
            break;
        case NV_MX_NSEC:
            say("      nsec ");
            nv_put_dec(o->a);
            break;
        case NV_MX_ENTER: say("      enter (FB paused)"); break;
        default: say("      leave"); break;
        }
        say("\r\n");
    }
}

static void cmd_info(int die, nv_ram *r) {
    say("    partitions ");
    nv_put_dec(r->parts);
    say(", disabled mask 0x");
    nv_put_hex(r->pmask, 4);
    say(", configured apart 0x");
    nv_put_hex(r->pnuts, 4);
    say(r->have_mv ? ", memory-voltage GPIO" : "");
    say(r->have_2e ? ", GPIO 0x2e" : "");
    say("\r\n");
    for (int i = 0; i < r->ncfg; i++) {
        say("    rammap ");
        nv_put_dec((uint64_t)i);
        say(": ");
        nv_put_dec(r->cfg[i].bios.rammap_min);
        say("-");
        nv_put_dec(r->cfg[i].bios.rammap_max);
        say(" MHz, timing ");
        nv_put_dec(r->cfg[i].bios.ramcfg_timing);
        say("\r\n");
    }
    const nv_gpu *g = &g_nv.gpu[die];
    say("    memory now ");
    put_mhz(mem_khz(g, r->crystal));
    say(", 0x1373f4 = 0x");
    nv_put_hex(nv_rd32(g, 0x1373f4), 8);
    say(g_rd[die].inited ? ", init done\r\n" : ", init not run (gpu ram N init)\r\n");
}

static void cmd_pause(const nv_gpu *g) {
    uint32_t before = nv_rd32(g, 0x10a7c0);
    nv_wr32(g, 0x10a7e0, 0x4);
    int k = 0;
    while (k < 1000 && !(nv_rd32(g, 0x10a7c0) & 4)) { nv_stall_us(1); k++; }
    uint32_t set = nv_rd32(g, 0x10a7c0);
    nv_wr32(g, 0x10a7e4, 0x4);
    int j = 0;
    while (j < 1000 && (nv_rd32(g, 0x10a7c0) & 4)) { nv_stall_us(1); j++; }
    uint32_t clr = nv_rd32(g, 0x10a7c0);
    say("    PMU output: before 0x");
    nv_put_hex(before, 8);
    say(", pause set 0x");
    nv_put_hex(set, 8);
    say(", cleared 0x");
    nv_put_hex(clr, 8);
    say((set & 4) && !(clr & 4) ? ": the host can pause the FB\r\n" : ": the FB pause did NOT follow the host\r\n");
}

static int plan_all(int die, nv_ram *r, uint32_t khz, int exec, int print) {
    const nv_gpu *g = &g_nv.gpu[die];
    uint32_t cur = mem_khz(g, r->crystal);
    int total_to = 0;
    for (int pass = 0; pass < 4; pass++) {
        if (nv_ram_calc(r, cur, khz) != 0) {
            say("    ram: no memory config for that clock, or the plan failed\r\n");
            nv_ram_tidy(r);
            return -1;
        }
        if (print) {
            say("    script ");
            nv_put_dec((uint64_t)pass + 1);
            say(r->next == &r->xition ? " (a transition step): " : ": ");
            nv_put_dec((uint64_t)r->nops);
            say(" ops, mode ");
            nv_put_dec((uint64_t)r->mode);
            say(" from ");
            nv_put_dec((uint64_t)r->from);
            say("\r\n");
            put_ops(r);
        }
        int to = 0, rc = nv_ram_prog(r, exec, &to);
        total_to += to;
        if (rc < 0) {
            say("    ram: the script was refused (a write outside the policy): nothing ran\r\n");
            nv_ram_tidy(r);
            return -1;
        }
        if (exec) {
            say("    script ");
            nv_put_dec((uint64_t)pass + 1);
            say(" ran: FB paused ");
            nv_put_dec(nv_ram_last_pause_us());
            say(" us (stalls), waits timed out ");
            nv_put_dec((uint64_t)to);
            say("\r\n");
        }
        if (rc == 0) break;
    }
    nv_ram_tidy(r);
    return total_to ? 1 : 0;
}

/* VRAM samples across the whole memory, read through PRAMIN (nothing written) */
static uint64_t vram_bytes(const nv_gpu *g) {
    uint32_t fbp[NV_MAX_FBP];
    int n = 0;
    return (uint64_t)nv_vram_mb(g, fbp, &n) << 20;
}

static void sample(const nv_gpu *g, uint32_t *out) {
    uint64_t span = vram_bytes(g);
    for (int i = 0; i < SAMPLES; i++) out[i] = nv_vram_rd32(g, span / SAMPLES * (uint64_t)i + 0x40u * (uint64_t)i);
}

/* after a switch: the PLLs, VRAM kept, VRAM written and read, the SMs. 0 = all good */
static int verify(int die, nv_ram *r, uint32_t khz, const uint32_t *before) {
    const nv_gpu *g = &g_nv.gpu[die];
    int bad = 0;
    uint32_t now = mem_khz(g, r->crystal);
    say("    memory now ");
    put_mhz(now);
    if (now + khz / 100 < khz || now > khz + khz / 100) {
        say(": NOT the clock asked for");
        bad = 1;
    }
    say("\r\n");
    static uint32_t after[SAMPLES];
    sample(g, after);
    int kept = 0;
    for (int i = 0; i < SAMPLES; i++) kept += after[i] == before[i];
    say("    VRAM kept: ");
    nv_put_dec((uint64_t)kept);
    say(" of ");
    nv_put_dec(SAMPLES);
    say(" samples\r\n");
    if (kept != SAMPLES) bad = 1;
    uint64_t top = vram_bytes(g) - 0x100000u;
    for (uint32_t i = 0; i < SCRATCH_DW; i++) nv_vram_wr32(g, top + 4u * i, nv_vram_pattern(top + 4u * i, (int)(i & 1)));
    int ok = 0;
    for (uint32_t i = 0; i < SCRATCH_DW; i++) ok += nv_vram_rd32(g, top + 4u * i) == nv_vram_pattern(top + 4u * i, (int)(i & 1));
    say("    VRAM written and read at the new clock: ");
    nv_put_dec((uint64_t)ok);
    say(" of ");
    nv_put_dec(SCRATCH_DW);
    say(" words\r\n");
    if (ok != SCRATCH_DW) bad = 1;
    if (nvk80_gen(die) != 0) {
        uint32_t sm;
        if (nv_clk_measure(die, &sm, 0, 0) != 0) {
            say("    the clock kernel did not run: the SMs cannot reach their code\r\n");
            bad = 1;
        } else {
            say("    a kernel ran (SM clock ");
            put_mhz(sm);
            say(")\r\n");
        }
    }
    return bad;
}

static int cmd_set(int die, nv_ram *r, uint32_t khz) {
    const nv_gpu *g = &g_nv.gpu[die];
    const nv_vbios *vb;
    uint32_t crystal;
    int temp = -1;
    nv_reclock_tables(die, &vb, &crystal, &temp);
    if (!g_rd[die].inited) {
        say("    ram: run gpu ram N init first (once a boot)\r\n");
        return -1;
    }
    if (temp < 0 || temp >= TEMP_LIMIT_C) {
        say("    ram: no temperature reading, or too hot: refused\r\n");
        return -1;
    }
    if (nv_ram_stop_at) {   /* bring-up bisect: the first K ops, the LEAVE, the state; no checks, no way back */
        plan_all(die, r, khz, 1, 0);
        static const uint32_t show[] = { 0x1373f4, 0x1373f0, 0x132000, 0x132004, 0x132020, 0x132024, 0x137390, 0x10f200,
                                         0x10f210, 0x10f910, 0x110974, 0x10a7c0, 0x001620, 0x0026f0 };
        for (unsigned i = 0; i < sizeof show / sizeof show[0]; i++) {
            say(i % 4 ? "  " : "    ");
            nv_put_hex(show[i], 6);
            say("=");
            nv_put_hex(nv_rd32(g, show[i]), 8);
            if (i % 4 == 3 || i + 1 == sizeof show / sizeof show[0]) say("\r\n");
        }
        say("    ram: stopped after op ");
        nv_put_dec((uint64_t)nv_ram_stop_at);
        say(": the memory is in no known state now (warm reboot)\r\n");
        nv_ram_stop_at = 0;
        return -1;
    }
    uint32_t from = mem_khz(g, r->crystal);
    static uint32_t before[SAMPLES];
    sample(g, before);
    int rc = plan_all(die, r, khz, 1, 0);
    if (rc >= 0 && verify(die, r, khz, before) == 0) {
        say(rc ? "    ram: done, but a wait timed out (see above)\r\n" : "    ram: done\r\n");
        return 0;
    }
    if (rc < 0) return -1;   /* nothing ran */
    say("    ram: FAILED: back to ");
    put_mhz(from);
    say("\r\n");
    if (plan_all(die, r, from, 1, 0) < 0 || verify(die, r, from, before) != 0)
        say("    ram: the way back failed too: warm reboot (a cold power cycle if the node does not answer)\r\n");
    return -1;
}

void nv_cmd_ram(int die, const char *verb, uint32_t khz) {
    nv_ram *r = ram_of(die);
    if (!r) return;
    const nv_gpu *g = &g_nv.gpu[die];
    if (!verb[0]) {
        cmd_info(die, r);
    } else if (verb[0] == 'p' && verb[1] == 'a') {
        cmd_pause(g);
    } else if (verb[0] == 'i') {
        const char *why = "";
        int rc = nv_ram_init(r, &why);
        if (rc < 0) {
            say("    ram init: ");
            say(why);
            say("\r\n");
            return;
        }
        g_rd[die].inited = 1;
        say(rc ? "    ram init: the memory is on the mempll already: done before that switch, not again\r\n"
               : "    ram init: rammap scripts run, link-training patterns loaded\r\n");
    } else if (verb[0] == 'p') {
        plan_all(die, r, khz, 0, 1);
    } else {
        cmd_set(die, r, khz);
    }
}

/* gpu reclock N [boot]: the fastest P-state (memory, then the core's highest step under the cap), or back
 * to the boot one; nouveau's order both ways (nvkm_pstate_prog: memory first, then the core and voltage) */
void nv_cmd_reclock(int die, int boot) {
    nv_ram *r = ram_of(die);
    if (!r) return;
    static nv_pstates ps;
    if (nv_pstates_read(r->vb, &ps) != 0) return;
    const nv_perf *lo = 0, *hi = 0;
    for (int i = 0; i < ps.nperf; i++) {
        if (!lo || ps.perf[i].id < lo->id) lo = &ps.perf[i];
        if (!hi || ps.perf[i].id > hi->id) hi = &ps.perf[i];
    }
    const nv_perf *to = boot ? lo : hi;
    if (!to) return;
    if (!g_rd[die].inited) {
        const char *why = "";
        if (nv_ram_init(r, &why) < 0) {
            say("    ram init: ");
            say(why);
            say("\r\n");
            return;
        }
        g_rd[die].inited = 1;
    }
    uint32_t now = mem_khz(&g_nv.gpu[die], r->crystal), want = to->khz[NV_DOM_MEM];
    if (want && (now + want / 100 < want || now > want + want / 100) && cmd_set(die, r, want) != 0) return;
    nv_cmd_clk_set(die, boot, to->id, -1);
}

/* with nv_reclock_forget: what a reload of the image does to the memory state */
void nv_ram_forget(int die) {
    if (die < 0 || die >= NV_MAX_GPUS) return;
    g_rd[die].have = 0;
    g_rd[die].inited = 0;
}
