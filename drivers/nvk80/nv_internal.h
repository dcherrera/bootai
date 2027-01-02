/*
 * nv_internal.h — nvk80 internals (K80 / GK210 Phase 0), shared by nv_pci.c,
 * nv_chip.c, nv_clk.c, nv_rom.c, nv_map.c, nv_falcon.c and the commands. The host's side
 * is nvk80_platform.h.
 *
 * Phase 0 is read-only on the GPU. The only writes are what reading needs:
 * BAR sizing (gpu barsize: all-ones, read back, restore, decode off meanwhile),
 * the PROM shadow bit (gpu vbios prom: config 0x50 bit 0, restored) and the
 * memory-decode bit (gpu decode: only when asked), and giving an unassigned
 * BAR0 an address (gpu map: bridge windows + BAR0 + decode, config space only).
 *
 * Phase 1 adds GPU register writes, only where nv_wr_allowed says: PMC_ENABLE (the graphics
 * engine on/off), 0x260 and the graphics engine's falcons (FECS, GPCCS).
 * Phase 2 adds the power-gate steps (nv_pgob.c) and PRAMIN (nv_vram.c) to nv_wr_allowed, and devinit
 * (nv_devinit.c), whose writes go where the die's VBIOS says (nv_devinit_wr_ok).
 */

#pragma once

#include "nvk80.h"
#include "nvk80_platform.h"
#include "nvkb.h"
#include "nv_pstate.h"

/* Everything below is internal: hidden visibility makes a position-independent
 * build reach g_nv RIP-relative, not through a GOT slot. A host that loads the
 * driver without applying relocations (BootAI before efi/reloc.c, a bare UEFI image) would read a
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

/* Phase 1: the graphics engine (PGRAPH) and its context-switch falcons */
#define NV_PMC_ENABLE_GR 0x00001000u   /* PMC_ENABLE bit 12 */
#define NV_PMC_UNK260    0x000260
#define NV_FECS          0x409000   /* hub falcon */
#define NV_GPCCS_BCAST   0x41a000   /* every GPC's falcon at once */
#define NV_GPCCS(i)      (0x502000u + (uint32_t)(i) * 0x8000u)
#define NV_MAX_GPC       16
#define NV_GR_UNITS      0x409604   /* [4:0] GPCs, [20:16] ROPs */
/* PRI ring master (names as NVIDIA's nvgpu driver uses them; values from the die's VBIOS) */
#define NV_RING_COMMAND_DATA  0x120048
#define NV_RING_COMMAND       0x12004c
#define NV_RING_START_RESULTS 0x120050   /* bit 0: connectivity pass */
#define NV_RING_INTR_STATUS0  0x120058
#define NV_RING_0x120060      0x120060
#define NV_RING_ENUM_FBP      0x120074
#define NV_RING_ENUM_GPC      0x120078
#define NV_RING_SYS_DECODE    0x122204
#define NV_TOP_NUM_GPCS       0x022430   /* PTOP: GPCs, TPCs per GPC, FBPs at +4, +8 */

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

/* BAR0 write, only where nv_wr_allowed says (the engines Phase 1 brings up); -1 = refused */
int      nv_wr_allowed(uint32_t off);
int      nv_wr32(const nv_gpu *g, uint32_t off, uint32_t v);

/* ---- clocks (nv_clk.c, from nouveau clk/gk104.c) ---- */

typedef struct {
    uint32_t mem, gpc, rop, hubk07, hubk06, hubk01, pmu, vdec;   /* kHz, 0 = off/unknown */
} nv_clocks;

void nv_clk_read(const nv_gpu *g, uint32_t crystal_khz, nv_clocks *c);

/* Setting them (nouveau gk104_clk_calc/_prog): engine idx 0 gpc, 1 rop, 2 hubk07, 7 hubk06, 8 hubk01,
 * 0xc pmu, 0xe vdec. nv_clk_calc plans the VBIOS domains khz[NV_DOMS] (nv_pstate.h; 0 = leave it),
 * through dividers or the engine's PLL (limits from the VBIOS); -1 = a domain no path reaches.
 * nv_clk_prog writes the plan: 0, or -(1 + stage) with *bad the engine that failed. */
typedef struct { uint32_t freq, ssel, mdiv, dsrc, ddiv, coef; } nv_clk_eng;
typedef struct { nv_clk_eng eng[16]; } nv_clk_plan;
int nv_clk_calc(const nv_gpu *g, uint32_t crystal_khz, const nv_vbios *vb, const uint32_t *khz, nv_clk_plan *p);
int nv_clk_prog(const nv_gpu *g, const nv_clk_plan *p, int *bad);
int nv_clk_dom_of(int idx);   /* the VBIOS domain of engine idx, -1 = none */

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

/* ---- falcons (nv_falcon.c, commands in nv_fal_cmd.c) ---- */

#define NV_FAL_MAILBOX0  0x040
#define NV_FAL_MAILBOX1  0x044
#define NV_FAL_CPUCTL    0x100
#define NV_FAL_CPUCTL_START  0x2u
#define NV_FAL_CPUCTL_HALTED 0x10u
#define NV_FAL_BOOTVEC   0x104
#define NV_FAL_HWCFG     0x108   /* [8:0] IMEM, [16:9] DMEM, in 256-byte units */
#define NV_FAL_DMACTL    0x10c
#define NV_FAL_IMEMC     0x180
#define NV_FAL_IMEMD     0x184
#define NV_FAL_IMEMT     0x188
#define NV_FAL_DMEMC     0x1c0
#define NV_FAL_DMEMD     0x1c4
#define NV_FAL_MEMC_AINCW 0x01000000u   /* IMEMC/DMEMC: auto-increment on write */
#define NV_FAL_MEMC_AINCR 0x02000000u   /* ... on read */
#define NV_FAL_SCRATCH0  0x800   /* CC_SCRATCH_VAL(0); (1) = +4, (7) = +0x1c */

/* Pointers apart on purpose: gcc -O3 would build two adjacent pointer stores from a constant pool
 * of absolute addresses (SLP); the driver needs no relocations (make check-nvk80-got). */
typedef struct {
    const uint32_t *code;
    uint32_t ncode;          /* 32-bit words */
    const uint32_t *data;
    uint32_t ndata;
} nv_fw;

typedef struct {
    uint32_t hwcfg, cpuctl, mbox0, mbox1;
    uint32_t imem, dmem;     /* bytes */
    int      alive;          /* HWCFG is not a PRI error */
} nv_falinfo;

enum { NV_PROBE_INFO, NV_PROBE_UPLOAD, NV_PROBE_VERIFY, NV_PROBE_START, NV_PROBE_HALT,
       NV_PROBE_ANSWER, NV_PROBE_OK };
typedef struct {
    int      stage;          /* the step that failed, NV_PROBE_OK when it answered */
    uint32_t key, nonce, mbox0, mbox1, cpuctl, where;
} nv_probe_result;

enum { NV_CTX_RESET, NV_CTX_FIT, NV_CTX_UPLOAD, NV_CTX_VERIFY, NV_CTX_LISTS, NV_CTX_START,
       NV_CTX_INIT, NV_CTX_OK };
typedef struct {
    int      stage, gpcs;
    uint32_t bad_falcon, where;        /* NV_CTX_FIT/VERIFY: which falcon, first bad word */
    uint32_t scratch0, ctx_size, trace;
} nv_ctxctl_result;

void nv_fw_probe(nv_fw *fw);   /* our probe program */
void nv_fw_fecs(nv_fw *fw);    /* gk110 hub microcode */
void nv_fw_gpccs(nv_fw *fw);   /* gk110 gpc microcode */
int  nv_pri_err(uint32_t v);         /* all ones or 0xbadfxxxx: nothing answered */
int  nv_fal_info(const nv_gpu *g, uint32_t base, nv_falinfo *fi);
int  nv_fal_fits(const nv_falinfo *fi, const nv_fw *fw);
int  nv_gr_reset(const nv_gpu *g);
int  nv_gr_gpcs(const nv_gpu *g);
int  nv_fal_upload(const nv_gpu *g, uint32_t base, const nv_fw *fw);
int  nv_fal_verify(const nv_gpu *g, uint32_t base, const nv_fw *fw, uint32_t *where);
int  nv_fal_start(const nv_gpu *g, uint32_t base);
int  nv_poll(const nv_gpu *g, uint32_t off, uint32_t mask, uint32_t want, uint32_t timeout_us,
             uint32_t *last);
int  nv_fal_probe(const nv_gpu *g, uint32_t base, nv_probe_result *r);
int  nv_ctxctl_run(const nv_gpu *g, uint32_t timeout_us, nv_ctxctl_result *r);
/* the same without the PGRAPH reset first (GR init, nv_grinit.c, ran in between) */
int  nv_ctxctl_start(const nv_gpu *g, uint32_t timeout_us, nv_ctxctl_result *r);

/* gpu wr N OFF VAL | gr N on|off|reset | falcon N [probe|ctxctl] | falcon N dump F imem|dmem OFF CNT */
void nv_cmd_wr(int die, uint32_t off, uint32_t val);
void nv_cmd_gr(int die, const char *op);
void nv_cmd_falcon(int die, const char *op);
void nv_cmd_fal_dump(int die, uint32_t base, int imem, uint32_t off, uint32_t cnt);

/* ---- PRI ring (nv_ring.c) ---- */

typedef struct {
    uint32_t command, start, intr, fbps, gpcs, decode;
} nv_ringinfo;

void nv_ring_read(const nv_gpu *g, nv_ringinfo *ri);
int  nv_ring_start(const nv_gpu *g);   /* 0 ok, -1 write refused, -2 the command never finished */
void nv_cmd_ring(int die, int start);


/* ---- context-switch register lists (nv_grctx.c, nouveau's gk110 grctx packs) ---- */

typedef struct { uint32_t addr, count, pitch, data; } nv_gr_init;
enum { NV_GRCTX_HUB, NV_GRCTX_GPC_0, NV_GRCTX_GPC_1, NV_GRCTX_TPC, NV_GRCTX_PPC, NV_GRCTX_ZCULL };
int nv_grctx_list(int which, const nv_gr_init **list, uint32_t *n);   /* 0 ok */
/* append list `which` to falcon's DMEM list at DMEM[starstar] (register offsets from base) */
int nv_fal_csdata(const nv_gpu *g, uint32_t falcon, int which, uint32_t starstar, uint32_t base);
int nv_ctxctl_lists(const nv_gpu *g, int gpcs);   /* hub list into FECS, GPC/TPC/PPC into each GPCCS */

/* ---- power-gate override (nv_pgob.c, nouveau pmu/gk110.c gk110_pmu_pgob) ---- */

#define NV_PMC_ENABLE_PGOB 0x08000000u   /* PMC_ENABLE bit 27, held while the islands switch */
#define NV_PGOB_PMU_78C    0x10a78c
#define NV_PGOB_6B4        0x0206b4
#define NV_PGOB_STEPS      16            /* power-switch writes to 0x020520..0x020530 */
typedef struct {
    uint32_t last[NV_PGOB_STEPS];   /* each step's register when its wait ended */
    int      failed_step;           /* first step whose bit 31 stayed set for 2 s, -1 = none */
    uint32_t pmc;                   /* PMC_ENABLE after */
} nv_pgob_result;
int nv_pgob_reg(uint32_t off);      /* the registers nv_gr_pgob writes (nv_wr_allowed) */
int nv_gr_pgob(const nv_gpu *g, nv_pgob_result *r);   /* 0 ok, -1 a write refused, -2 a step timed out */

/* ---- VRAM through PRAMIN (nv_vram.c) ---- */

#define NV_PRAMIN_BASE   0x001700   /* the 1 MB window at BAR0 + 0x700000: VRAM address >> 16 */
#define NV_MAX_FBP       8
#define NV_VRAM_BLOCK    4096       /* bytes per MB in the sparse pass */
#define NV_VRAM_BAD_KEEP 8
typedef struct {
    uint32_t mb, dense_mb;
    uint64_t sparse_wr_ns, sparse_rd_ns, dense_ns;   /* PTIMER */
    uint32_t errors;
    int      nbad;
    uint64_t bad_addr[NV_VRAM_BAD_KEEP];
    uint32_t bad_want[NV_VRAM_BAD_KEEP], bad_got[NV_VRAM_BAD_KEEP];
} nv_vram_result;
int      nv_pramin_reg(uint32_t off);   /* 0x1700 and the window (nv_wr_allowed) */
uint32_t nv_vram_mb(const nv_gpu *g, uint32_t fbp_mb[NV_MAX_FBP], int *nfbp);   /* MiB, 0 = none */
int      nv_vram_test(const nv_gpu *g, uint32_t dense_mb, nv_vram_result *r);  /* 0 ok, -2 errors */
void     nv_cmd_vram(int die, int test, uint32_t dense_mb);
uint32_t nv_vram_pattern(uint64_t addr, int inv);

/* ---- devinit (nv_devinit.c; the script interpreter is nv_init.h) ---- */

int  nv_devinit_wr_ok(uint32_t off);   /* 1 = a VBIOS script may write there */
void nv_cmd_devinit(int die, const char *op);   /* "" status, "parse", "run", "run trace" */

/* ---- VRAM as memory (nv_mem.c) ---- */

#define NV_ARENA_BASE    0x01000000ull   /* the driver's VRAM arena: 16 MB .. 32 MB */
#define NV_ARENA_SIZE    0x01000000u
#define NV_BAR_FLUSH     0x070000
uint32_t nv_vram_rd32(const nv_gpu *g, uint64_t pa);
void     nv_vram_wr32(const nv_gpu *g, uint64_t pa, uint32_t v);
void     nv_vram_fill(const nv_gpu *g, uint64_t pa, uint32_t bytes, uint32_t v);
void     nv_pramin_forget(const nv_gpu *g);   /* someone else moved 0x1700 */
int      nv_bar_flush(const nv_gpu *g);       /* 0 ok, -1 refused, else the wait timed out */
void     nv_arena_reset(const nv_gpu *g);
uint32_t nv_arena_gen(const nv_gpu *g);       /* bumped by every reset */
uint64_t nv_arena_used(const nv_gpu *g);
uint64_t nv_vram_alloc(const nv_gpu *g, uint32_t bytes, uint32_t align);   /* zeroed; 0 = full */
int      nv_vram_wait(const nv_gpu *g, uint64_t pa, uint32_t want, uint32_t us, uint32_t *last);

/* ---- GPU virtual memory (nv_mmu.c) ---- */

#define NV_MMU_CTRL      0x100c80   /* bit 0: big pages 64 KB (1) / 128 KB (0); [23:16] TLB slots */
#define NV_LTC_LPG       0x17e8c0   /* bit 1: LTC told big pages are 128 KB (nouveau gk104_ltc_init) */
#define NV_VM_PDES       512
#define NV_MAP_PRIV      0x2u
#define NV_MAP_RO        0x4u
typedef struct {
    uint64_t pd;                  /* page directory in VRAM (4 KB) */
    uint64_t limit;               /* bytes of VA */
    uint64_t spt[NV_VM_PDES];     /* small-page table per PDE, 0 = none */
} nv_vm;
int  nv_mmu_reg(uint32_t off);
int  nv_mmu_init(const nv_gpu *g);
int  nv_vm_new(const nv_gpu *g, nv_vm *vm, uint64_t limit);
int  nv_vm_map(const nv_gpu *g, nv_vm *vm, uint64_t va, uint64_t pa, uint64_t bytes, uint32_t flags);
int  nv_vm_walk(const nv_gpu *g, const nv_vm *vm, uint64_t va, uint64_t *pa, uint32_t *pte_lo);
void nv_vm_join(const nv_gpu *g, const nv_vm *vm, uint64_t inst);
int  nv_vm_flush(const nv_gpu *g, const nv_vm *vm, int hub_only);

/* ---- PFIFO, channels (nv_fifo.c; commands nv_fifo_cmd.c) ---- */

#define NV_PMC_ENABLE_FIFO 0x00000100u
#define NV_FIFO_FAULT_ID 0x00259c
#define NV_MAX_PBDMA     4
#define NV_MAX_CHAN      8          /* channel ids we hand out (USERD pages for 0..7) */
#define NV_USERD_SIZE    0x200u
#define NV_GP_LOG2       9          /* 512 GPFIFO entries */
#define NV_PB_BYTES      0x10000u
#define NV_VA_ARENA      0x20000000ull   /* the arena in every channel's VM (VA != PA on purpose) */
#define NV_VM_LIMIT      0x100000000ull  /* 4 GB: the compute heap reaches up to it (nv_shim.c) */
#define NV_BAR1_USERD_VA 0x00100000ull
#define NV_BAR1_VA_LIMIT 0x01000000ull
#define NV_TOP_MAX       16
#define NV_TOP_GR        0
#define NV_TOP_CE0       1
/* push buffer method header, incrementing (NVA06F_DMA_SEC_OP_INC_METHOD) */
#define NV_PB_INC(subc, mthd, n) (0x20000000u | ((uint32_t)(n) << 16) | ((uint32_t)(subc) << 13) | ((uint32_t)(mthd) >> 2))
typedef struct { int type, engine, runl, reset; } nv_topdev;   /* -1 = not given */
typedef struct { nv_topdev dev[NV_TOP_MAX]; int n; } nv_top;
typedef struct {
    int      used, chid, runl, bound, on_runlist;
    uint64_t inst, userd, gpfifo, pb, runlist;   /* VRAM */
    uint64_t gp_va, pb_va;
    uint32_t gp_put, pb_put;                     /* entries / bytes pushed */
} nv_chan;
typedef struct {
    int      ready;
    nv_top   top;
    uint32_t pbdma_mask;
    uint64_t userd, bar1_inst;
    nv_vm    bar1, vm;
    nv_chan  ch[NV_MAX_CHAN];
} nv_fifo;
#define NV_PBDMA_DIAG 14
typedef struct {
    uint32_t intr, bind_err, chsw_err, fault_id, fault[4], engine0;
    int      fault_unit;
    uint32_t pbdma[NV_PBDMA_DIAG];   /* GP_PUT GP_GET GP_BASE GP_BASE_HI USERD SIG GET PUT STATUS CHAN INTR0 INTR1 MTHD0 DATA0 */
} nv_fifo_diag;
int      nv_fifo_reg(uint32_t off);
nv_fifo *nv_fifo_of(const nv_gpu *g);
void     nv_top_read(const nv_gpu *g, nv_top *t);
const nv_topdev *nv_top_find(const nv_top *t, int type);
int      nv_engine_on(const nv_gpu *g, const nv_topdev *e);
int      nv_fifo_init(const nv_gpu *g);
uint64_t nv_arena_va(uint64_t pa);
int      nv_chan_new(const nv_gpu *g, int chid, int runl, nv_chan **out);
int      nv_chan_push(const nv_gpu *g, nv_chan *c, const uint32_t *w, uint32_t n);
int      nv_chan_push_ref(const nv_gpu *g, nv_chan *c, uint64_t va, uint32_t n);
int      nv_chan_kick(const nv_gpu *g, nv_chan *c);
uint32_t nv_push_sem_release(uint32_t *w, uint64_t va, uint32_t value);
void     nv_fifo_state(const nv_gpu *g, int pbdma, nv_fifo_diag *d);
void     nv_cmd_mmu(int die);

/* ---- copy engine (nv_ce.c) ---- */

#define NV_CE_VRAM 0                /* SET_*_PHYS_MODE targets */
#define NV_CE_HOST 1                /* coherent sysmem */
#define NV_CE_CHUNK 0x02000000u     /* host buffer per step of the dense pass: 32 MB */
typedef struct {
    int      ready;
    nv_chan *chan;
    uint64_t sem, flush_page;
    uint32_t seq;
} nv_ce;
int    nv_ce_reg(uint32_t off);
int    nv_bus_master(const nv_gpu *g);
nv_ce *nv_ce_up(const nv_gpu *g);
int    nv_ce_copy(const nv_gpu *g, nv_ce *ce, uint64_t dst, int dst_t, uint64_t src, int src_t,
                  uint64_t bytes, uint32_t timeout_us);
void   nv_cmd_ce(int die, const char *op, uint32_t mb);

/* ---- GR init and the golden context's contents (nv_grinit.c, tables nv_grinit_tab.c) ---- */

#define NV_GR_TPC_PER_GPC  8
#define NV_GR_PPC          2          /* gk110b ppc_nr */
#define NV_GR_TILES        32         /* screen tiles (and the most TPCs we take) */
#define NV_GR_BUNDLE_SIZE  0x3000u    /* gk110b_grctx bundle_size */
#define NV_GR_PAGEPOOL_SIZE 0x8000u
#define NV_GR_PATCH_MAX    64         /* per-channel MMIO pairs (36 on a 5-GPC die) */
typedef struct {
    int     gpc_nr, rop_nr, tpc_total, tpc_max, ppc_total, sm_nr;
    uint8_t tpc_nr[NV_MAX_GPC], ppc_nr[NV_MAX_GPC], ppc_mask[NV_MAX_GPC];
    uint8_t ppc_tpc_mask[NV_MAX_GPC][NV_GR_PPC], ppc_tpc_nr[NV_MAX_GPC][NV_GR_PPC];
    uint8_t screen_tile_row_offset;
    uint8_t tile[NV_GR_TILES];
    uint8_t sm_gpc[NV_GR_TILES], sm_tpc[NV_GR_TILES];
} nv_grtopo;
enum { NV_GR_MMIO, NV_GR_ICMD, NV_GR_MTHD_A197, NV_GR_MTHD_902D };
enum { NV_GRINIT_MMU, NV_GRINIT_MMIO, NV_GRINIT_IDLE, NV_GRINIT_ZCULL, NV_GRINIT_FBP, NV_GRINIT_EXCEPTIONS,
       NV_GRINIT_DONE };
enum { NV_GRMAIN_LISTS, NV_GRMAIN_IDLE1, NV_GRMAIN_PATCH, NV_GRMAIN_FLOORSWEEP, NV_GRMAIN_IDLE2,
       NV_GRMAIN_ICMD, NV_GRMAIN_MTHD, NV_GRMAIN_IDLE3, NV_GRMAIN_DONE };
int nv_grinit_list(int which, const nv_gr_init **list, uint32_t *n);   /* 0 ok */
int nv_grinit_reg(uint32_t off);
int nv_gr_topo(const nv_gpu *g, nv_grtopo *t);                          /* 0 ok, -1 unreadable */
int nv_gr_wait_idle(const nv_gpu *g);
int nv_gr_pack_mmio(const nv_gpu *g, const nv_gr_init *init, uint32_t n);
int nv_gr_icmd(const nv_gpu *g, const nv_gr_init *init, uint32_t n);
int nv_gr_mthd(const nv_gpu *g, const nv_gr_init *init, uint32_t n, uint32_t klass);

/* ---- GR context and the compute class (nv_gr.c) ---- */

enum { NV_GRCTX_FIFO, NV_GRCTX_TOPO, NV_GRCTX_INIT, NV_GRCTX_CTXCTL, NV_GRCTX_FE, NV_GRCTX_ALLOC,
       NV_GRCTX_SET_CHAN, NV_GRCTX_MAIN, NV_GRCTX_SAVE, NV_GRCTX_CHAN, NV_GRCTX_OK };
#define NV_GRCTX_HEAD 16
typedef struct {
    int      ready, stage, init_step, main_step, bound_class;
    uint32_t size, written, chan_addr, chan_after, npatch;
    uint64_t data, image;         /* VRAM: CB_RESERVED + the golden image */
    uint64_t mmu_wr, mmu_rd;      /* the GPC MMU's fault buffers */
    uint64_t pagepool, bundle, attrib;   /* the global context buffers (gf100_gr_oneinit) */
    uint64_t ctx, mmio;           /* the compute channel's context (a golden copy) and MMIO list */
    nv_chan *chan;                /* the golden context's channel (3) */
    nv_chan *cchan;               /* the compute channel (4) */
    nv_grtopo topo;
    uint32_t head[NV_GRCTX_HEAD];
} nv_grctx;
int       nv_gr_reg(uint32_t off);
nv_grctx *nv_grctx_of(const nv_gpu *g);
int       nv_gr_hw_init(const nv_gpu *g, nv_grctx *r);
int       nv_grctx_main(const nv_gpu *g, nv_grctx *r);
uint32_t  nv_grctx_patch(const nv_gpu *g, const nv_grctx *r, uint32_t pair[][2], uint32_t max);
uint32_t  nv_grctx_attrib_size(const nv_grtopo *t);
int       nv_gr_golden(const nv_gpu *g, nv_grctx *r);
int       nv_gr_compute_i2m(const nv_gpu *g, nv_grctx *r, uint64_t dst, uint32_t value);
int       nv_gr_compute_sem(const nv_gpu *g, nv_grctx *r, uint64_t sem, uint32_t value);
void      nv_cmd_grctx(int die, int compute);

/* ---- kernels: NVKB images (nvkb.h) checked, loaded, launched (nv_kbin.c); the fixture (nv_kernel.c) ---- */

#define NV_QMD_WORDS     64          /* a KEPLER_COMPUTE_B launch descriptor, version 00_06: 256 bytes */
#define NV_CODE_BYTES    0x10000u    /* the code segment (CODE_ADDRESS): every loaded kernel, 256-aligned */
#define NV_KLAUNCH_MAX   16          /* launches in one kick */
#define NV_FIXTURE_WORDS 2048        /* 16 CTAs x 128 threads */
#define NV_TLS_PER_MP    0x20000u    /* 64 warps x a 0x800 call/return stack, Mesa's CRS size, no local memory */
#define NV_TLS_MPS       16          /* room for every MP id of a GK110-class die (15 SMX) */
#define NV_DATA_PA       0x02000000ull   /* the compute heap (nv_shim.c): VRAM after the arena */
#define NV_DATA_VA       0x30000000ull   /* where the channels' VM sees it (up to 4 GB) */
enum { NV_KBIN_OK, NV_KBIN_SHORT, NV_KBIN_MAGIC, NV_KBIN_VERSION, NV_KBIN_SIZE, NV_KBIN_SUM, NV_KBIN_CODE,
       NV_KBIN_SCHED, NV_KBIN_REGS, NV_KBIN_BLOCK, NV_KBIN_SHARED, NV_KBIN_LOCAL, NV_KBIN_CB0, NV_KBIN_PARAMS,
       NV_KBIN_CONST, NV_KBIN_NAME, NV_KBIN_NOMEM, NV_KBIN_BARRIERS };
typedef struct {
    const uint8_t *blob;
    uint32_t bytes, code_off, code_bytes, regs, shared, local, barriers, block[3], nparams, param_off,
             const_off, const_bytes, const_cb0, cb0_bytes;
    const char *name;
} nv_kbin;
typedef struct {
    nv_kbin  kb;
    uint32_t code_at;             /* PROGRAM_OFFSET in the code segment */
    uint32_t gen;                 /* the kernel state it was loaded into (nv_kernel.gen); 0 = not loaded */
    uint64_t cb0;                 /* VRAM */
} nv_kmod;
enum { NV_KERNEL_ALLOC, NV_KERNEL_UPLOAD, NV_KERNEL_LAUNCH, NV_KERNEL_WAIT, NV_KERNEL_CHECK, NV_KERNEL_OK };
typedef struct {
    uint32_t grid[3];
    uint64_t arg[NVKB_MAX_PARAMS];        /* one per parameter, in the image's order (u64: a GPU VA) */
    uint32_t nargs, launches;             /* launches: 1..NV_KLAUNCH_MAX in one kick, one after another */
    uint32_t timeout_us;                  /* 0 = 2 s */
    int      one_word;                    /* releases of one word (payload only): no timestamps */
    int      stage;
    uint32_t sem_seen;
    uint64_t ns;                          /* host PTIMER: the kick to the last launch's release */
    uint64_t ts[NV_KLAUNCH_MAX];          /* each launch's release timestamp, GPU ns (0 = none written) */
} nv_klaunch;
typedef struct {
    int      stage, setup_done;
    uint32_t arena, gen;                  /* nv_arena_gen when made; bumped on every remake */
    uint64_t code, qmd, sem, out, tls;    /* VRAM: code segment, QMDs and releases (16 B each), fixture out */
    uint32_t code_used, seq, sem_seen, words, good, first_bad, bad_val;
    uint64_t ns;                          /* the fixture's last run: kick to release */
    nv_kmod  fixture;
} nv_kernel;
typedef struct {
    uint64_t cb0, sem;
    uint32_t cb0_size, payload, grid[3], block[3], regs, shared, program, four_words, barriers;
} nv_qmd_args;
uint64_t    nv_ptimer_ns(const nv_gpu *g);
int         nv_kbin_parse(const uint8_t *b, uint32_t n, nv_kbin *k);   /* NV_KBIN_* */
const char *nv_kbin_why(int rc);
int         nv_kernel_ready(const nv_gpu *g, nv_kernel *k);             /* its VRAM; 0 ok */
int         nv_kmod_load(const nv_gpu *g, nv_kernel *k, nv_kmod *m, const uint8_t *b, uint32_t n);   /* NV_KBIN_* */
int         nv_kmod_launch(const nv_gpu *g, nv_grctx *r, nv_kernel *k, const nv_kmod *m, nv_klaunch *l);
uint32_t    nv_cp_prologue(nv_grctx *r, nv_kernel *k, uint32_t *w);   /* class + compute setup, once */
nv_kernel  *nv_kernel_of(const nv_gpu *g);
void        nv_kernel_fixture(const uint32_t **words, uint32_t *n);
void        nv_qmd_fill(uint32_t q[NV_QMD_WORDS], const nv_qmd_args *a);
void        nv_qmd_build(uint32_t q[NV_QMD_WORDS], uint64_t cb0, uint32_t cb0_size, uint64_t sem, uint32_t payload,
                         uint32_t ctas, uint32_t threads, uint32_t regs);
int         nv_gr_kernel(const nv_gpu *g, nv_grctx *r, nv_kernel *k);
int         nv_gr_kernel_n(const nv_gpu *g, nv_grctx *r, nv_kernel *k, uint32_t launches, int one_word, nv_klaunch *l);
void        nv_put_launch_times(const nv_klaunch *l);
void        nv_cmd_kernel(int die, uint32_t launches, int one_word);
/* nv_reclock.c: the clocks (K80 Phase 7) */
int  nv_clk_measure(int die, uint32_t *khz, uint32_t *cycles, uint32_t *ns);   /* the SM clock, kernel-timed */
int  nv_reclock_reg(uint32_t off);                        /* nv_wr_allowed */
int  nv_ram_reg(uint32_t off);                            /* nv_wr_allowed (nv_ram.c) */
int  nv_reclock_core(int die, uint8_t pstate, int cstate); /* 0 = set and verified; else on boot clocks */
int  nv_reclock_boot(int die);
int  nv_reclock_best(int die, uint8_t pstate);            /* the highest clock step under the cap, -1 */
int  nv_reclock_tables(int die, const nv_vbios **vb, uint32_t *crystal, int *temp);
void nv_reclock_forget(int die);                        /* as after a reload of the image */
void nv_ram_forget(int die);                             /* its memory half (nv_ram_cmd.c) */
void nv_cmd_ram(int die, const char *verb, uint32_t khz);   /* nv_ram_cmd.c */
void nv_cmd_reclock(int die, int boot);                  /* the fastest P-state, or boot (nv_ram_cmd.c) */
extern int nv_ram_stop_at;                               /* nv_ram.c: bring-up bisect (gpu ram N set KHZ stop K) */
#define NV_MX_MAX_OPS 1024
void nv_cmd_clk_measure(int die);
void nv_cmd_pstate(int die);
void nv_cmd_clk_set(int die, int boot, uint32_t pstate, int cstate);   /* cstate -1 = the best */
int  nv_vbios_load(const nv_gpu *g, uint8_t **buf, nv_rom *rom, nv_vbios *vb);   /* nv_devinit.c */
void        nv_mv_patch(int die, uint32_t k, uint32_t lo, uint32_t hi);
const nv_kbin *nv_shim_kbin(int die, int kernel);        /* a loaded built-in kernel; 0 = none */
void     nv_cmd_fifo(int die, const char *op);

/* ---- printing helpers (nv_cmd.c) ---- */

void nv_put_hex(uint64_t v, int digits);
void nv_put_dec(uint64_t v);
void nv_put_size(uint64_t bytes);
void nv_put_bdf(const nv_pcidev *d);
void nv_put_khz(uint32_t khz);

#pragma GCC visibility pop
