/*
 * nv_pgob.c — power up the graphics engine's power-gated islands ("pgob", power-gate on boot)
 *
 * After devinit the PGRAPH units outside FECS still time out (PRI 0xbadf1002, "client timeout"):
 * on GK110-class dies they are power-gated until the host runs this sequence. nouveau runs it before
 * any GR init (gf100_gr_init_ -> nvkm_pmu_pgob(pmu, false)); this is a port of its
 * drivers/gpu/drm/nouveau/nvkm/subdev/pmu/gk110.c gk110_pmu_pgob. That file's notice:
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

#include "nv_internal.h"

/* The power-switch steps, in order; each is done when bit 31 of its register reads back clear. */
static const uint32_t PGOB_STEP[NV_PGOB_STEPS][2] = {
    { 0x020520, 0xfffffffc }, { 0x020524, 0xfffffffe }, { 0x020524, 0xfffffffc },
    { 0x020524, 0xfffffff8 }, { 0x020524, 0xffffffe0 }, { 0x020530, 0xfffffffe },
    { 0x02052c, 0xfffffffa }, { 0x02052c, 0xfffffff0 }, { 0x02052c, 0xffffffc0 },
    { 0x02052c, 0xffffff00 }, { 0x02052c, 0xfffffc00 }, { 0x02052c, 0xfffcfc00 },
    { 0x02052c, 0xfff0fc00 }, { 0x02052c, 0xff80fc00 }, { 0x020528, 0xfffffffe },
    { 0x020528, 0xfffffffc },
};

int nv_pgob_reg(uint32_t off) {
    return off == NV_PGOB_PMU_78C || off == NV_PGOB_6B4 || (off >= 0x020520 && off <= 0x020530);
}

static int mask32(const nv_gpu *g, uint32_t off, uint32_t mask, uint32_t val) {
    uint32_t v = nv_rd32(g, off);
    if (nv_pri_err(v)) return -1;
    return nv_wr32(g, off, (v & ~mask) | val);
}

/* The PMU's 0x10a78c handshake nouveau does around the switch: bit 1 = hold, bit 0 pulsed. */
static int pulse_78c(const nv_gpu *g, uint32_t hold) {
    int rc = mask32(g, NV_PGOB_PMU_78C, 2, hold);
    rc |= mask32(g, NV_PGOB_PMU_78C, 1, 1);
    rc |= mask32(g, NV_PGOB_PMU_78C, 1, 0);
    return rc;
}

int nv_gr_pgob(const nv_gpu *g, nv_pgob_result *r) {
    for (uint32_t i = 0; i < sizeof(*r); i++) ((uint8_t *)r)[i] = 0;
    r->failed_step = -1;
    if (mask32(g, NV_PMC_ENABLE, NV_PMC_ENABLE_GR, 0) != 0) return -1;   /* PGRAPH held in reset */
    (void)nv_rd32(g, NV_PMC_ENABLE);
    if (mask32(g, NV_PMC_ENABLE, NV_PMC_ENABLE_PGOB, NV_PMC_ENABLE_PGOB) != 0) return -1;
    nv_stall_us(50000);
    if (pulse_78c(g, 2) != 0) return -1;
    if (mask32(g, NV_PGOB_6B4, 0, 0) != 0) return -1;
    for (int i = 0; i < NV_PGOB_STEPS; i++) {
        if (nv_wr32(g, PGOB_STEP[i][0], PGOB_STEP[i][1]) != 0) return -1;
        int rc = nv_poll(g, PGOB_STEP[i][0], 0x80000000u, 0, 2000000u, &r->last[i]);
        if (rc != 0 && r->failed_step < 0) r->failed_step = i;   /* nouveau goes on regardless */
    }
    if (pulse_78c(g, 0) != 0) return -1;
    if (mask32(g, NV_PMC_ENABLE, NV_PMC_ENABLE_PGOB, 0) != 0) return -1;
    if (mask32(g, NV_PMC_ENABLE, NV_PMC_ENABLE_GR, NV_PMC_ENABLE_GR) != 0) return -1;
    r->pmc = nv_rd32(g, NV_PMC_ENABLE);
    return r->failed_step < 0 ? 0 : -2;
}
