/*
 * nv_ring.c — the PRI ring: the bus the host's register accesses take to the GPCs and FBPs.
 * An un-POSTed die has it stopped, so every GPC register is a PRI error (0xbadf3000).
 *
 * The start sequence is the one the K80's own VBIOS devinit script runs (read from the die's
 * VBIOS: INIT_ZM_REG writes, then INIT_CONDITION_TIME on condition 0x0b = 0x12004c & 0x3f == 0,
 * which waits up to 2 s). Phase 2's init-script interpreter will run it from the VBIOS instead.
 */

#include "nv_internal.h"

void nv_ring_read(const nv_gpu *g, nv_ringinfo *ri) {
    ri->command = nv_rd32(g, NV_RING_COMMAND);
    ri->start   = nv_rd32(g, NV_RING_START_RESULTS);
    ri->intr    = nv_rd32(g, NV_RING_INTR_STATUS0);
    ri->fbps    = nv_rd32(g, NV_RING_ENUM_FBP);
    ri->gpcs    = nv_rd32(g, NV_RING_ENUM_GPC);
    ri->decode  = nv_rd32(g, NV_RING_SYS_DECODE);
}

int nv_ring_start(const nv_gpu *g) {
    int rc = nv_wr32(g, NV_RING_SYS_DECODE, 1);
    rc |= nv_wr32(g, NV_RING_0x120060, 0);
    rc |= nv_wr32(g, NV_RING_COMMAND, 3);
    if (rc) return -1;
    if (nv_poll(g, NV_RING_COMMAND, 0x3Fu, 0, 2000000u, 0) != 0) return -2;
    rc = nv_wr32(g, NV_RING_COMMAND_DATA, 0x503B4B49u);
    rc |= nv_wr32(g, NV_RING_COMMAND, 1);
    rc |= nv_wr32(g, NV_RING_SYS_DECODE, 2);
    return rc ? -1 : 0;
}
