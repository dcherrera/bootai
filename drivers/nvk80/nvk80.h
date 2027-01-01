/*
 * nvk80.h — nvk80: a driver for NVIDIA Tesla K80 (GK210) dies, public entry
 *
 * Self-contained: no code of the program that hosts it. The host provides the
 * hooks in nvk80_platform.h (config space, MMIO, memory, output) and calls
 * nv_cmd() with a command line. Phase 0 (this code) is read-only probing:
 * PCI topology, BARs, chip id, straps, POST state, clocks, VBIOS.
 */

#pragma once

/* One command, everything after "gpu" ("" = list). 0 = ok, -1 = usage printed.
 *   (none) | pci | host | cfg N | probe [N] | barsize [N] | watch N MS | map N ADDR
 *   clocks [N] | vbios [N] [handle|prom] | vbios N hex OFF LEN | rd N OFF [COUNT] | decode N on */
int nv_cmd(const char *args);
