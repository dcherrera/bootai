/*
 * nv_ramcfg.h — the VBIOS's memory tables a GDDR5 reclock reads (nv_ramcfg.c): the rammap (clock
 * ranges) with its per-strap ramcfg, the timing sets, the link-training tables (BIT 'M' M0205 and
 * M0209), the rammap's init scripts. Pure: no platform calls.
 *
 * Field names are nouveau's (nvbios_ramcfg: <table>_<version>_<byte>_<mask>), so the reclock reads
 * like ramgk104.c. Only the versions a GK210 VBIOS has: rammap/ramcfg v0x11, timing v0x20.
 */

#pragma once

#include <stdint.h>
#include "nv_init.h"

#pragma GCC visibility push(hidden)

typedef struct {
    /* rammap v0x11 (the entry for a clock range) */
    uint8_t  rammap_ver, rammap_hdr;
    uint16_t rammap_min, rammap_max;   /* MHz */
    uint8_t  rammap_11_08_01, rammap_11_08_0c, rammap_11_08_10;
    uint16_t rammap_11_09_01ff, rammap_11_0a_03fe;
    uint8_t  rammap_11_0a_0400, rammap_11_0a_0800, rammap_11_0b_01f0, rammap_11_0b_0200, rammap_11_0b_0400,
             rammap_11_0b_0800, rammap_11_0d, rammap_11_0e, rammap_11_0f, rammap_11_11_0c;
    /* ramcfg v0x11 (that range for this board's memory strap) */
    uint8_t  ramcfg_ver, ramcfg_hdr, ramcfg_timing;
    uint8_t  ramcfg_11_01_01, ramcfg_11_01_02, ramcfg_11_01_04, ramcfg_11_01_08, ramcfg_11_01_10, ramcfg_DLLoff,
             ramcfg_11_01_40, ramcfg_11_01_80;
    uint8_t  ramcfg_11_02_03, ramcfg_11_02_04, ramcfg_11_02_08, ramcfg_11_02_10, ramcfg_11_02_40, ramcfg_11_02_80;
    uint8_t  ramcfg_11_03_0f, ramcfg_11_03_30, ramcfg_11_03_c0, ramcfg_11_03_f0;
    uint8_t  ramcfg_11_04, ramcfg_11_06;
    uint8_t  ramcfg_11_07_02, ramcfg_11_07_04, ramcfg_11_07_08, ramcfg_11_07_10, ramcfg_11_07_40, ramcfg_11_07_80;
    uint8_t  ramcfg_11_08_01, ramcfg_11_08_02, ramcfg_11_08_04, ramcfg_11_08_08, ramcfg_11_08_10, ramcfg_11_08_20;
    uint8_t  ramcfg_11_09;
    /* timing v0x20 */
    uint8_t  timing_ver, timing_hdr;
    uint32_t timing[11];
    uint8_t  timing_20_2e_03, timing_20_2e_30, timing_20_2e_c0, timing_20_2f_03;
    uint8_t  timing_20_2c_003f, timing_20_2c_1fc0, timing_20_30_07, timing_20_30_f8;
    uint8_t  timing_20_31_0007, timing_20_31_0078, timing_20_31_0780, timing_20_31_0800, timing_20_31_7000,
             timing_20_31_8000;
} nv_ramcfg;

/* Entry i of the rammap, its ramcfg for strap index ramcfg, and its timing set, into *c (zeroed first).
 * 0 ok; -1 no entry i; -2 a table in a version or size nouveau's gk104 path refuses. */
int nv_ramcfg_read(const nv_vbios *vb, int i, uint8_t ramcfg, nv_ramcfg *c);

/* The rammap's init scripts (nouveau gk104_ram_init): their count and the i-th address; 0 = none. */
int      nv_rammap_scripts(const nv_vbios *vb, uint32_t *first);
uint32_t nv_rammap_script(const nv_vbios *vb, uint32_t first, int i);

/* Link-training data (gk104_ram_train_type + M0205/M0209): for each M0205 type 0x00, 01, 04, 06, 07,
 * 08, 09, the 256 values of its M0209 entry for this strap (remapped where M0209 says so). mask bit t
 * set = type t found. 0 ok, -1 a table malformed. */
typedef struct {
    uint16_t mask;
    uint32_t type00[256], type01[256], type04[256], type06[256], type07[256], type08[256], type09[256];
} nv_ram_train;
int nv_ram_train_read(const nv_vbios *vb, uint8_t ramcfg, nv_ram_train *t);

#pragma GCC visibility pop
