/*
 * nv_reclock.c — the die's clocks: what they really are, and moving them to the VBIOS's own
 * P-states (K80 Phase 7)
 *
 * The order is nouveau's nvkm_cstate_prog (clk/base.c): raise the voltage first if the new clock step
 * needs more, program the clocks (nv_clk.c, gk104_clk_calc/_prog), lower the voltage after if it
 * needs less. The voltage is the VBIOS's map for the step (nv_volt_map, the chip's speedo fuse and
 * the die's temperature), driven on the regulator's VID GPIO lines (nouveau volt/gpio.c and
 * gpio/gf119.c), never above min(the regulator's max, the map's max0, NV_VOLT_CEILING_UV).
 * Every change is read back: the clock registers decoded again, the SM clock timed by a kernel
 * (kernels/clock.kas) when a compute channel is up, the VID lines sensed. Any miss puts the die back
 * on its boot clocks (the divider path devinit left, no PLL) and the boot VID.
 *
 * It follows nouveau's drivers/gpu/drm/nouveau/nvkm/subdev/{clk/base.c (nvkm_cstate_prog),
 * volt/gpio.c, gpio/gf119.c, volt/gk104.c (the speedo read), fuse/gf100.c, therm/g84.c}. Their notice:
 *
 * Copyright 2013 Red Hat Inc.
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
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Ben Skeggs
 */

#include "nv_internal.h"
#include "nvk80.h"

#define MEASURE_TRIPS      200000u   /* ~0.1 s at the 324 MHz boot clock, ~40 ms at 875 */
#define TEMP_LIMIT_C       85        /* no reclock up at or above this */
#define NV_VOLT_CEILING_UV 1050000u  /* our own ceiling, above every K80 clock step's map at speedo 0 */

#define GPIO_TRIGGER 0x00d604u
#define GPIO_LINE(l) (0x00d610u + (uint32_t)(l) * 4u)

typedef struct {
    int        have;            /* VBIOS tables read */
    uint8_t   *buf;
    nv_rom     rom;
    nv_vbios   vb;
    nv_pstates ps;
    uint32_t   crystal;
    int32_t    speedo;          /* -1 = not read */
    int        saved;           /* boot state recorded */
    uint32_t   boot_khz[NV_DOMS];
    int        boot_vid;        /* sensed before we drove anything; -1 = none */
    uint8_t    pstate;          /* what is set now: 0 = the boot clocks */
    int        cstate;
} rc_t;

static rc_t g_rc[NV_MAX_GPUS];

int nv_reclock_reg(uint32_t off) {
    if (off >= 0x137000u && off < 0x137400u && off != 0x1373f4u && off != 0x1373f0u && off != 0x1373ecu)
        return 1;                                             /* core PLLs and dividers (not memory's) */
    if (off == GPIO_TRIGGER || (off >= GPIO_LINE(0) && off <= GPIO_LINE(31))) return 1;
    return off == 0x021000u || off == 0x022400u || off == 0x122634u;   /* the fuse read */
}

static void say(const char *s) { nv_puts(s); }
static void put_mhz(uint32_t khz) {
    nv_put_dec(khz / 1000);
    nv_puts(".");
    nv_put_dec(khz / 100 % 10);
    nv_puts(" MHz");
}
static void put_mv(uint32_t uv) {
    nv_put_dec(uv / 1000);
    nv_puts(".");
    nv_put_dec(uv / 100 % 10);
    nv_puts(" mV");
}

/* ---- the die: fuses, temperature, VID lines ---- */

static uint32_t mask32(const nv_gpu *g, uint32_t off, uint32_t m, uint32_t v) {
    uint32_t old = nv_rd32(g, off);
    nv_wr32(g, off, (old & ~m) | v);
    return old;
}

/* gf100_fuse_read, with gk104's 0x122634 dance for the speedo fuse (volt/gk104.c) */
static uint32_t fuse_rd(const nv_gpu *g, uint32_t addr) {
    uint32_t en = mask32(g, 0x022400, 0x800, 0x800), unk = mask32(g, 0x021000, 0x1, 0x1);
    uint32_t v = nv_rd32(g, 0x021100 + addr);
    nv_wr32(g, 0x021000, unk);
    nv_wr32(g, 0x022400, en);
    return v;
}

static int32_t speedo_rd(const nv_gpu *g) {
    nv_wr32(g, 0x122634, 0x0);
    uint32_t v = fuse_rd(g, 0x3a8);
    nv_wr32(g, 0x122634, 0x41);
    return v > 0x7fffffffu ? -1 : (int32_t)v;
}

/* g84_temp_get: degrees C, -1 = no calibrated sensor */
static int temp_rd(const nv_gpu *g) {
    if (fuse_rd(g, 0x1a8) != 1) return -1;
    uint32_t t = nv_rd32(g, 0x020400);
    return t > 200 ? -1 : (int)t;
}

static int vid_get(const rc_t *r, const nv_gpu *g) {
    int vid = 0;
    for (int b = 0; b < r->ps.nvid; b++) {
        if (!(r->ps.volt.vidmask & (1u << b))) continue;
        uint32_t v = nv_rd32(g, GPIO_LINE(r->ps.vid[b].line));
        if (v == 0xffffffffu) return -1;
        int sense = (v & 0x4000u) != 0;
        if (sense == (r->ps.vid[b].log1 & 1)) vid |= 1 << b;
    }
    return vid;
}

/* nvkm_voltgpio_set + gf119_gpio_drive: every line's drive bits, then one trigger; sensed back */
static int vid_set(const rc_t *r, const nv_gpu *g, int vid) {
    for (int b = 0; b < r->ps.nvid; b++) {
        if (!(r->ps.volt.vidmask & (1u << b))) continue;
        uint8_t log = (vid >> b) & 1 ? r->ps.vid[b].log1 : r->ps.vid[b].log0;
        uint32_t dir = (log & 2) != 0, out = log & 1;
        uint32_t off = GPIO_LINE(r->ps.vid[b].line);
        if (nv_wr32(g, off, (nv_rd32(g, off) & ~0x3000u) | ((dir ^ 1u) << 13) | (out << 12)) != 0) return -1;
    }
    if (nv_wr32(g, GPIO_TRIGGER, nv_rd32(g, GPIO_TRIGGER) | 1u) != 0) return -1;
    nv_stall_us(100);   /* the regulator's slew; the lines themselves are read back */
    return vid_get(r, g) == vid ? 0 : -1;
}

/* ---- the die's tables ---- */

static rc_t *rc_of(int die) {
    if (die < 0 || die >= g_nv.ngpu || die >= NV_MAX_GPUS) return 0;
    rc_t *r = &g_rc[die];
    const nv_gpu *g = &g_nv.gpu[die];
    if (r->have) return r;
    if (!nv_chip_ok(g, 0)) return 0;
    nv_chipinfo ci;
    nv_chip_read(g, &ci);
    if (!ci.posted) {
        say("    reclock: the die is not POSTed (gpu devinit N run first)\r\n");
        return 0;
    }
    if (nv_vbios_load(g, &r->buf, &r->rom, &r->vb) != 0) return 0;
    if (nv_pstates_read(&r->vb, &r->ps) != 0) {
        say("    reclock: no perf table in the VBIOS\r\n");
        return 0;
    }
    r->crystal = ci.crystal_khz;
    r->speedo = speedo_rd(g);
    r->boot_vid = -1;
    r->have = 1;
    return r;
}

/* the boot state, from the VBIOS so it holds after a reload of this image: the lowest P-state's own
 * clocks (devinit leaves exactly these) and the VID lines' power-on states (the DCB GPIO defaults) */
static void save_boot(rc_t *r, const nv_gpu *g) {
    (void)g;
    if (r->saved) return;
    const nv_perf *low = 0;
    for (int i = 0; i < r->ps.nperf; i++)
        if (!low || r->ps.perf[i].id < low->id) low = &r->ps.perf[i];
    for (int d = 0; d < NV_DOMS; d++) r->boot_khz[d] = low && d != NV_DOM_MEM && d != 8 ? low->khz[d] : 0;
    r->boot_vid = -1;
    if (r->ps.volt.type == NV_VOLT_GPIO && r->ps.nvid) {
        r->boot_vid = 0;
        for (int b = 0; b < r->ps.nvid; b++)
            if ((r->ps.volt.vidmask & (1u << b)) && r->ps.vid[b].def) r->boot_vid |= 1 << b;
    }
    r->saved = 1;
}

static uint32_t read_dom(const nv_clocks *c, int d) {
    switch (d) {
    case NV_DOM_GPC: return c->gpc;
    case NV_DOM_ROP: return c->rop;
    case NV_DOM_HUBK07: return c->hubk07;
    case NV_DOM_HUBK06: return c->hubk06;
    case NV_DOM_HUBK01: return c->hubk01;
    case NV_DOM_PMU: return c->pmu;
    case NV_DOM_VDEC: return c->vdec;
    default: return 0;
    }
}

int nv_clk_measure(int die, uint32_t *khz, uint32_t *cycles, uint32_t *ns) {
    if (nvk80_gen(die) == 0) return -1;
    int k = nvk80_kernel(die, "clock");
    uint64_t mark = nvk80_heap_mark(die);
    nvk80_ptr out = nvk80_alloc(die, 4096);
    if (k < 0 || !out) {
        nvk80_heap_release(die, mark);
        return -1;
    }
    uint32_t w[2] = { 0, 0 };
    const uint32_t grid[3] = { 1, 1, 1 };
    const uint64_t args[2] = { out, MEASURE_TRIPS };
    int rc = nvk80_poke(die, out, w, 2) || nvk80_launch(die, k, grid, args, 2, 0) || nvk80_peek(die, out, w, 2);
    nvk80_heap_release(die, mark);
    if (rc || !w[1]) return -1;
    if (cycles) *cycles = w[0];
    if (ns) *ns = w[1];
    *khz = (uint32_t)((uint64_t)w[0] * 1000000u / w[1]);
    return 0;
}

/* the clocks in khz[] programmed and read back (each planned engine, then the SM by the kernel when a
 * channel is up: within 2 % of gpc / 2). 0 = all as planned. */
static int prog_verify(rc_t *r, const nv_gpu *g, int die, const uint32_t *khz, int quiet) {
    nv_clk_plan p;
    if (nv_clk_calc(g, r->crystal, &r->vb, khz, &p) != 0) {
        if (!quiet) say("    clk: no divider or PLL reaches a domain asked for\r\n");
        return -1;
    }
    int bad = -1, rc = nv_clk_prog(g, &p, &bad);
    if (rc != 0) {
        if (!quiet) {
            say("    clk: stage ");
            nv_put_dec((uint64_t)-rc);
            say(" failed on engine ");
            nv_put_dec((uint64_t)bad);
            say(" (a write refused or a PLL that did not lock)\r\n");
        }
        return -1;
    }
    nv_clocks c;
    nv_clk_read(g, r->crystal, &c);
    for (int i = 0; i < 16; i++) {
        int d = nv_clk_dom_of(i);
        if (d < 0 || !p.eng[i].freq) continue;
        uint32_t got = read_dom(&c, d), want = p.eng[i].freq;
        if (got + want / 1000 < want || got > want + want / 1000) {
            if (!quiet) {
                say("    clk: engine ");
                nv_put_dec((uint64_t)i);
                say(" reads ");
                put_mhz(got);
                say(", planned ");
                put_mhz(want);
                say("\r\n");
            }
            return -1;
        }
    }
    uint32_t sm = 0;
    if (nvk80_gen(die) != 0) {   /* a compute channel: the SMs must agree */
        uint32_t want = c.gpc / 2;
        if (nv_clk_measure(die, &sm, 0, 0) != 0 || sm + want / 50 < want || sm > want + want / 50) {
            if (!quiet) {
                say("    clk: the SMs run at ");
                put_mhz(sm);
                say(", the registers say ");
                put_mhz(want);
                say("\r\n");
            }
            return -1;
        }
    }
    return 0;
}

/* back to what devinit left: the boot dividers, the boot VID. 0 = verified */
static int fallback(rc_t *r, const nv_gpu *g, int die) {
    int rc = prog_verify(r, g, die, r->boot_khz, 0);
    if (r->boot_vid >= 0 && vid_get(r, g) != r->boot_vid && vid_set(r, g, r->boot_vid) != 0) rc = -1;
    r->pstate = 0;
    r->cstate = 0;
    say(rc ? "    clk: FALLBACK FAILED: the die is not on its boot clocks (warm reboot)\r\n"
           : "    clk: back on the boot clocks\r\n");
    return rc;
}

/* the voltage a clock step needs (nvkm_volt_set_id: at least the P-state's base), and our cap */
static int32_t need_uv(const rc_t *r, uint8_t pstate, const nv_cstate *cs, int temp) {
    const nv_perf *p = nv_pstate_find(&r->ps, pstate);
    int32_t a = nv_volt_map(&r->ps, cs->volt, r->speedo, temp), b = p ? nv_volt_map(&r->ps, p->volt, r->speedo, temp) : -1;
    return a > b ? a : b;
}

static uint32_t cap_uv(const rc_t *r, int temp) {
    uint32_t cap = r->ps.volt.max_uv < NV_VOLT_CEILING_UV ? r->ps.volt.max_uv : NV_VOLT_CEILING_UV;
    int32_t m0 = r->ps.vmap_max0 != 0xff ? nv_volt_map(&r->ps, r->ps.vmap_max0, r->speedo, temp) : -1;
    if (m0 > 0 && (uint32_t)m0 < cap) cap = (uint32_t)m0;
    return cap;
}

int nv_reclock_core(int die, uint8_t pstate, int cstate) {
    rc_t *r = rc_of(die);
    if (!r) return -1;
    const nv_gpu *g = &g_nv.gpu[die];
    nv_cstate cs;
    if (nv_cstate_get(&r->ps, pstate, cstate, &cs) != 0) {
        say("    clk: no such P-state / clock step in the VBIOS (gpu pstate N lists them)\r\n");
        return -1;
    }
    cs.khz[NV_DOM_MEM] = 0;   /* memory is nv_ram's */
    int temp = temp_rd(g);
    if (temp < 0 || temp >= TEMP_LIMIT_C) {
        say(temp < 0 ? "    clk: no temperature reading: refused\r\n" : "    clk: the die is too hot: refused\r\n");
        return -1;
    }
    save_boot(r, g);
    int32_t uv = need_uv(r, pstate, &cs, temp);
    int vid = -1, now = r->ps.volt.type == NV_VOLT_GPIO ? vid_get(r, g) : -1;
    uint32_t vuv = 0;
    if (uv < 0 || (uint32_t)uv > cap_uv(r, temp) || (vid = nv_volt_vid(&r->ps.volt, (uint32_t)uv, &vuv)) < 0 ||
        vuv > cap_uv(r, temp) || now < 0) {
        say("    clk: the step needs ");
        put_mv(uv < 0 ? 0 : (uint32_t)uv);
        say(", over the cap or not reachable: refused\r\n");
        return -1;
    }
    if (r->boot_vid >= 0 && vuv < nv_volt_of_vid(&r->ps.volt, r->boot_vid)) {
        vid = r->boot_vid;   /* never under the board's own power-up voltage (nouveau would go lower) */
        vuv = nv_volt_of_vid(&r->ps.volt, vid);
    }
    uint32_t now_uv = nv_volt_of_vid(&r->ps.volt, now);
    if (vuv > now_uv && vid_set(r, g, vid) != 0) {   /* up before the clocks */
        say("    clk: the VID lines did not take the new voltage\r\n");
        fallback(r, g, die);
        return -1;
    }
    if (prog_verify(r, g, die, cs.khz, 0) != 0) {
        fallback(r, g, die);
        return -1;
    }
    if (vuv < now_uv && vid_set(r, g, vid) != 0) {   /* down after them */
        say("    clk: the VID lines did not take the new voltage\r\n");
        fallback(r, g, die);
        return -1;
    }
    r->pstate = pstate;
    r->cstate = cstate;
    return 0;
}

int nv_reclock_boot(int die) {
    rc_t *r = rc_of(die);
    if (!r) return -1;
    save_boot(r, &g_nv.gpu[die]);   /* from the VBIOS: right even after a reload of this image */
    return fallback(r, &g_nv.gpu[die], die);
}

/* the highest clock step of P-state id whose voltage is under the cap (nvkm_cstate_find_best) */
int nv_reclock_best(int die, uint8_t id) {
    rc_t *r = rc_of(die);
    if (!r) return -1;
    int temp = temp_rd(&g_nv.gpu[die]);
    for (int c = nv_cstate_count(&r->ps, id) - 1; c >= 0; c--) {
        nv_cstate cs;
        if (nv_cstate_get(&r->ps, id, c, &cs) != 0) continue;
        int32_t uv = need_uv(r, id, &cs, temp < 0 ? 0 : temp);
        uint32_t vuv;
        if (uv > 0 && (uint32_t)uv <= cap_uv(r, temp) && nv_volt_vid(&r->ps.volt, (uint32_t)uv, &vuv) >= 0 &&
            vuv <= cap_uv(r, temp))
            return c;
    }
    return -1;
}

/* ---- commands ---- */

void nv_cmd_clk_measure(int die) {
    uint32_t khz, cyc, ns;
    if (nv_clk_measure(die, &khz, &cyc, &ns) != 0) {
        say("    clk measure: the clock kernel did not run (gpu gr N ctx first)\r\n");
        return;
    }
    say("    SM clock ");
    put_mhz(khz);
    say(" (");
    nv_put_dec(cyc);
    say(" cycles in ");
    nv_put_dec(ns);
    say(" ns)\r\n");
}

void nv_cmd_pstate(int die) {
    rc_t *r = rc_of(die);
    if (!r) return;
    const nv_gpu *g = &g_nv.gpu[die];
    int temp = temp_rd(g), vid = r->ps.volt.type == NV_VOLT_GPIO ? vid_get(r, g) : -1;
    say("    speedo ");
    if (r->speedo < 0) say("unread");
    else nv_put_dec((uint64_t)r->speedo);
    say(", temperature ");
    if (temp < 0) say("unknown");
    else nv_put_dec((uint64_t)temp);
    say(" C, VID ");
    if (vid < 0) say("none");
    else {
        nv_put_dec((uint64_t)vid);
        say(" = ");
        put_mv(nv_volt_of_vid(&r->ps.volt, vid));
    }
    say(", cap ");
    put_mv(cap_uv(r, temp < 0 ? 0 : temp));
    say("\r\n");
    for (int i = 0; i < r->ps.nperf; i++) {
        const nv_perf *p = &r->ps.perf[i];
        say("    P-state 0x");
        nv_put_hex(p->id, 2);
        say(": mem ");
        put_mhz(p->khz[NV_DOM_MEM]);
        say(", clock steps:\r\n");
        int n = nv_cstate_count(&r->ps, p->id), best = nv_reclock_best(die, p->id);
        for (int c = 0; c < n; c++) {
            nv_cstate cs;
            if (nv_cstate_get(&r->ps, p->id, c, &cs) != 0) continue;
            int32_t uv = need_uv(r, p->id, &cs, temp < 0 ? 0 : temp);
            say(c == best ? "     *" : "      ");
            nv_put_dec((uint64_t)c);
            say(": SM ");
            put_mhz(cs.khz[NV_DOM_GPC] / 2);
            say(" (gpc ");
            put_mhz(cs.khz[NV_DOM_GPC]);
            say("), ");
            put_mv(uv < 0 ? 0 : (uint32_t)uv);
            say(p->id == r->pstate && c == r->cstate ? "  <- set\r\n" : "\r\n");
        }
    }
    say("    now: ");
    say(r->pstate ? "P-state set by gpu clk" : "boot clocks");
    say(" (* = the highest step under the cap)\r\n");
}

void nv_cmd_clk_set(int die, int boot, uint32_t pstate, int cstate) {
    if (boot) {
        nv_reclock_boot(die);
        return;
    }
    if (cstate < 0) cstate = nv_reclock_best(die, (uint8_t)pstate);
    if (cstate < 0) {
        say("    clk: no clock step of that P-state fits under the cap\r\n");
        return;
    }
    if (nv_reclock_core(die, (uint8_t)pstate, cstate) != 0) return;
    const nv_gpu *g = &g_nv.gpu[die];
    nv_clocks c;
    nv_clk_read(g, g_rc[die].crystal, &c);
    say("    clk: P-state 0x");
    nv_put_hex(pstate, 2);
    say(" step ");
    nv_put_dec((uint64_t)cstate);
    say(": gpc ");
    put_mhz(c.gpc);
    say(", rop ");
    put_mhz(c.rop);
    say(", hubk06 ");
    put_mhz(c.hubk06);
    int vid = vid_get(&g_rc[die], g);
    if (vid >= 0) {
        say(", VID ");
        nv_put_dec((uint64_t)vid);
        say(" = ");
        put_mv(nv_volt_of_vid(&g_rc[die].ps.volt, vid));
    }
    say("\r\n");
    nv_cmd_clk_measure(die);
}

/* the die's VBIOS as the reclock read it (nv_ram_cmd.c shares it); -1 = not readable */
int nv_reclock_tables(int die, const nv_vbios **vb, uint32_t *crystal, int *temp) {
    rc_t *r = rc_of(die);
    if (!r) return -1;
    *vb = &r->vb;
    *crystal = r->crystal;
    if (temp) *temp = temp_rd(&g_nv.gpu[die]);
    return 0;
}

/* what a reload of this image does to the driver (the die keeps its clocks): the tests' way to say so */
void nv_reclock_forget(int die) {
    if (die < 0 || die >= NV_MAX_GPUS) return;
    uint8_t *keep = g_rc[die].buf;
    uint8_t *z = (uint8_t *)&g_rc[die];
    for (uint32_t i = 0; i < sizeof g_rc[die]; i++) z[i] = 0;
    g_rc[die].buf = keep;
    nv_ram_forget(die);
}
