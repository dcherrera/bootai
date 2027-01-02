/*
 * nvk80.h — nvk80: a driver for NVIDIA Tesla K80 (GK210) dies, public entry
 *
 * Self-contained: no code of the program that hosts it. The host provides the
 * hooks in nvk80_platform.h (config space, MMIO, memory, output) and calls
 * nv_cmd() with a command line. Phase 0 (this code) is read-only probing:
 * PCI topology, BARs, chip id, straps, POST state, clocks, VBIOS.
 */

#pragma once

#include <stdint.h>

/* One command, everything after "gpu" ("" = list). 0 = ok, -1 = usage printed.
 *   (none) | pci | host | cfg N | probe [N] | barsize [N] | watch N MS | map N ADDR
 *   clocks [N] | vbios [N] [handle|prom] | vbios N hex OFF LEN | rd N OFF [COUNT] | decode N on */
int nv_cmd(const char *args);

/* Compute on die N (after `gpu gr N ctx`). Timing of one call: */
typedef struct {
    uint64_t upload_ns;    /* host -> VRAM through the copy engine */
    uint64_t kick_ns;      /* the kick to the last launch's release (host PTIMER) */
    uint64_t launch_ns;    /* launch to launch, from the releases' GPU timestamps (0 = one launch) */
    uint64_t bytes;        /* what one launch reads and writes: weights, scales, x, out */
    uint32_t launches;
} nvk80_time;

/* 0 = die N can run kernels now (BAR0, a compute channel); else -1, the reason printed */
int nvk80_ready(int die);

/* Q8 matvec, BootAI's layout: out[rows] = (w int8 [rows * cols], row-major) @ x[cols], each row times
 * scales[row]; the same float operations in the same order as BootAI's CPU matvec_q8 (bit-exact).
 * out is uploaded first, so fill it with a poison to see rows the grid did not write.
 * cols a multiple of 4 up to 3072; launches 1..16 (the same matvec again, for timing); t may be 0.
 * 0 ok, -1 (the reason printed). */
int nvk80_matvec_q8(int die, const int8_t *w, const float *scales, const float *x, float *out,
                    uint32_t rows, uint32_t cols, uint32_t launches, nvk80_time *t);
