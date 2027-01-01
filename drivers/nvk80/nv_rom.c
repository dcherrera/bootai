/*
 * nv_rom.c — the VBIOS image: read it from the PROM, walk its image chain
 *
 * Chain layout (PCI firmware spec + NVIDIA's NPDE extension) as nouveau reads
 * it in nvkm/subdev/bios/{image,pcir,npde}.c (MIT, see NOTICE). The PROM window
 * is BAR0 + 0x300000 with the PCI ROM shadow off (config 0x50 bit 0), as in
 * nvkm/subdev/bios/shadowrom.c; the bit is restored after the read.
 */

#include "nv_internal.h"

static uint32_t r8(const nv_rom *r, uint32_t o)  { return o < r->size ? r->data[o] : 0; }
static uint32_t r16(const nv_rom *r, uint32_t o) { return r8(r, o) | (r8(r, o + 1) << 8); }
static uint32_t r32(const nv_rom *r, uint32_t o) { return r16(r, o) | (r16(r, o + 2) << 16); }

#define SIG_PCIR 0x52494350u
#define SIG_RGIS 0x53494752u
#define SIG_NPDS 0x5344504eu
#define SIG_NPDE 0x4544504eu

static int parse_image(const nv_rom *r, uint32_t base, nv_romimg *im) {
    uint32_t sig = r16(r, base);
    if (sig != 0xaa55 && sig != 0xbb77 && sig != 0x4e56)
        return -1;
    uint32_t p = r16(r, base + 0x18);
    if (!p) return -1;
    p += base;
    uint32_t ps = r32(r, p);
    if (ps != SIG_PCIR && ps != SIG_RGIS && ps != SIG_NPDS)
        return -1;
    uint32_t hdr = r16(r, p + 0x0a);
    im->base   = base;
    im->vendor = (uint16_t)r16(r, p + 0x04);
    im->device = (uint16_t)r16(r, p + 0x06);
    im->size   = r16(r, p + 0x10) * 512;
    im->type   = (uint8_t)r8(r, p + 0x14);
    im->last   = (r8(r, p + 0x15) & 0x80) != 0;
    if (im->type == 0x70) {
        im->last = 1;
    } else {
        uint32_t e = (p + hdr + 0x0f) & ~0x0fu;
        if (r32(r, e) == SIG_NPDE) {
            im->size = r16(r, e + 0x08) * 512;
            im->last = (r8(r, e + 0x0a) & 0x80) != 0;
        }
    }
    return im->size ? 0 : -1;
}

static void find_bit(nv_rom *r) {
    uint32_t end = r->img[0].size < r->size ? r->img[0].size : r->size;
    for (uint32_t o = 0; o + 12 <= end; o++) {
        if (r->data[o] != 0xFF || r->data[o + 1] != 0xB8 || r->data[o + 2] != 'B' ||
            r->data[o + 3] != 'I' || r->data[o + 4] != 'T' || r->data[o + 5] != 0)
            continue;
        r->bit_off = o;
        uint32_t hs = r8(r, o + 8), es = r8(r, o + 9), n = r8(r, o + 10);
        for (uint32_t i = 0; i < n && es >= 6; i++) {
            uint32_t e = o + hs + i * es;
            if (r8(r, e) != 'i') continue;
            uint32_t d = r16(r, e + 4);
            if (d + 5 > r->size) break;
            uint32_t v = r32(r, d);
            r->version[0] = (uint8_t)(v >> 24);
            r->version[1] = (uint8_t)(v >> 16);
            r->version[2] = (uint8_t)(v >> 8);
            r->version[3] = (uint8_t)v;
            r->version[4] = (uint8_t)r8(r, d + 4);
            r->have_version = 1;
            break;
        }
        return;
    }
}

int nv_rom_parse(const uint8_t *data, uint32_t size, nv_rom *r) {
    const char *src = r->source;
    uint8_t *z = (uint8_t *)r;
    for (size_t i = 0; i < sizeof(*r); i++) z[i] = 0;
    r->source = src;
    r->data = data;
    r->size = size;

    uint32_t base = 0;
    while (r->nimg < 8 && base < size) {
        nv_romimg *im = &r->img[r->nimg];
        if (parse_image(r, base, im) != 0)
            break;
        uint32_t end = base + im->size;
        if (end > size) end = size;
        uint8_t s = 0;
        for (uint32_t i = base; i < end; i++) s = (uint8_t)(s + data[i]);
        im->sum = s;
        r->nimg++;
        r->used = end;
        if (im->last || end == base)
            break;
        base = end;
    }
    if (r->nimg == 0)
        return -1;
    find_bit(r);
    nv_sha256(data, r->used, r->sha);
    return 0;
}

int nv_rom_read_prom(const nv_gpu *g, uint8_t *buf, uint32_t max, uint32_t *got) {
    const char *why = 0;
    *got = 0;
    if (!nv_chip_ok(g, &why))
        return -1;
    const nv_pcidev *d = &g_nv.d[g->dev];
    uint32_t cfg50 = nv_cfg_rd32(d->bus, d->dev, d->fn, 0x50);
    if ((cfg50 & 1) && nv_cfg_write(d->bus, d->dev, d->fn, 0x50, cfg50 & ~1u, 1, 0) != 0)
        return -1;                                                /* shadow off: read the PROM */
    if (max > NV_ROM_MAX) max = NV_ROM_MAX;
    for (uint32_t i = 0; i + 4 <= max; i += 4) {
        uint32_t v = nv_rd32(g, NV_PROM + i);
        buf[i] = (uint8_t)v;
        buf[i + 1] = (uint8_t)(v >> 8);
        buf[i + 2] = (uint8_t)(v >> 16);
        buf[i + 3] = (uint8_t)(v >> 24);
        *got = i + 4;
        /* after the first 64 KB, stop at the end of the chain */
        if (*got == 65536 || (*got > 65536 && (*got & 0xFFFF) == 0)) {
            nv_rom probe;
            probe.source = 0;
            if (nv_rom_parse(buf, *got, &probe) == 0 && probe.used < *got &&
                probe.img[probe.nimg - 1].last)
                break;
        }
    }
    if (cfg50 & 1)
        nv_cfg_write(d->bus, d->dev, d->fn, 0x50, cfg50, 1, 0);
    return 0;
}
