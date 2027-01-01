/*
 * nv_init.h — the VBIOS devinit scripts: table lookup (nv_vbios.c) and the interpreter (nv_init.c)
 *
 * Pure: no platform calls. Registers, delays and output go through nv_init_ops, set at run time
 * (not from a static table: hosts that apply no relocations can't hold function pointers in data).
 * The driver runs it on a die (nv_devinit.c); tools/nvinit.c runs it over a VBIOS file on the host.
 */

#pragma once

#include <stdint.h>

#pragma GCC visibility push(hidden)

/* The VBIOS as the init scripts address it: 16-bit pointers into image 0; a pointer past image 0
 * lands in the 0xe0 image (nouveau bios/base.c, nvbios_addr). */
typedef struct {
    const uint8_t *data;
    uint32_t size;
    uint32_t image0_size;
    uint32_t imaged_addr;    /* base of the 0xe0 image, 0 = none */
    uint32_t bit_off;        /* 'BIT' signature, 0 = none */
    uint8_t  ver_major;      /* BIT 'i' version byte 3 (0x80 on the K80) */
} nv_vbios;

typedef struct {
    uint8_t  id, version;
    uint16_t length, offset;
} nv_bit_entry;

/* Fill vb from a ROM already split into images: image 0's size, the 0xe0 image's base, BIT. */
void     nv_vbios_set(nv_vbios *vb, const uint8_t *data, uint32_t size, uint32_t image0_size,
                      uint32_t imaged_addr, uint32_t bit_off);
uint8_t  nv_vb_rd08(const nv_vbios *vb, uint32_t addr);
uint16_t nv_vb_rd16(const nv_vbios *vb, uint32_t addr);
uint32_t nv_vb_rd32(const nv_vbios *vb, uint32_t addr);
int      nv_bit_entry_find(const nv_vbios *vb, uint8_t id, nv_bit_entry *e);   /* 0 = found */
uint16_t nv_init_table(const nv_vbios *vb, uint16_t *len);       /* BIT 'I' data */
uint16_t nv_init_table_ptr(const nv_vbios *vb, uint16_t off);    /* a pointer in it, 0 = none */
uint16_t nv_init_script(const nv_vbios *vb, int index);         /* script index, 0 = past the end */
uint16_t nv_init_unknown_script(const nv_vbios *vb);             /* the "run after" script */
uint8_t  nv_ramcfg_count(const nv_vbios *vb);
/* RAM config index for strap (PSTRAPS [5:2]): the M0203 entry's group, else the xlat byte */
uint8_t  nv_ramcfg_index(const nv_vbios *vb, uint8_t strap);

/* What the interpreter does to the hardware. rd32/wr32 are required; the rest may be 0 (then the
 * operation counts as unsupported and does nothing, like nouveau with no bus of that kind). */
typedef struct {
    void     *ctx;
    uint32_t (*rd32)(void *ctx, uint32_t reg);
    void     (*wr32)(void *ctx, uint32_t reg, uint32_t val);
    void     (*delay_us)(void *ctx, uint32_t us);
    void     (*trace)(void *ctx, const char *line);   /* one line per opcode when tracing */
} nv_init_ops;

#define NV_INIT_MAX_STEPS 200000u   /* opcodes per run: a script loop can't run forever */
#define NV_INIT_MAX_NEST  16

enum {
    NV_INIT_OK = 0,
    NV_INIT_EUNKNOWN = -1,   /* an opcode nouveau doesn't know: stop, where = its offset */
    NV_INIT_ESTEPS = -2,     /* NV_INIT_MAX_STEPS reached */
    NV_INIT_ENEST = -3,      /* sub-scripts nested deeper than NV_INIT_MAX_NEST */
    NV_INIT_ETABLE = -4,     /* no BIT 'I' table */
};

typedef struct {
    const nv_vbios *vb;
    nv_init_ops ops;
    uint32_t offset;         /* current opcode; 0 = script done */
    uint32_t op_at;          /* where the opcode being run starts */
    uint32_t repeat, repend;
    uint8_t  execute;        /* nouveau's bits: 1 run, 2 condition false, 4 forced */
    int      nested;
    uint32_t ramcfg;         /* bit 31 = cached (nouveau init_ram_restrict) */
    int      trace;
    int      err;            /* first error, NV_INIT_* */
    uint32_t err_at;
    /* counts */
    uint32_t steps, reads, writes, delay_us, unsupported, pll_unimpl, cond_false;
    uint32_t op_count[256];
    uint32_t last_unsupported_at;
    uint16_t unsup_at[16];   /* the first executed unsupported opcodes */
    int      nunsup;
} nv_init;

/* ops.rd32/wr32 must be set. execute = 1 runs, 0 only parses (nothing read or written). */
void nv_init_begin(nv_init *in, const nv_vbios *vb, const nv_init_ops *ops, int execute);
int  nv_init_exec_at(nv_init *in, uint16_t offset);   /* one script; NV_INIT_* */
/* nouveau nvbios_post: every script in the table, then the unknown script; NV_INIT_* */
int  nv_init_post(nv_init *in);
const char *nv_init_opname(uint8_t op);   /* "ZM_REG" etc., "?" if unknown */

#pragma GCC visibility pop
