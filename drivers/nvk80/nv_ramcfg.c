/*
 * nv_ramcfg.c — the VBIOS's memory tables for a GDDR5 reclock (see nv_ramcfg.h)
 *
 * Ported from nouveau's drivers/gpu/drm/nouveau/nvkm/subdev/bios/{rammap,timing,M0205,M0209}.c (the
 * v0x11 rammap/ramcfg, v0x20 timing and v0x10 M0205/M0209 forms) and fb/ramgk104.c
 * (gk104_ram_ctor_data's version checks, gk104_ram_init's script list, gk104_ram_train_type). Those
 * files' notice:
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

#include "nv_ramcfg.h"

#define R8(a)  nv_vb_rd08(vb, (a))
#define R16(a) nv_vb_rd16(vb, (a))
#define R32(a) nv_vb_rd32(vb, (a))
#define BIT(v, m, s) ((uint8_t)(((v) & (m)) >> (s)))

/* BIT 'P' v2 + 4: the rammap; its header */
static uint32_t rammap_table(const nv_vbios *vb, uint8_t *hdr, uint8_t *cnt, uint8_t *len, uint8_t *snr,
                             uint8_t *ssz) {
    nv_bit_entry P;
    if (nv_bit_entry_find(vb, 'P', &P) != 0 || P.version != 2) return 0;
    uint32_t t = R32(P.offset + 4);
    if (!t || R8(t) != 0x11) return 0;
    *hdr = R8(t + 1);
    *cnt = R8(t + 5);
    *len = R8(t + 2);
    *snr = R8(t + 4);
    *ssz = R8(t + 3);
    return t;
}

static void read_rammap(const nv_vbios *vb, uint32_t d, nv_ramcfg *c) {
    c->rammap_min = R16(d + 0x00);
    c->rammap_max = R16(d + 0x02);
    c->rammap_11_08_01 = BIT(R8(d + 0x08), 0x01, 0);
    c->rammap_11_08_0c = BIT(R8(d + 0x08), 0x0c, 2);
    c->rammap_11_08_10 = BIT(R8(d + 0x08), 0x10, 4);
    uint32_t t = R32(d + 0x09);
    c->rammap_11_09_01ff = (uint16_t)(t & 0x000001ff);
    c->rammap_11_0a_03fe = (uint16_t)((t & 0x0003fe00) >> 9);
    c->rammap_11_0a_0400 = BIT(t, 0x00040000, 18);
    c->rammap_11_0a_0800 = BIT(t, 0x00080000, 19);
    c->rammap_11_0b_01f0 = BIT(t, 0x01f00000, 20);
    c->rammap_11_0b_0200 = BIT(t, 0x02000000, 25);
    c->rammap_11_0b_0400 = BIT(t, 0x04000000, 26);
    c->rammap_11_0b_0800 = BIT(t, 0x08000000, 27);
    c->rammap_11_0d = R8(d + 0x0d);
    c->rammap_11_0e = R8(d + 0x0e);
    c->rammap_11_0f = R8(d + 0x0f);
    c->rammap_11_11_0c = BIT(R8(d + 0x11), 0x0c, 2);
}

static void read_ramcfg(const nv_vbios *vb, uint32_t d, nv_ramcfg *c) {
    uint8_t b1 = R8(d + 1), b2 = R8(d + 2), b3 = R8(d + 3), b7 = R8(d + 7), b8 = R8(d + 8);
    c->ramcfg_timing = R8(d + 0x00);
    c->ramcfg_11_01_01 = BIT(b1, 0x01, 0);
    c->ramcfg_11_01_02 = BIT(b1, 0x02, 1);
    c->ramcfg_11_01_04 = BIT(b1, 0x04, 2);
    c->ramcfg_11_01_08 = BIT(b1, 0x08, 3);
    c->ramcfg_11_01_10 = BIT(b1, 0x10, 4);
    c->ramcfg_DLLoff = BIT(b1, 0x20, 5);
    c->ramcfg_11_01_40 = BIT(b1, 0x40, 6);
    c->ramcfg_11_01_80 = BIT(b1, 0x80, 7);
    c->ramcfg_11_02_03 = BIT(b2, 0x03, 0);
    c->ramcfg_11_02_04 = BIT(b2, 0x04, 2);
    c->ramcfg_11_02_08 = BIT(b2, 0x08, 3);
    c->ramcfg_11_02_10 = BIT(b2, 0x10, 4);
    c->ramcfg_11_02_40 = BIT(b2, 0x40, 6);
    c->ramcfg_11_02_80 = BIT(b2, 0x80, 7);
    c->ramcfg_11_03_0f = BIT(b3, 0x0f, 0);
    c->ramcfg_11_03_30 = BIT(b3, 0x30, 4);
    c->ramcfg_11_03_c0 = BIT(b3, 0xc0, 6);
    c->ramcfg_11_03_f0 = BIT(b3, 0xf0, 4);
    c->ramcfg_11_04 = R8(d + 0x04);
    c->ramcfg_11_06 = R8(d + 0x06);
    c->ramcfg_11_07_02 = BIT(b7, 0x02, 1);
    c->ramcfg_11_07_04 = BIT(b7, 0x04, 2);
    c->ramcfg_11_07_08 = BIT(b7, 0x08, 3);
    c->ramcfg_11_07_10 = BIT(b7, 0x10, 4);
    c->ramcfg_11_07_40 = BIT(b7, 0x40, 6);
    c->ramcfg_11_07_80 = BIT(b7, 0x80, 7);
    c->ramcfg_11_08_01 = BIT(b8, 0x01, 0);
    c->ramcfg_11_08_02 = BIT(b8, 0x02, 1);
    c->ramcfg_11_08_04 = BIT(b8, 0x04, 2);
    c->ramcfg_11_08_08 = BIT(b8, 0x08, 3);
    c->ramcfg_11_08_10 = BIT(b8, 0x10, 4);
    c->ramcfg_11_08_20 = BIT(b8, 0x20, 5);
    c->ramcfg_11_09 = R8(d + 0x09);
}

/* BIT 'P' v2 + 8: timing v0x20, entry idx */
static int read_timing(const nv_vbios *vb, int idx, nv_ramcfg *c) {
    nv_bit_entry P;
    if (nv_bit_entry_find(vb, 'P', &P) != 0 || P.version != 2) return -1;
    uint32_t t = R32(P.offset + 8);
    if (!t) return -1;
    if (R8(t) != 0x20) return -2;
    uint8_t hdr = R8(t + 1), cnt = R8(t + 5), len = R8(t + 2), snr = R8(t + 4), ssz = R8(t + 3);
    if (idx >= cnt) return -1;
    uint32_t d = t + hdr + (uint32_t)idx * (len + snr * ssz);
    c->timing_ver = 0x20;
    c->timing_hdr = len;
    if (len < 0x33) return -2;
    for (int i = 0; i < 11; i++) c->timing[i] = R32(d + 4u * (uint32_t)i);
    uint8_t e = R8(d + 0x2e), f = R8(d + 0x2f), z = R8(d + 0x30);
    c->timing_20_2e_03 = BIT(e, 0x03, 0);
    c->timing_20_2e_30 = BIT(e, 0x30, 4);
    c->timing_20_2e_c0 = BIT(e, 0xc0, 6);
    c->timing_20_2f_03 = BIT(f, 0x03, 0);
    uint16_t w = R16(d + 0x2c);
    c->timing_20_2c_003f = BIT(w, 0x003f, 0);
    c->timing_20_2c_1fc0 = BIT(w, 0x1fc0, 6);
    c->timing_20_30_07 = BIT(z, 0x07, 0);
    c->timing_20_30_f8 = BIT(z, 0xf8, 3);
    w = R16(d + 0x31);
    c->timing_20_31_0007 = BIT(w, 0x0007, 0);
    c->timing_20_31_0078 = BIT(w, 0x0078, 3);
    c->timing_20_31_0780 = BIT(w, 0x0780, 7);
    c->timing_20_31_0800 = BIT(w, 0x0800, 11);
    c->timing_20_31_7000 = BIT(w, 0x7000, 12);
    c->timing_20_31_8000 = BIT(w, 0x8000, 15);
    return 0;
}

int nv_ramcfg_read(const nv_vbios *vb, int i, uint8_t ramcfg, nv_ramcfg *c) {
    uint8_t *z = (uint8_t *)c;
    for (uint32_t k = 0; k < sizeof *c; k++) z[k] = 0;
    uint8_t hdr, cnt, len, snr, ssz;
    uint32_t t = rammap_table(vb, &hdr, &cnt, &len, &snr, &ssz);
    if (!t || i < 0 || i >= cnt) return -1;
    uint32_t d = t + hdr + (uint32_t)i * (len + snr * ssz);
    c->rammap_ver = 0x11;
    c->rammap_hdr = len;
    if (len < 0x12) return -2;   /* gk104_ram_ctor_data: hdr < 0x12 */
    read_rammap(vb, d, c);
    if (ramcfg >= snr) return -1;
    c->ramcfg_ver = 0x11;
    c->ramcfg_hdr = ssz;
    if (ssz < 0x0a) return -2;
    read_ramcfg(vb, d + len + (uint32_t)ramcfg * ssz, c);
    if (c->ramcfg_timing != 0xff) {
        int rc = read_timing(vb, c->ramcfg_timing, c);
        if (rc) return rc == -1 ? -2 : rc;
    }
    return 0;
}

int nv_rammap_scripts(const nv_vbios *vb, uint32_t *first) {
    uint8_t hdr, cnt, len, snr, ssz;
    uint32_t t = rammap_table(vb, &hdr, &cnt, &len, &snr, &ssz);
    if (!t || hdr < 0x15) return 0;
    *first = R32(t + 0x10);   /* nouveau: "guess u32..." */
    return R8(t + 0x14);      /* "guess at count" */
}

uint32_t nv_rammap_script(const nv_vbios *vb, uint32_t first, int i) { return R32(first + 4u * (uint32_t)i); }

/* ---- link training (BIT 'M' v2: M0205 at +5, M0209 at +9) ---- */

static uint32_t m_table(const nv_vbios *vb, uint32_t off, uint32_t minlen) {
    nv_bit_entry M;
    if (nv_bit_entry_find(vb, 'M', &M) != 0 || M.version != 2 || M.length <= minlen) return 0;
    uint32_t t = R32(M.offset + off);
    return t && R8(t) == 0x10 ? t : 0;
}

/* M0209 entry ent's 256 values (nvbios_M0209Sp): bits-wide fields, repeating every modulo */
static int m0209_values(const nv_vbios *vb, uint32_t t, int ent, uint32_t out[256], uint8_t *v02_07, uint8_t *v03) {
    uint8_t hdr = R8(t + 1), len = R8(t + 2), ssz = R8(t + 3), cnt = R8(t + 4);
    if (ent < 0 || ent >= cnt) return -1;
    uint32_t e = t + hdr + (uint32_t)ent * (len + ssz);
    uint8_t bits = R8(e) & 0x3f, modulo = R8(e + 1);
    if (v02_07) *v02_07 = R8(e + 2) & 0x07;
    if (v03) *v03 = R8(e + 3);
    if (!modulo || bits > 32) return -1;
    uint32_t s = e + len;
    uint32_t mask = bits == 32 ? 0xffffffffu : (uint32_t)((1ull << bits) - 1);
    for (int i = 0; i < 256; i++) {
        uint32_t b = (uint32_t)(i % modulo) * bits;
        out[i] = (R32(s + b / 8) >> (b % 8)) & mask;
    }
    return 0;
}

int nv_ram_train_read(const nv_vbios *vb, uint8_t ramcfg, nv_ram_train *tr) {
    uint8_t *z = (uint8_t *)tr;
    for (uint32_t k = 0; k < sizeof *tr; k++) z[k] = 0;
    uint32_t t5 = m_table(vb, 0x05, 0x08), t9 = m_table(vb, 0x09, 0x0c);
    if (!t5 || !t9) return -1;
    uint8_t hdr = R8(t5 + 1), len = R8(t5 + 2), ssz = R8(t5 + 3), snr = R8(t5 + 4), cnt = R8(t5 + 5);
    static uint32_t remap[256];
    for (int i = 0; i < cnt; i++) {
        uint32_t e = t5 + hdr + (uint32_t)i * (len + snr * ssz);
        uint32_t *value;
        uint8_t type = R8(e) & 0x0f;
        switch (type) {
        case 0x00: value = tr->type00; break;
        case 0x01: value = tr->type01; break;
        case 0x04: value = tr->type04; break;
        case 0x06: value = tr->type06; break;
        case 0x07: value = tr->type07; break;
        case 0x08: value = tr->type08; break;
        case 0x09: value = tr->type09; break;
        default: continue;
        }
        if (ramcfg >= snr) return -1;
        int ent = R8(e + len + (uint32_t)ramcfg * ssz);   /* the training data index for this strap */
        uint8_t v02_07 = 0, v03 = 0;
        if (m0209_values(vb, t9, ent, value, &v02_07, &v03) != 0) return -1;
        if (v02_07 == 2) {   /* another entry's values, indexed by these */
            if (m0209_values(vb, t9, v03, remap, 0, 0) != 0) return -1;
            for (int k = 0; k < 256; k++) {
                if (value[k] >= 256) return -1;
                value[k] = remap[value[k]];
            }
        } else if (v02_07 != 1) {
            return -1;
        }
        tr->mask |= (uint16_t)(1u << type);
    }
    return 0;
}
