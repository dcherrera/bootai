/*
 * fake_clk.h — die 0's clock tree, VID GPIO lines, fuses and temperature sensor for the reclock tests
 * (nv_clk.c, nv_reclock.c). Registers start at a K80 test board's boot values (after devinit); a PLL reports
 * lock once enabled, a driven GPIO line senses what it drives, and the SM clock the fake SM's clock
 * registers count at (fake_sm_hook.sm_khz) is decoded from the registers here, independently of
 * nv_clk.c's read path: gpc / 2.
 */

#pragma once

#include <stdint.h>

typedef struct {
    int      on;
    int      nolock;          /* PLLs never lock */
    int      sm_half;         /* the SMs run at half what the registers give */
    int      vid_stuck;       /* the VID lines sense the boot level whatever is driven */
    int      coef_bad;        /* a PLL coefficient reads back with P forced to 1 */
    int      mem_nolock;      /* the memory PLLs never lock (0x137390) */
    int      train_stuck;     /* partition 0's link training never finishes (0x110974) */
    int      no_pause;        /* the PMU output ignores the host (the FB never pauses) */
    int      mem_coef_drop;   /* writes to the mempll coefficient (0x132004) are lost */
    int      vram_forget;     /* enabling the mempll changes a VRAM word (retention lost) */
    uint32_t pmu_out;         /* 0x10a7c0: SET/CLR from the host */
    uint32_t pauses;          /* FB pause raised */
    uint32_t touched_1620;    /* writes to 0x1620 or 0x26f0 (they cut BAR0 on the die) */
    uint32_t speedo, temp;
    uint32_t gpio_writes, pll_coef_writes;   /* counts */
    uint32_t first_gpio_write, first_coef_write, last_gpio_write;   /* order stamps (1-based, 0 = none) */
    uint32_t writes;          /* writes to the clock tree and lines */
} fake_clk_t;

extern fake_clk_t fake_clk;

void     fake_clk_init(void);               /* fake.clk on, boot registers, SM clock 324 MHz */
int      fake_clk_rd(uint32_t off, uint32_t *v);
void     fake_clk_wrote(uint32_t off, uint32_t v);
uint32_t fake_clk_sm_khz(void);             /* what the registers give the SMs now */
int      fake_clk_vid(void);                /* the VID the regulator sees */
