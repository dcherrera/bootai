/*
 * nv_pstate.c — the VBIOS's performance tables: P-states, clock steps, boost limits, the voltage
 * regulator, its VID GPIO lines, the voltage map, PLL limits (see nv_pstate.h)
 *
 * Ported from nouveau's drivers/gpu/drm/nouveau/nvkm/subdev/bios/{perf,cstep,boost,volt,vmap,
 * gpio,pll}.c (the v0x40 perf, v0x10 cstep, v0x11 boost, v0x50 volt, v0x20 vmap, v0x41 GPIO and
 * v0x40 PLL forms a GK210 VBIOS has), volt/base.c (nvkm_volt_map, the ranged VID list) and
 * clk/base.c (nvkm_pstate_new, nvkm_cstate_new, nvkm_clk_adjust), clk/pllgt215.c
 * (gt215_pll_calc). Those files' notice:
 *
 * Copyright 2012 Red Hat Inc.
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

#include "nv_pstate.h"

#define R8(a)  nv_vb_rd08(vb, (a))
#define R16(a) nv_vb_rd16(vb, (a))
#define R32(a) nv_vb_rd32(vb, (a))

/* the DCB GPIO functions of the VID bits (nouveau DCB_GPIO_VID0..7) */
static uint8_t vid_func(int i) {
    switch (i) {
    case 0: return 0x04;
    case 1: return 0x05;
    case 2: return 0x06;
    case 3: return 0x1a;
    default: return (uint8_t)(0x73 + (i - 4));
    }
}

static void read_perf(const nv_vbios *vb, const nv_bit_entry *P, nv_pstates *ps) {
    uint32_t t = R32(P->offset + 0);
    if (!t || R8(t) != 0x40) return;
    uint8_t hdr = R8(t + 1), len = R8(t + 2), ssz = R8(t + 3), snr = R8(t + 4), cnt = R8(t + 5);
    for (int i = 0; i < cnt && ps->nperf < NV_PS_MAX; i++) {
        uint32_t e = t + hdr + (uint32_t)i * (len + snr * ssz);
        if (R8(e) == 0xff) continue;   /* an empty slot */
        nv_perf *p = &ps->perf[ps->nperf++];
        p->id = R8(e);
        p->volt = R8(e + 0x02);
        p->pcie = R8(e + 0x0b) & 3;
        for (int d = 0; d < NV_DOMS && d < snr; d++)
            p->khz[d] = (uint32_t)(R16(e + len + (uint32_t)d * ssz) & 0x3fff) * 1000u;
    }
}

static void read_cstep(const nv_vbios *vb, const nv_bit_entry *P, nv_pstates *ps) {
    if (P->version != 2 || P->length < 0x38) return;
    uint32_t t = R32(P->offset + 0x34);
    if (!t || R8(t) != 0x10) return;
    uint8_t hdr = R8(t + 1), len = R8(t + 2), cnt = R8(t + 3), xsz = R8(t + 4), xnr = R8(t + 5);
    for (int i = 0; i < cnt && ps->ncse < NV_PS_MAX; i++) {
        uint32_t e = t + hdr + (uint32_t)i * len;
        ps->cse[ps->ncse].pstate = (uint8_t)((R16(e) & 0x01e0) >> 5);
        ps->cse[ps->ncse++].index = R8(e + 3);
    }
    for (int i = 0; i < xnr && ps->ncsx < NV_CSTEP_MAX; i++) {
        uint32_t e = t + hdr + (uint32_t)cnt * len + (uint32_t)i * xsz;
        ps->csx[ps->ncsx].khz = (uint32_t)R16(e) * 1000u;
        ps->csx[ps->ncsx++].volt = R8(e + 4);
    }
}

static void read_boost(const nv_vbios *vb, const nv_bit_entry *P, nv_pstates *ps) {
    if (P->version != 2 || P->length < 0x34) return;
    uint32_t t = R32(P->offset + 0x30);
    if (!t || R8(t) != 0x11) return;
    uint8_t hdr = R8(t + 1), len = R8(t + 2), ssz = R8(t + 3), snr = R8(t + 4), cnt = R8(t + 5);
    for (int i = 0; i < cnt && ps->nboost < NV_PS_MAX; i++) {
        uint32_t e = t + hdr + (uint32_t)i * (len + snr * ssz);
        nv_boost_e *b = &ps->boost[ps->nboost++];
        b->pstate = (uint8_t)((R16(e) & 0x01e0) >> 5);
        b->min = (uint32_t)R16(e + 2) * 1000u;
        b->max = (uint32_t)R16(e + 4) * 1000u;
        b->ns = 0;
        for (int s = 0; s < snr && b->ns < NV_BOOST_DOMS; s++) {
            uint32_t d = e + len + (uint32_t)s * ssz;
            nv_boost_s *x = &b->s[b->ns++];
            x->domain = R8(d);
            x->percent = R8(d + 1);
            x->min = (uint32_t)R16(d + 2) * 1000u;
            x->max = (uint32_t)R16(d + 4) * 1000u;
        }
    }
}

/* volt v0x50 (nvbios_volt_parse) and the ranged VID list (nvkm_volt_parse_bios) */
static void read_volt(const nv_vbios *vb, const nv_bit_entry *P, nv_pstates *ps) {
    if (P->version != 2) return;
    uint32_t t = R32(P->offset + 0x0c);
    if (!t || R8(t) != 0x50) return;
    nv_volt *v = &ps->volt;
    v->min_uv = R32(t + 0x0a);
    v->max_uv = R32(t + 0x0e);
    v->base_uv = R32(t + 0x12) & 0x00ffffffu;
    if (R32(t + 0x4) & 1) {
        v->type = NV_VOLT_PWM;   /* not on a K80: read but never driven here */
        return;
    }
    v->type = NV_VOLT_GPIO;
    v->vidmask = R8(t + 0x06);
    v->step_uv = (int16_t)R16(t + 0x16);
    v->ranged = (R8(t + 0x4) & 0x2) != 0;
}

static void read_vmap(const nv_vbios *vb, const nv_bit_entry *P, nv_pstates *ps) {
    if (P->version != 2) return;
    uint32_t t = R32(P->offset + 0x20);
    if (!t || R8(t) != 0x20) return;
    uint8_t hdr = R8(t + 1), len = R8(t + 2), cnt = R8(t + 3);
    ps->vmap_max0 = R8(t + 0x7);
    ps->vmap_max1 = R8(t + 0x8);
    for (int i = 0; i < cnt && ps->nvmap < NV_VMAP_MAX; i++) {
        uint32_t e = t + hdr + (uint32_t)i * len;
        nv_vmap *m = &ps->vmap[ps->nvmap++];
        m->mode = R8(e);
        m->link = R8(e + 1);
        m->min = R32(e + 2);
        m->max = R32(e + 6);
        for (int k = 0; k < 6; k++) m->arg[k] = (int32_t)R32(e + 0x0a + 4u * (uint32_t)k);
    }
}

/* DCB GPIO v0x41 (dcb_gpio_table, dcb_gpio_parse): the line of each VID bit */
static void read_vid_gpio(const nv_vbios *vb, nv_pstates *ps) {
    uint16_t dcb = R16(0x36);
    if (!dcb || R8(dcb) < 0x30 || R8(dcb + 1) < 0x0c) return;
    uint16_t g = R16(dcb + 0x0a);
    if (!g || R8(g) != 0x41) return;
    uint8_t hdr = R8(g + 1), cnt = R8(g + 2), len = R8(g + 3);
    for (int b = 0; b < 8; b++) {
        if (!(ps->volt.vidmask & (1u << b))) continue;
        int found = 0;
        for (int i = 0; i < cnt && !found; i++) {
            uint32_t e = g + hdr + (uint32_t)i * len;
            uint32_t info = R32(e);
            uint8_t info1 = R8(e + 4);
            if (((info >> 8) & 0xff) != vid_func(b)) continue;
            ps->vid[b].line = (uint8_t)(info & 0x3f);
            ps->vid[b].log0 = (uint8_t)((info1 >> 4) & 3);
            ps->vid[b].log1 = (uint8_t)((info1 >> 6) & 3);
            ps->vid[b].def = (info & 0x80) != 0;   /* gf119_gpio_reset's default state */
            found = 1;
        }
        if (!found) ps->volt.vidmask &= (uint8_t)~(1u << b);   /* nouveau: a VID bit with no GPIO is dropped */
        else ps->nvid = b + 1;
    }
}

int nv_pstates_read(const nv_vbios *vb, nv_pstates *ps) {
    uint8_t *z = (uint8_t *)ps;
    for (uint32_t i = 0; i < sizeof *ps; i++) z[i] = 0;
    nv_bit_entry P;
    if (nv_bit_entry_find(vb, 'P', &P) != 0) return -1;
    read_perf(vb, &P, ps);
    read_cstep(vb, &P, ps);
    read_boost(vb, &P, ps);
    read_volt(vb, &P, ps);
    read_vmap(vb, &P, ps);
    if (ps->volt.type == NV_VOLT_GPIO) read_vid_gpio(vb, ps);
    return ps->nperf ? 0 : -1;
}

const nv_perf *nv_pstate_find(const nv_pstates *ps, uint8_t id) {
    for (int i = 0; i < ps->nperf; i++)
        if (ps->perf[i].id == id) return &ps->perf[i];
    return 0;
}

static const nv_boost_e *boost_of(const nv_pstates *ps, uint8_t id) {
    for (int i = 0; i < ps->nboost; i++)
        if (ps->boost[i].pstate == id) return &ps->boost[i];
    return 0;
}

/* nvkm_clk_adjust: a core domain's clock under the boost table, scaled (cstates) or not (the base) */
static uint32_t adjust(const nv_pstates *ps, int scale, uint8_t id, int dom, uint32_t khz) {
    const nv_boost_e *b = boost_of(ps, id);
    if (!b) return khz;
    if (khz < b->min) khz = b->min;
    if (khz > b->max) khz = b->max;
    for (int s = 0; s < b->ns; s++) {
        if (b->s[s].domain != dom) continue;
        if (scale) khz = (uint32_t)((uint64_t)khz * b->s[s].percent / 100u);
        if (khz < b->s[s].min) khz = b->s[s].min;
        if (khz > b->s[s].max) khz = b->s[s].max;
        break;
    }
    return khz;
}

static int core_dom(int d) { return d == NV_DOM_GPC || d == NV_DOM_HUBK07 || d == NV_DOM_ROP || d == NV_DOM_HUBK06; }

static int cstep_index(const nv_pstates *ps, uint8_t id) {
    for (int i = 0; i < ps->ncse; i++)
        if (ps->cse[i].pstate == id) return ps->cse[i].index;
    return -1;
}

int nv_cstate_count(const nv_pstates *ps, uint8_t id) {
    if (!nv_pstate_find(ps, id)) return 0;
    int top = cstep_index(ps, id);
    return top < 0 || top >= ps->ncsx ? 1 : top + 2;   /* the base, then steps 0..top */
}

/* i = 0: the P-state's base (perf entry, core domains under the unscaled boost clamp);
 * i = 1 + k: cstep X k, core domains scaled by the boost table (nvkm_cstate_new) */
int nv_cstate_get(const nv_pstates *ps, uint8_t id, int i, nv_cstate *cs) {
    const nv_perf *p = nv_pstate_find(ps, id);
    if (!p || i < 0 || i >= nv_cstate_count(ps, id)) return -1;
    cs->volt = p->volt;
    for (int d = 0; d < NV_DOMS; d++)
        cs->khz[d] = core_dom(d) && p->khz[d] ? adjust(ps, 0, id, d, p->khz[d]) : p->khz[d];
    if (i == 0) return 0;
    const nv_cstep_x *x = &ps->csx[i - 1];
    cs->volt = x->volt;
    for (int d = 0; d < NV_DOMS; d++)
        if (core_dom(d) && cs->khz[d]) cs->khz[d] = adjust(ps, 1, id, d, x->khz);
    return 0;
}

int nv_pll_limits_read(const nv_vbios *vb, uint32_t reg, nv_pll_limits *l) {
    nv_bit_entry C;
    if (nv_bit_entry_find(vb, 'C', &C) != 0) return -1;
    uint32_t t = C.version == 2 && C.length >= 4 ? R32(C.offset) : C.version == 1 && C.length >= 10 ? R16(C.offset + 8) : 0;
    if (!t || R8(t) != 0x40) return -1;
    uint8_t hdr = R8(t + 1), len = R8(t + 2), cnt = R8(t + 3);
    for (int i = 0; i < cnt; i++) {
        uint32_t e = t + hdr + (uint32_t)i * len;
        if (R32(e + 3) != reg) continue;
        uint32_t d = R16(e + 1);
        l->reg = reg;
        l->refclk = (uint32_t)R16(e + 9) * 1000u;
        l->vco_min = (uint32_t)R16(d + 0) * 1000u;
        l->vco_max = (uint32_t)R16(d + 2) * 1000u;
        l->in_min = (uint32_t)R16(d + 4) * 1000u;
        l->in_max = (uint32_t)R16(d + 6) * 1000u;
        l->m_min = R8(d + 8);
        l->m_max = R8(d + 9);
        l->n_min = R8(d + 10);
        l->n_max = R8(d + 11);
        l->p_min = R8(d + 12);
        l->p_max = R8(d + 13);
        return 0;
    }
    return -1;
}

static int32_t clamp32(int64_t v, int64_t lo, int64_t hi) { return (int32_t)(v < lo ? lo : v > hi ? hi : v); }

int32_t nv_volt_map(const nv_pstates *ps, uint8_t id, int32_t speedo, int32_t temp) {
    if (id >= ps->nvmap) return id ? (int32_t)id * 10000 : -1;
    if (speedo < 0) return -1;
    const nv_vmap *m = &ps->vmap[id];
    int64_t s = speedo, t = temp, r;
    switch (m->mode) {
    case 0:
        r = (int64_t)m->arg[0] / 10 + (int64_t)m->arg[1] * s / 10 + (int64_t)m->arg[2] * s * s / 100000;
        break;
    case 1:
        r = ((int64_t)m->arg[0] * 15625) >> 18;
        r += ((int64_t)m->arg[1] * s * 15625) >> 18;
        r += ((int64_t)m->arg[2] * t * 15625) >> 10;
        r += ((int64_t)m->arg[3] * s * t * 15625) >> 18;
        r += ((int64_t)m->arg[4] * s * s * 15625) >> 30;
        r += ((int64_t)m->arg[5] * t * t * 15625) >> 18;
        break;
    case 3:
        r = ((int64_t)m->min + m->max) / 2;
        break;
    default:
        r = m->min;
        break;
    }
    int32_t uv = clamp32(r, m->min, m->max);
    if (m->link != 0xff) {
        if (m->link == id) return -1;   /* a map linked to itself */
        int32_t more = nv_volt_map(ps, m->link, speedo, temp);
        if (more < 0) return more;
        uv += more;
    }
    return uv;
}

uint32_t nv_volt_of_vid(const nv_volt *v, int vid) { return (uint32_t)((int32_t)v->base_uv + v->step_uv * vid); }

int nv_volt_vid(const nv_volt *v, uint32_t uv, uint32_t *uv_out) {
    if (v->type != NV_VOLT_GPIO || !v->ranged || !v->step_uv || !v->base_uv) return -1;
    int best = -1;
    uint32_t best_uv = 0;
    for (int i = 0; i <= v->vidmask; i++) {
        uint32_t u = nv_volt_of_vid(v, i);
        if (u < v->min_uv || u > v->max_uv || u < uv) continue;
        if (best < 0 || u < best_uv) {
            best = i;
            best_uv = u;
        }
    }
    if (best >= 0 && uv_out) *uv_out = best_uv;
    return best;
}

uint32_t nv_pll_calc(const nv_pll_limits *l, uint32_t refclk, uint32_t freq, int *pN, int *pM, int *pP) {
    if (!refclk || !freq || !l->in_max || !l->in_min) return 0;
    int P = (int)(l->vco_max / freq);
    if (P > l->p_max) P = l->p_max;
    if (P < l->p_min) P = l->p_min;
    int lM = (int)((refclk + l->in_max) / l->in_max), hM = (int)((refclk + l->in_min) / l->in_min);
    if (lM < l->m_min) lM = l->m_min;
    if (hM > l->m_max) hM = l->m_max;
    if (lM > hM) lM = hM;
    uint32_t best = 0;
    for (int M = lM; M <= hM; M++) {
        uint64_t tmp = (uint64_t)freq * (uint32_t)P * (uint32_t)M;
        int N = (int)(tmp / refclk);   /* rounded down: the result stays at or below freq */
        if (N < l->n_min) continue;
        if (N > l->n_max) break;
        uint32_t f = (uint32_t)((uint64_t)refclk * (uint32_t)N / (uint32_t)M / (uint32_t)P);
        if (f > best) {
            best = f;
            *pN = N;
            *pM = M;
            *pP = P;
        }
    }
    return best;
}
