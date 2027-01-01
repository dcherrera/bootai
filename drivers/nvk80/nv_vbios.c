/*
 * nv_vbios.c — VBIOS lookups the devinit scripts need: addresses past image 0, BIT entries,
 * the BIT 'I' init tables, the RAM config index (BIT 'M', M0203)
 *
 * Ported from nouveau's drivers/gpu/drm/nouveau/nvkm/subdev/bios/{base,bit,init,ramcfg,M0203}.c
 * (nvbios_addr, bit_entry, init_table, init_script, init_unknown_script, nvbios_ramcfg_count,
 * nvbios_ramcfg_index, nvbios_M0203*). Those files' notice:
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

#include "nv_init.h"

void nv_vbios_set(nv_vbios *vb, const uint8_t *data, uint32_t size, uint32_t image0_size,
                  uint32_t imaged_addr, uint32_t bit_off) {
    vb->data = data;
    vb->size = size;
    vb->image0_size = image0_size;
    vb->imaged_addr = imaged_addr;
    vb->bit_off = bit_off;
    vb->ver_major = 0;
    nv_bit_entry e;
    if (nv_bit_entry_find(vb, 'i', &e) == 0 && e.length >= 4)
        vb->ver_major = nv_vb_rd08(vb, e.offset + 3u);
}

/* nvbios_addr: past image 0, the scripts' pointers continue in the 0xe0 image. 0 = out of range. */
static int vb_addr(const nv_vbios *vb, uint32_t *addr, uint32_t n) {
    if (*addr >= vb->image0_size && vb->imaged_addr)
        *addr = *addr - vb->image0_size + vb->imaged_addr;
    return *addr + n <= vb->size;
}

uint8_t nv_vb_rd08(const nv_vbios *vb, uint32_t a) {
    return vb_addr(vb, &a, 1) ? vb->data[a] : 0;
}

uint16_t nv_vb_rd16(const nv_vbios *vb, uint32_t a) {
    if (!vb_addr(vb, &a, 2)) return 0;
    return (uint16_t)(vb->data[a] | (vb->data[a + 1] << 8));
}

uint32_t nv_vb_rd32(const nv_vbios *vb, uint32_t a) {
    if (!vb_addr(vb, &a, 4)) return 0;
    return (uint32_t)vb->data[a] | ((uint32_t)vb->data[a + 1] << 8) |
           ((uint32_t)vb->data[a + 2] << 16) | ((uint32_t)vb->data[a + 3] << 24);
}

int nv_bit_entry_find(const nv_vbios *vb, uint8_t id, nv_bit_entry *e) {
    if (!vb->bit_off) return -1;
    uint32_t n = nv_vb_rd08(vb, vb->bit_off + 10);
    uint32_t step = nv_vb_rd08(vb, vb->bit_off + 9);
    uint32_t at = vb->bit_off + 12;
    while (n--) {
        if (nv_vb_rd08(vb, at) == id) {
            e->id      = id;
            e->version = nv_vb_rd08(vb, at + 1);
            e->length  = nv_vb_rd16(vb, at + 2);
            e->offset  = nv_vb_rd16(vb, at + 4);
            return 0;
        }
        at += step;
    }
    return -1;
}

/* BIT 'I' only: the K80 VBIOS has BIT; the BMP (pre-BIT) layout is not ported. */
uint16_t nv_init_table(const nv_vbios *vb, uint16_t *len) {
    nv_bit_entry e;
    if (nv_bit_entry_find(vb, 'I', &e) != 0) return 0;
    *len = e.length;
    return e.offset;
}

uint16_t nv_init_table_ptr(const nv_vbios *vb, uint16_t off) {
    uint16_t len = 0, data = nv_init_table(vb, &len);
    if (!data || len < off + 2) return 0;
    return nv_vb_rd16(vb, (uint32_t)data + off);
}

uint16_t nv_init_script(const nv_vbios *vb, int index) {
    uint16_t t = nv_init_table_ptr(vb, 0x00);
    return t ? nv_vb_rd16(vb, (uint32_t)t + (uint32_t)index * 2u) : 0;
}

uint16_t nv_init_unknown_script(const nv_vbios *vb) {
    uint16_t len = 0, data = nv_init_table(vb, &len);
    return (data && len >= 16) ? nv_vb_rd16(vb, (uint32_t)data + 14u) : 0;
}

uint8_t nv_ramcfg_count(const nv_vbios *vb) {
    nv_bit_entry m;
    if (nv_bit_entry_find(vb, 'M', &m) != 0) return 0;
    if (m.version == 1 && m.length >= 5) return nv_vb_rd08(vb, m.offset + 2u);
    if (m.version == 2 && m.length >= 3) return nv_vb_rd08(vb, m.offset + 0u);
    return 0;
}

/* M0203 table (BIT 'M' v2 +3): version 0x10 entries {type|strap<<4, group}; type 0 = RAMCFG */
static int m0203_group(const nv_vbios *vb, const nv_bit_entry *m, uint8_t strap, uint8_t *group) {
    if (m->version != 2 || m->length <= 4) return -1;
    uint16_t t = nv_vb_rd16(vb, m->offset + 3u);
    if (!t || nv_vb_rd08(vb, t) != 0x10) return -1;
    uint8_t hdr = nv_vb_rd08(vb, t + 1u), len = nv_vb_rd08(vb, t + 2u), cnt = nv_vb_rd08(vb, t + 3u);
    if (nv_vb_rd08(vb, t + 4u) != 0x00) return -1;   /* M0203T_TYPE_RAMCFG */
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t e = (uint32_t)t + hdr + i * len;
        if ((nv_vb_rd08(vb, e) >> 4) == strap) {
            *group = nv_vb_rd08(vb, e + 1u) & 0x0f;
            return 0;
        }
    }
    return -1;
}

uint8_t nv_ramcfg_index(const nv_vbios *vb, uint8_t strap) {
    nv_bit_entry m;
    uint16_t xlat = 0;
    if (nv_bit_entry_find(vb, 'M', &m) == 0) {
        if (m.version == 1 && m.length >= 5) xlat = nv_vb_rd16(vb, m.offset + 3u);
        if (m.version == 2 && m.length >= 3) {
            uint8_t group;
            if (m.length >= 7 && m0203_group(vb, &m, strap, &group) == 0) return group;
            xlat = nv_vb_rd16(vb, m.offset + 1u);
        }
    }
    return xlat ? nv_vb_rd08(vb, (uint32_t)xlat + strap) : strap;
}
