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

/* ---- the shim an inference path uses (nv_shim.c): memory, kernels, launch graphs ----
 * Everything belongs to die N's compute state: `gpu gr N ctx` makes a new one, empties the heap and
 * drops kernels and graphs (nvk80_gen changes). Calls print why they fail. */
typedef uint32_t nvk80_ptr;           /* a device address (GPU VA, below 4 GB); 0 = none */
#define NVK80_GRAPHS      4           /* graphs per die */
#define NVK80_GRAPH_NODES 512         /* launches per graph */
#define NVK80_GRAPH_ARGS  16          /* arguments per launch */

uint32_t  nvk80_gen(int die);                                  /* the compute state's number; 0 = none */
nvk80_ptr nvk80_alloc(int die, uint64_t bytes);                /* 4 KB-aligned, mapped; 0 = full */
int       nvk80_heap_reset(int die);                           /* frees every allocation and graph */
uint64_t  nvk80_heap_used(int die);
uint64_t  nvk80_heap_mark(int die);                            /* the heap's top now ... */
void      nvk80_heap_release(int die, uint64_t mark);          /* ... and back to it: what came after is free */
/* bulk copies through the copy engine; an upload's dst starts a 4 KB page (the rest of its last page
 * is overwritten), a download's src may start anywhere */
int       nvk80_upload(int die, nvk80_ptr dst, const void *src, uint64_t bytes);
int       nvk80_download(int die, void *dst, nvk80_ptr src, uint64_t bytes);
/* a few words through BAR0 (PRAMIN): what changes between graph runs */
int       nvk80_poke(int die, nvk80_ptr dst, const uint32_t *w, uint32_t n);
int       nvk80_peek(int die, nvk80_ptr src, uint32_t *w, uint32_t n);
/* a built-in kernel (drivers/nvk80/kernels/NAME.kas), loaded: its id; -1 */
int       nvk80_kernel(int die, const char *name);
/* a graph: launches recorded in order (each after the one before), written to VRAM at the first run,
 * then replayed by one kick per run. args: the kernel's parameters in order (pointers as nvk80_ptr) */
int       nvk80_graph_new(int die, uint32_t max_nodes);        /* graph id; -1 */
int       nvk80_graph_add(int die, int graph, int kernel, const uint32_t grid[3], const uint64_t *args,
                          uint32_t nargs);                     /* node index; -1 */
int       nvk80_graph_run(int die, int graph, uint32_t timeout_us, nvk80_time *t);   /* 0 ok */
uint64_t  nvk80_graph_node_ns(int die, int graph, uint32_t node);   /* last run: node's GPU ns after the one before */
int       nvk80_graph_free(int die, int graph);
/* one launch (a graph of one node, freed after); 0 ok */
int       nvk80_launch(int die, int kernel, const uint32_t grid[3], const uint64_t *args, uint32_t nargs,
                       nvk80_time *t);
