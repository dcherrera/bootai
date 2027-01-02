/*
 * fake_clk.c — die 0's clock tree, VID lines, fuses and temperature (see fake_clk.h)
 */

#include "fake_clk.h"
#include "fake_nv.h"
#include "fake_sm.h"

fake_clk_t fake_clk;
static uint32_t g_applied[5];   /* each line's drive bits as of the last 0xd604 trigger */

#define BOOT_VID 22    /* lines 0..4 sense 0,1,1,0,1 on the test board */

/* the test board's die 0 after devinit (gpu rd 0 0x137000.. / 0xd610..) */
static const uint32_t g_boot[][2] = {
    { 0x00e800, 0x01030005 }, { 0x00e804, 0x05063c01 }, { 0x00e820, 0x01030005 }, { 0x00e824, 0x05063c01 },
    { 0x137000, 0x00010000 }, { 0x137004, 0x00013701 }, { 0x137020, 0x00010000 }, { 0x137024, 0x00013701 },
    { 0x137040, 0x00010000 }, { 0x137044, 0x00013701 }, { 0x1370e0, 0x00010000 }, { 0x1370e4, 0x00014a01 },
    { 0x137120, 3 }, { 0x137124, 3 }, { 0x137128, 3 }, { 0x13713c, 3 },
    { 0x137140, 0x81100606 }, { 0x137144, 0x81100202 }, { 0x137148, 0x81100202 }, { 0x13715c, 0x81100202 },
    { 0x137160, 3 }, { 0x137164, 3 }, { 0x137168, 3 }, { 0x13717c, 0x20000003 }, { 0x137180, 3 },
    { 0x137190, 0x20000003 }, { 0x137198, 3 },
    { 0x1371d0, 0x81100303 }, { 0x1371d4, 0x81100303 }, { 0x1371d8, 0x81100303 }, { 0x1371ec, 0x81100000 },
    { 0x137250, 0x81100000 }, { 0x137254, 0x81100000 }, { 0x137258, 0x81100000 }, { 0x13726c, 0x81100303 },
    { 0x137270, 0x81100303 }, { 0x13727c, 0x81101c1c }, { 0x137280, 0x81100808 }, { 0x137288, 0x81100606 },
    { 0x00d610, 0x00000000 }, { 0x00d614, 0x00004001 }, { 0x00d618, 0x00004002 }, { 0x00d61c, 0x00000003 },
    { 0x00d620, 0x00004004 },
    { 0x122634, 0x41 }, { 0x021000, 0xc0040000 }, { 0x101000, 0xc0423492 },   /* PSTRAPS: 27 MHz crystal */
};

static int is_pll(uint32_t off) {
    return off == 0x137000 || off == 0x137020 || off == 0x137040 || off == 0x1370e0;
}

void fake_clk_init(void) {
    fake_clk = (fake_clk_t){ .on = 1, .speedo = 2000, .temp = 40 };
    for (int l = 0; l < 5; l++) g_applied[l] = 0;
    fake.clk = 1;
    for (unsigned i = 0; i < sizeof g_boot / sizeof g_boot[0]; i++) fake_set_reg(0, g_boot[i][0], g_boot[i][1]);
    fake_sm_hook.sm_khz = fake_clk_sm_khz();
}

static uint32_t reg(uint32_t off) { return fake_get_reg(0, off); }

static uint32_t vco(void) {   /* 0xe800: crystal * N / M */
    uint32_t c = reg(0x00e804);
    if (!(reg(0x00e800) & 1) || !(c & 0xff)) return 0;
    return 27000u * ((c >> 8) & 0xff) / (c & 0xff);
}

static uint32_t divided(uint32_t src, uint32_t ctl) {   /* a divider off the vco */
    if ((reg(src) & 3) != 3) return 27000;
    uint32_t c = reg(ctl);
    return c & 0x80000000u ? vco() * 2 / ((c & 0x3f) + 2) : vco();
}

uint32_t fake_clk_sm_khz(void) {
    uint32_t gpc;
    if (reg(0x137100) & 1) {   /* the GPC PLL, fed by its refclk divider */
        uint32_t ctrl = reg(0x137000), coef = reg(0x137004);
        uint32_t N = (coef >> 8) & 0xff, M = coef & 0xff, P = (coef >> 16) & 0x3f;
        if (!(ctrl & 1) || fake_clk.nolock || !M || !P) return 0;
        gpc = divided(0x137120, 0x137140) * N / M / P;
        uint32_t f = reg(0x137250);
        if (f & 0x80000000u) gpc = gpc * 2 / (((f >> 8) & 0x3f) + 2);
    } else {
        gpc = divided(0x137160, 0x1371d0);
        uint32_t f = reg(0x137250);
        if (f & 0x80000000u) gpc = gpc * 2 / ((f & 0x3f) + 2);
    }
    gpc /= 2;   /* GK210: the SMs run at half the gpc domain */
    return fake_clk.sm_half ? gpc / 2 : gpc;
}

static int sense(int line) {
    uint32_t v = g_applied[line];
    if ((v & 0x2000u) && !fake_clk.vid_stuck) return (v >> 12) & 1;
    return (BOOT_VID >> line) & 1;   /* undriven: the board's pull-ups give the boot VID */
}

int fake_clk_vid(void) {
    int vid = 0;
    for (int l = 0; l < 5; l++) vid |= sense(l) << l;
    return vid;
}

int fake_clk_rd(uint32_t off, uint32_t *v) {
    if (fake_clk.coef_bad && is_pll(off - 4)) {
        *v = (reg(off) & ~0x003f0000u) | 0x00010000u;
        return 1;
    }
    if (is_pll(off)) {
        uint32_t c = reg(off);
        *v = (c & 1) && !fake_clk.nolock ? c | 0x00020000u : c & ~0x00020000u;
        return 1;
    }
    if (off == 0x132004 && fake_clk.mem_coef_drop) {   /* the mempll coefficient as it was */
        *v = 0x00010801u;
        return 1;
    }
    if (off >= 0x00d610 && off < 0x00d624) {
        int line = (int)(off - 0x00d610) / 4;
        *v = (reg(off) & ~0x4000u) | ((uint32_t)sense(line) << 14);
        return 1;
    }
    if (off == 0x021100 + 0x3a8) {   /* speedo: only with the fuses enabled and 0x122634 = 0 */
        *v = (reg(0x022400) & 0x800) && (reg(0x021000) & 1) && reg(0x122634) == 0 ? fake_clk.speedo : 1;
        return 1;
    }
    if (off == 0x021100 + 0x1a8) {   /* the temperature sensor is calibrated */
        *v = (reg(0x022400) & 0x800) && (reg(0x021000) & 1) ? 1 : 0;
        return 1;
    }
    if (off == 0x020400) {
        *v = fake_clk.temp;
        return 1;
    }
    if (off == 0x137390) {   /* refpll (bit 17) and mempll (bit 1) lock */
        *v = fake_clk.mem_nolock ? 0 : ((reg(0x132020) & 1) ? 0x20000u : 0) | ((reg(0x132000) & 1) ? 0x2u : 0);
        return 1;
    }
    if (off >= 0x110974 && off < 0x120000 && (off & 0xfff) == 0x974) {
        *v = fake_clk.train_stuck && off == 0x110974 ? 0x3 : 0;
        return 1;
    }
    if (off == 0x10a7c0) {
        *v = fake_clk.pmu_out;
        return 1;
    }
    return 0;
}

void fake_clk_wrote(uint32_t off, uint32_t v) {
    if (off == 0x001620 || off == 0x0026f0) fake_clk.touched_1620++;
    if (off == 0x132000 && (v & 1) && fake_clk.vram_forget) fake_vram_wr(0x3c040, 0xdeadbeefu);   /* gpu ram's sample 1 */
    if (off == 0x10a7e0 && !fake_clk.no_pause && (v & 4)) {
        fake_clk.pmu_out |= 4;
        fake_clk.pauses++;
    }
    if (off == 0x10a7e4 && (v & 4)) fake_clk.pmu_out &= ~4u;
    if (!((off >= 0x137000 && off < 0x137400) || (off >= 0x00d604 && off < 0x00d690))) return;
    fake_clk.writes++;
    if (off == 0x00d604 && (v & 1))   /* the trigger: drives take effect (nouveau writes it after each) */
        for (int l = 0; l < 5; l++) g_applied[l] = reg(0x00d610 + 4u * (uint32_t)l) & 0x3000u;
    if (off >= 0x00d604 && off < 0x00d690) {
        fake_clk.gpio_writes++;
        if (!fake_clk.first_gpio_write) fake_clk.first_gpio_write = fake_clk.writes;
        fake_clk.last_gpio_write = fake_clk.writes;
    }
    if (is_pll(off - 4)) {
        fake_clk.pll_coef_writes++;
        if (!fake_clk.first_coef_write) fake_clk.first_coef_write = fake_clk.writes;
    }
    fake_sm_hook.sm_khz = fake_clk_sm_khz();
}
