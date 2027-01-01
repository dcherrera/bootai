/*
 * test_init.c — host tests for the init-script interpreter (nv_init.c) and VBIOS lookups
 * (nv_vbios.c), over a VBIOS built here (BIT 'i', 'I', 'M' + scripts) and a register file
 *
 *   make test-nvk80
 */

#include "../nv_init.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

/* ---- a register file: reads return the last write, else a preset; some registers count down ---- */

#define NREG 256
static struct {
    uint32_t reg[NREG], val[NREG];
    int n;
    uint32_t reads, writes, delay_us;
    uint32_t wr_reg[NREG], wr_val[NREG];   /* writes in order */
    uint32_t late_reg, late_after, late_val;   /* late_reg reads late_val after late_after reads */
} rf;

static uint32_t *rf_slot(uint32_t reg) {
    for (int i = 0; i < rf.n; i++) if (rf.reg[i] == reg) return &rf.val[i];
    rf.reg[rf.n] = reg;
    rf.val[rf.n] = 0;
    return &rf.val[rf.n++];
}

static void rf_set(uint32_t reg, uint32_t v) { *rf_slot(reg) = v; }

static uint32_t rf_rd(void *c, uint32_t reg) {
    (void)c;
    rf.reads++;
    if (rf.late_reg == reg && rf.late_after && --rf.late_after == 0) rf_set(reg, rf.late_val);
    return *rf_slot(reg);
}

static void rf_wr(void *c, uint32_t reg, uint32_t v) {
    (void)c;
    if (rf.writes < NREG) { rf.wr_reg[rf.writes] = reg; rf.wr_val[rf.writes] = v; }
    rf.writes++;
    rf_set(reg, v);
}

static void rf_delay(void *c, uint32_t us) { (void)c; rf.delay_us += us; }

static uint32_t reg_of(uint32_t reg) { return *rf_slot(reg); }

/* ---- a VBIOS: image 0 of 0x4000 bytes, a 0xe0 image at 0x6000 ---- */

#define IMG0 0x4000u
#define IMGD 0x6000u
static uint8_t rom[0x8000];
static uint32_t sp;   /* where the next script byte goes */

static void w8(uint32_t o, uint32_t v)  { rom[o] = (uint8_t)v; }
static void w16(uint32_t o, uint32_t v) { w8(o, v); w8(o + 1, v >> 8); }
static void w32(uint32_t o, uint32_t v) { w16(o, v); w16(o + 2, v >> 16); }

/* script bytes */
static void b(uint32_t v)   { w8(sp++, v); }
static void h(uint32_t v)   { w16(sp, v); sp += 2; }
static void d(uint32_t v)   { w32(sp, v); sp += 4; }

#define T_I      0x0100u   /* BIT 'I' data: 18 bytes of table pointers */
#define T_SCRIPT 0x0200u   /* script table */
#define T_MACRO  0x0240u
#define T_COND   0x0280u
#define T_XLAT   0x0300u
#define T_M      0x0340u   /* BIT 'M' v2 data */
#define T_M0203  0x0360u

static nv_vbios vb;

static void rom_reset(void) {
    memset(rom, 0, sizeof(rom));
    memset(&rf, 0, sizeof(rf));
    uint32_t bit = 0x40;
    w8(bit, 0xff); w8(bit + 1, 0xb8); w8(bit + 2, 'B'); w8(bit + 3, 'I'); w8(bit + 4, 'T');
    w8(bit + 8, 12);    /* header size */
    w8(bit + 9, 6);     /* entry size */
    w8(bit + 10, 3);    /* entries */
    uint32_t e = bit + 12;
    w8(e, 'i'); w8(e + 1, 1); w16(e + 2, 5); w16(e + 4, 0x00f0);
    w32(0x00f0, 0x80211f00u);   /* version: byte 3 = 0x80 */
    e += 6;
    w8(e, 'I'); w8(e + 1, 1); w16(e + 2, 18); w16(e + 4, T_I);
    e += 6;
    w8(e, 'M'); w8(e + 1, 2); w16(e + 2, 7); w16(e + 4, T_M);
    w16(T_I + 0x00, T_SCRIPT);
    w16(T_I + 0x04, T_MACRO);
    w16(T_I + 0x06, T_COND);
    w16(T_I + 0x10, T_XLAT);
    /* M v2: count 4, xlat ptr 0, M0203 ptr: strap 5 -> group 2 */
    w8(T_M + 0, 4);
    w16(T_M + 3, T_M0203);
    w8(T_M0203 + 0, 0x10); w8(T_M0203 + 1, 6); w8(T_M0203 + 2, 2); w8(T_M0203 + 3, 2);
    w8(T_M0203 + 4, 0x00);   /* type RAMCFG */
    w8(T_M0203 + 6, 0x40); w8(T_M0203 + 7, 1);   /* strap 4 -> group 1 */
    w8(T_M0203 + 8, 0x50); w8(T_M0203 + 9, 2);   /* strap 5 -> group 2 */
    /* condition 0: R[0x1000] & 0xff == 0x5a;  condition 1: R[0x1004] & 1 == 1 */
    w32(T_COND + 0, 0x1000); w32(T_COND + 4, 0xff); w32(T_COND + 8, 0x5a);
    w32(T_COND + 12, 0x1004); w32(T_COND + 16, 1); w32(T_COND + 20, 1);
    /* macro 3: R[0x2000] = 0xabcd */
    w32(T_MACRO + 3 * 8, 0x2000); w32(T_MACRO + 3 * 8 + 4, 0xabcd);
    /* xlat 1: table of bytes at 0x0320 */
    w16(T_XLAT + 2, 0x0320);
    w8(0x0320, 0x11); w8(0x0321, 0x22); w8(0x0322, 0x33);
    sp = 0x1000;
    nv_vbios_set(&vb, rom, sizeof(rom), IMG0, IMGD, bit);
}

/* script table: scripts at the given offsets, then 0 */
static void scripts(int n, const uint16_t *at) {
    for (int i = 0; i < n; i++) w16(T_SCRIPT + 2u * i, at[i]);
    w16(T_SCRIPT + 2u * n, 0);
}

static nv_init in;

static int run(uint16_t at) {
    nv_init_ops ops = { .ctx = 0, .rd32 = rf_rd, .wr32 = rf_wr, .delay_us = rf_delay };
    nv_init_begin(&in, &vb, &ops, 1);
    return nv_init_exec_at(&in, at);
}

/* ---- tests ---- */

static void test_tables(void) {
    rom_reset();
    nv_bit_entry e;
    CHECK(nv_bit_entry_find(&vb, 'I', &e) == 0 && e.offset == T_I && e.length == 18, "BIT 'I' found");
    CHECK(nv_bit_entry_find(&vb, 'Z', &e) != 0, "no BIT 'Z'");
    CHECK(vb.ver_major == 0x80, "version major from BIT 'i'");
    CHECK(nv_init_table_ptr(&vb, 0x06) == T_COND, "condition table pointer");
    uint16_t at[2] = { 0x1000, 0x1100 };
    scripts(2, at);
    CHECK(nv_init_script(&vb, 1) == 0x1100 && nv_init_script(&vb, 2) == 0, "script table ends at 0");
    CHECK(nv_ramcfg_count(&vb) == 4, "ramcfg count from BIT 'M' v2");
    CHECK(nv_ramcfg_index(&vb, 5) == 2 && nv_ramcfg_index(&vb, 4) == 1, "M0203 strap -> group");
    CHECK(nv_ramcfg_index(&vb, 7) == 7, "no M0203 entry, no xlat: the strap itself");
    w8(IMGD + 0x10, 0x77);
    CHECK(nv_vb_rd08(&vb, IMG0 + 0x10) == 0x77, "an address past image 0 reads the 0xe0 image");
    CHECK(nv_vb_rd32(&vb, sizeof(rom) - 2) == 0, "out of range reads 0");
}

static void test_zm_reg(void) {
    rom_reset();
    b(0x7a); d(0x1234); d(0xdeadbeef);       /* ZM_REG */
    b(0x7a); d(0x000200); d(0x2020);         /* PMC_ENABLE: nouveau keeps bit 0 */
    b(0x77); d(0x1238); h(0x5566);           /* ZM_REG16 */
    b(0x58); d(0x3000); b(2); d(1); d(2);    /* ZM_REG_SEQUENCE */
    b(0x91); d(0x3100); b(2); d(7); d(8);    /* ZM_REG_GROUP: same register twice */
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK, "runs");
    CHECK(reg_of(0x1234) == 0xdeadbeef && reg_of(0x1238) == 0x5566, "ZM_REG, ZM_REG16");
    CHECK(reg_of(0x200) == 0x2021, "PMC_ENABLE bit 0 forced on");
    CHECK(reg_of(0x3000) == 1 && reg_of(0x3004) == 2, "ZM_REG_SEQUENCE steps by 4");
    CHECK(reg_of(0x3100) == 8 && rf.writes == 7, "ZM_REG_GROUP writes one register count times");
    CHECK(in.op_count[0x7a] == 2 && in.steps == 6, "opcodes counted");
}

static void test_mask_ops(void) {
    rom_reset();
    rf_set(0x10, 0xffff0000); rf_set(0x14, 0x0000ffff); rf_set(0x18, 0x12345678); rf_set(0x1c, 0x0f);
    rf_set(0x24, 0x000000fe);
    b(0x6e); d(0x10); d(0x00ffffff); d(0x00000042);   /* NV_REG: &= mask |= data */
    b(0x47); d(0x14); d(0x000000ff);                   /* ANDN_REG */
    b(0x48); d(0x1c); d(0xf0);                          /* OR_REG */
    b(0x90); d(0x18); d(0x20);                          /* COPY_ZM_REG 0x18 -> 0x20 */
    b(0x97); d(0x24); d(0xffffff00); d(0x3);            /* ZM_MASK_ADD: low byte += 3 */
    b(0x5f); d(0x18); b(8); d(0xff); d(0x01); d(0x28); d(0xffffff00);   /* COPY_NV_REG: (0x18 >> 8) & 0xff ^ 1 */
    b(0x6f); b(3);                                       /* MACRO 3 */
    b(0x96); d(0x18); b(0); b(0x3); b(1); d(0x2c); d(0xffffff00); b(4);  /* XLAT: X1[0x18 & 3] << 4 */
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK, "runs");
    CHECK(reg_of(0x10) == 0x00ff0042, "NV_REG keeps the mask bits, then ORs");
    CHECK(reg_of(0x14) == 0x0000ff00, "ANDN_REG");
    CHECK(reg_of(0x1c) == 0xff, "OR_REG");
    CHECK(reg_of(0x20) == 0x12345678, "COPY_ZM_REG");
    CHECK(reg_of(0x24) == 0x00000001, "ZM_MASK_ADD wraps in the unmasked bits only");
    CHECK(reg_of(0x28) == 0x57, "COPY_NV_REG shift, mask, xor");
    CHECK(reg_of(0x2000) == 0xabcd, "MACRO writes the macro table's pair");
    CHECK(reg_of(0x2c) == 0x00000110, "XLAT looks up the byte and shifts it");
}

static void test_conditions(void) {
    rom_reset();
    rf_set(0x1000, 0x5a);
    b(0x75); b(0);                        /* CONDITION 0: true */
    b(0x7a); d(0x40); d(1);
    b(0x75); b(1);                        /* CONDITION 1: false */
    b(0x7a); d(0x44); d(1);               /* skipped */
    b(0x38);                              /* NOT: now on */
    b(0x7a); d(0x48); d(1);
    b(0x38);                              /* NOT: off again */
    b(0x7a); d(0x4c); d(1);               /* skipped */
    b(0x72);                              /* RESUME */
    b(0x73); d(0xf); d(0x5);              /* STRAP_CONDITION (R[0x101000] & 0xf) == 5: false */
    b(0x7a); d(0x50); d(1);               /* skipped */
    b(0x72);
    b(0x6d); b(0x3); b(0x0);              /* RAM_CONDITION (R[0x100000] & 3) == 0: true */
    b(0x7a); d(0x54); d(1);
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK, "runs");
    CHECK(reg_of(0x40) == 1 && reg_of(0x44) == 0, "a false condition skips until RESUME");
    CHECK(reg_of(0x48) == 1 && reg_of(0x4c) == 0, "NOT inverts");
    CHECK(reg_of(0x50) == 0 && reg_of(0x54) == 1, "STRAP and RAM conditions");
    CHECK(in.cond_false == 2, "false conditions counted");
}

static void test_condition_time(void) {
    rom_reset();
    rf.late_reg = 0x1004; rf.late_after = 5; rf.late_val = 1;
    b(0x56); b(1); b(2);                  /* CONDITION_TIME 1, retry 2: up to 100 x 20 ms */
    b(0x7a); d(0x60); d(1);
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK && reg_of(0x60) == 1, "the wait ends when the register turns true");
    CHECK(rf.delay_us == 4 * 20000u, "20 ms between polls");
    rom_reset();
    b(0x56); b(1); b(9);                  /* never true */
    b(0x7a); d(0x60); d(1);
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK && reg_of(0x60) == 0, "a timed-out wait turns execution off");
    CHECK(rf.delay_us == 100u * 20000u, "at most 100 polls (2 s)");
    rom_reset();
    b(0x74); h(50); b(0x74); h(1500); b(0x57); h(7); b(0x71);   /* TIME 50 us, TIME 1500 us, LTIME 7 ms */
    CHECK(run(0x1000) == NV_INIT_OK && rf.delay_us == 50u + 2000u + 7000u, "TIME rounds up to ms past 1000 us");
}

static void test_flow(void) {
    rom_reset();
    uint16_t at[2] = { 0x1000, 0x1200 };
    scripts(2, at);
    b(0x33); b(3);                        /* REPEAT 3 */
    b(0x97); d(0x70); d(0); d(1);         /* R[0x70] += 1 */
    b(0x36);                              /* END_REPEAT */
    b(0x5b); h(0x1100);                   /* SUB_DIRECT */
    b(0x6b); b(1);                        /* SUB 1 (script 1) */
    b(0x5c); h(0x1300);                   /* JUMP */
    b(0x7a); d(0x7c); d(1);               /* skipped by the jump */
    sp = 0x1100; b(0x7a); d(0x74); d(1); b(0x71);
    sp = 0x1200; b(0x7a); d(0x78); d(1); b(0x71);
    sp = 0x1300; b(0x7a); d(0x80); d(1); b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK, "runs");
    CHECK(reg_of(0x70) == 3, "REPEAT runs the body count times");
    CHECK(reg_of(0x74) == 1 && reg_of(0x78) == 1, "SUB_DIRECT and SUB return");
    CHECK(reg_of(0x80) == 1 && reg_of(0x7c) == 0, "JUMP");
}

static void test_ram_restrict(void) {
    rom_reset();
    rf_set(0x101000, 5u << 2);            /* strap 5 -> group 2 */
    b(0x8f); d(0x500); b(0x10); b(2);     /* RAM_RESTRICT_ZM_REG_GROUP: 2 registers, 0x10 apart */
    d(0xa0); d(0xa1); d(0xa2); d(0xa3);
    d(0xb0); d(0xb1); d(0xb2); d(0xb3);
    b(0x7a); d(0x600); d(1);              /* after: the length was right */
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK, "runs");
    CHECK(reg_of(0x500) == 0xa2 && reg_of(0x510) == 0xb2, "the strap's group picks the value");
    CHECK(reg_of(0x600) == 1, "parsed past the group");
}

static void test_reset_op(void) {
    rom_reset();
    rf_set(0x184c, 0xabc);
    rf_set(0x1850, 0x3);
    b(0x75); b(1);                         /* false: RESET still runs (forced) */
    b(0x65); d(0x700); d(1); d(2);
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK, "runs");
    CHECK(reg_of(0x700) == 2 && reg_of(0x184c) == 0xabc && reg_of(0x1850) == 2, "RESET: forced, 0x184c restored");
    CHECK(rf.wr_reg[1] == 0x700 && rf.wr_val[1] == 1 && rf.delay_us == 10, "data1, 10 us, data2");
}

static void test_unsupported(void) {
    rom_reset();
    b(0x4d); b(0x80); b(0x40); b(2); b(0x10); b(1); b(0x11); b(2);   /* ZM_I2C_BYTE, 2 pairs */
    b(0x53); b(0x3f); b(0x00);                                       /* ZM_CR */
    b(0x8e);                                                          /* GPIO */
    b(0xa9); b(2); b(4); b(5);                                        /* GPIO_NE */
    b(0x7a); d(0x800); d(1);
    b(0x71);
    CHECK(run(0x1000) == NV_INIT_OK && reg_of(0x800) == 1, "parsed past every unsupported opcode");
    CHECK(in.unsupported == 4 && in.nunsup == 4 && in.unsup_at[0] == 0x1000, "counted with where they are");
    CHECK(rf.writes == 1, "nothing written for them");
}

static void test_errors(void) {
    rom_reset();
    b(0x7a); d(0x900); d(1);
    b(0x01);                              /* no such opcode */
    CHECK(run(0x1000) == NV_INIT_EUNKNOWN && in.err_at == 0x1009, "unknown opcode: stop, say where");
    rom_reset();
    b(0x5c); h(0x1000);                   /* JUMP to itself */
    CHECK(run(0x1000) == NV_INIT_ESTEPS && in.steps > NV_INIT_MAX_STEPS, "a loop stops at the step limit");
    rom_reset();
    b(0x5b); h(0x1000);                   /* SUB_DIRECT to itself */
    CHECK(run(0x1000) == NV_INIT_ENEST, "nesting is bounded");
}

static void test_parse_only(void) {
    rom_reset();
    b(0x7a); d(0x900); d(1);
    b(0x75); b(0);
    b(0x5b); h(0x1100);                   /* not followed when parsing */
    b(0x56); b(1); b(9);
    b(0x71);
    nv_init_ops ops = { .ctx = 0, .rd32 = rf_rd, .wr32 = rf_wr, .delay_us = rf_delay };
    nv_init_begin(&in, &vb, &ops, 0);
    CHECK(nv_init_exec_at(&in, 0x1000) == NV_INIT_OK, "parses");
    CHECK(rf.reads == 0 && rf.writes == 0 && rf.delay_us == 0, "parsing touches nothing");
    CHECK(in.steps == 5, "every opcode walked");
}

static void test_post(void) {
    rom_reset();
    uint16_t at[2] = { 0x1000, 0x1100 };
    scripts(2, at);
    w16(T_I + 14, 0x1200);                /* the unknown script runs last */
    sp = 0x1000; b(0x7a); d(0xa00); d(1); b(0x71);
    sp = 0x1100; b(0x75); b(1); b(0x7a); d(0xa04); d(2); b(0x71);   /* ends with execution off */
    sp = 0x1200; b(0x7a); d(0xa08); d(3); b(0x71);                  /* runs: each script starts fresh */
    nv_init_ops ops = { .ctx = 0, .rd32 = rf_rd, .wr32 = rf_wr };
    nv_init_begin(&in, &vb, &ops, 1);
    CHECK(nv_init_post(&in) == NV_INIT_OK, "post runs");
    CHECK(rf.writes == 2 && rf.wr_reg[0] == 0xa00 && rf.wr_reg[1] == 0xa08, "scripts in order, then the unknown one");
}

int main(void) {
    test_tables();
    test_zm_reg();
    test_mask_ops();
    test_conditions();
    test_condition_time();
    test_flow();
    test_ram_restrict();
    test_reset_op();
    test_unsupported();
    test_errors();
    test_parse_only();
    test_post();
    printf("test_nvk80_init: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
