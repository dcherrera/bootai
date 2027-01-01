/*
 * nv_internal.h — nvk80 internals (K80 / GK210 Phase 0), shared by nv_pci.c,
 * nv_chip.c, nv_clk.c, nv_rom.c, nv_map.c and nv_cmd.c. The host's side is
 * nvk80_platform.h.
 *
 * Phase 0 is read-only on the GPU. The only writes are what reading needs:
 * BAR sizing (gpu barsize: all-ones, read back, restore, decode off meanwhile),
 * the PROM shadow bit (gpu vbios prom: config 0x50 bit 0, restored) and the
 * memory-decode bit (gpu decode: only when asked), and giving an unassigned
 * BAR0 an address (gpu map: bridge windows + BAR0 + decode, config space only).
 */

#pragma once

#include "nvk80.h"
#include "nvk80_platform.h"

/* Everything below is internal: hidden visibility makes a position-independent
 * build reach g_nv RIP-relative, not through a GOT slot. A host that loads the
 * driver without applying relocations (BootAI, a UEFI image) would read a
 * link-time address out of that slot. make check-nvk80-got checks it. */
#pragma GCC visibility push(hidden)

#define NV_VENDOR        0x10DE
#define NV_DEV_K80       0x102D   /* Tesla K80, one GK210 die */
#define NV_BOOT0_GK210   0x0F22D0A1u

#define NV_MAX_DEVS      128      /* PCI functions remembered by the scan */
#define NV_MAX_GPUS      16
#define NV_MAX_PATH      8        /* bridges from the root bus to a die */
#define NV_ROM_MAX       (1024 * 1024)   /* the PROM window is 1 MB */

/* BAR0 register offsets read in Phase 0 */
#define NV_PMC_BOOT_0    0x000000
#define NV_PMC_ENABLE    0x000200
#define NV_PBUS_PCI_CFG  0x088000   /* PCI config mirror */
#define NV_PSTRAPS       0x101000
#define NV_POSTED_REG    0x02240C   /* bit 1 set by devinit (nouveau devinit/gf100.c) */
#define NV_PROM          0x300000   /* 1 MB PROM window */

/* ---- scan (nv_pci.c) ---- */

typedef struct {
    uint64_t base;        /* as programmed; 0 = unassigned */
    uint64_t size;        /* 0 until gpu barsize */
    uint32_t probe_lo, probe_hi;   /* what the BAR read back with all ones written */
    uint32_t probe_id;             /* config 0x00 read at that moment */
    uint8_t  mute;                 /* the function stopped answering while sized: size unknown */
    uint8_t  stuck;                /* the restore after sizing did not land */
    uint32_t settle_us;            /* longest wait for an answer after a write */
    uint8_t  is_io, is_64, prefetch, valid;
} nv_bar;

typedef struct {
    uint8_t  bus, dev, fn;
    uint8_t  hdr;         /* header type & 0x7f */
    uint16_t vendor, device;
    uint32_t class_rev;   /* config 0x08 */
    uint16_t command;
    uint8_t  sec, sub;    /* bridges: secondary/subordinate bus */
    uint8_t  pcie_cap;    /* 0 = no PCIe capability */
    int      parent;      /* index of the bridge above, -1 = root bus */
    /* bridges: forwarding windows (base > limit = closed) */
    uint64_t mem_base, mem_limit, pf_base, pf_limit;
    uint32_t io_base, io_limit;
} nv_pcidev;

typedef struct {
    int      dev;         /* index into the scan */
    int      path[NV_MAX_PATH];   /* bridges, root first */
    int      npath;
    nv_bar   bar[6];
    uint32_t rom_bar;     /* config 0x30 */
} nv_gpu;

typedef struct {
    nv_pcidev d[NV_MAX_DEVS];
    int       n;
    nv_gpu    gpu[NV_MAX_GPUS];
    int       ngpu;
    int       truncated;  /* more functions than NV_MAX_DEVS */
} nv_scan_t;

extern nv_scan_t g_nv;

void nv_scan(void);                          /* fills g_nv */
void nv_decode_bars(int bus, int dev, int fn, nv_bar bar[6]);
#define NV_SETTLE_MAX_US 5000000u    /* give up on an answer after 5 s */
int  nv_cfg_write(int bus, int dev, int fn, int off, uint32_t v, uint32_t mask, uint32_t *settle_us);
int  nv_bar_size(nv_gpu *g, int idx);       /* config write + restore; 0 = ok */
/* Can the CPU reach [addr, addr+len)? 1 = the die decodes memory and every
 * bridge above forwards it; else 0 and *why says which link is closed. */
int  nv_reachable(const nv_gpu *g, uint64_t addr, uint64_t len, const char **why);
uint16_t nv_link_status(const nv_pcidev *d, uint16_t *cap);   /* PCIe LnkSta (and LnkCap) */

/* ---- chip (nv_chip.c) ---- */

/* BAR0 read; 0xFFFFFFFF when BAR0 can't be reached (nv_chip_ok says why) */
int      nv_chip_ok(const nv_gpu *g, const char **why);
uint32_t nv_rd32(const nv_gpu *g, uint32_t off);

typedef struct {
    uint32_t boot0, pmc_enable, straps, posted_reg;
    uint32_t crystal_khz;
    int      bar1_strap;  /* PSTRAPS [17:14] */
    int      strap_override;
    int      posted;      /* 1 = devinit ran (0x2240c bit 1) */
} nv_chipinfo;

void nv_chip_read(const nv_gpu *g, nv_chipinfo *ci);
uint32_t nv_crystal_khz(uint32_t straps);

/* ---- clocks (nv_clk.c, from nouveau clk/gk104.c) ---- */

typedef struct {
    uint32_t mem, gpc, rop, hubk07, hubk06, hubk01, pmu, vdec;   /* kHz, 0 = off/unknown */
} nv_clocks;

void nv_clk_read(const nv_gpu *g, uint32_t crystal_khz, nv_clocks *c);

/* ---- ROM (nv_rom.c) ---- */

typedef struct {
    uint32_t base, size;
    uint8_t  type;        /* PCIR code type: 0 x86, 3 EFI, 0x70 NVIDIA */
    uint8_t  last;
    uint16_t vendor, device;
    uint8_t  sum;         /* byte sum over the image (0 = valid x86 checksum) */
} nv_romimg;

typedef struct {
    const uint8_t *data;
    uint32_t  size;       /* bytes read */
    uint32_t  used;       /* end of the last image in the chain */
    nv_romimg img[8];
    int       nimg;
    uint32_t  bit_off;    /* 'BIT' table, 0 = none */
    uint8_t   version[5]; /* BIT 'i' BIOS version, valid if have_version */
    int       have_version;
    uint8_t   sha[32];    /* over data[0..used) */
    const char *source;
} nv_rom;

int  nv_rom_parse(const uint8_t *data, uint32_t size, nv_rom *r);   /* 0 = chain found */
int  nv_rom_read_prom(const nv_gpu *g, uint8_t *buf, uint32_t max, uint32_t *got);

/* ---- map (nv_map.c) ---- */

typedef struct {
    int      intel;       /* host bridge 00:00.0 is Intel: TOLUD/PCIEXBAR decoded */
    uint32_t tolud;
    uint64_t ecam_base, ecam_len;
} nv_host;

void nv_host_read(nv_host *h);
int  nv_map_bar0(int die, uint64_t addr, const char **why);   /* 0 = mapped (and rescanned) */
void nv_watch(const nv_gpu *g, uint32_t ms);   /* read-only: id polled every ms */

/* ---- printing helpers (nv_cmd.c) ---- */

void nv_put_hex(uint64_t v, int digits);
void nv_put_dec(uint64_t v);
void nv_put_size(uint64_t bytes);
void nv_put_bdf(const nv_pcidev *d);
void nv_put_khz(uint32_t khz);

#pragma GCC visibility pop
