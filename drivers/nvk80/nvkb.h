/*
 * nvkb.h — NVKB, nvk80's kernel binary format (written by tools/kepas, read by nv_kbin.c)
 *
 * One kernel per blob, little-endian, every offset from the blob's start:
 *
 *   header (NVKB_HDR_BYTES)   the words below
 *   code                      GK110 machine code: 64-bit words, a sched word first in every 64-byte group
 *   parameters                NVKB_PARAM_BYTES each: what the launcher writes into cb0
 *   constant data             copied into cb0 at const_cb0 (after the parameters)
 *   names                     NUL-terminated: the kernel's, then the parameters'
 *
 * The checksum is FNV-1a (32-bit) over the whole blob with the checksum word read as 0.
 */

#pragma once

#include <stdint.h>

#define NVKB_MAGIC       0x424b564eu   /* "NVKB" */
#define NVKB_VERSION     1u
#define NVKB_ISA_GK110   0x35u         /* GK110-class SASS (QMD SASS_VERSION 0x30) */

/* header word indices */
enum {
    NVKB_H_MAGIC, NVKB_H_VERSION,      /* version in [15:0], ISA in [31:16] */
    NVKB_H_SIZE, NVKB_H_CHECKSUM,
    NVKB_H_CODE_OFF, NVKB_H_CODE_BYTES,
    NVKB_H_REGS,                       /* registers per thread, as the QMD's REGISTER_COUNT */
    NVKB_H_SHARED,                     /* static shared memory per CTA, bytes */
    NVKB_H_LOCAL,                      /* local memory per thread, bytes */
    NVKB_H_BLOCK_X, NVKB_H_BLOCK_Y, NVKB_H_BLOCK_Z,
    NVKB_H_PARAM_OFF, NVKB_H_NPARAMS,
    NVKB_H_CONST_OFF, NVKB_H_CONST_BYTES, NVKB_H_CONST_CB0,
    NVKB_H_CB0_BYTES,                  /* parameters + constants, rounded to 16 */
    NVKB_H_NAME_OFF,
    NVKB_H_BARRIERS,                   /* barriers the code uses (bar sync ids 0..N-1), the QMD's BARRIER_COUNT */
    NVKB_H_FLAGS,                      /* 0 */
    NVKB_H_RSVD,                       /* 0: keeps the header (and the code after it) 8-byte aligned */
    NVKB_H_WORDS
};
#define NVKB_HDR_BYTES   (NVKB_H_WORDS * 4u)

/* parameter entry words */
enum { NVKB_P_KIND, NVKB_P_CB0, NVKB_P_NAME, NVKB_P_RSVD, NVKB_P_WORDS };
#define NVKB_PARAM_BYTES (NVKB_P_WORDS * 4u)
enum { NVKB_KIND_U32 = 1, NVKB_KIND_F32 = 2, NVKB_KIND_U64 = 3 };   /* U64: a device (GPU VA) address */

/* limits the loader enforces (GK110) */
#define NVKB_MAX_REGS     255u
#define NVKB_MAX_THREADS  1024u
#define NVKB_SM_REGS      65536u
#define NVKB_MAX_SHARED   (48u * 1024u)
#define NVKB_MAX_CB0      0x10000u
#define NVKB_MAX_PARAMS   32u
#define NVKB_MAX_BARRIERS 16u

static inline uint32_t nvkb_fnv1a(const uint8_t *p, uint32_t n) {
    uint32_t h = 0x811c9dc5u;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t b = (i >= NVKB_H_CHECKSUM * 4u && i < NVKB_H_CHECKSUM * 4u + 4u) ? 0 : p[i];
        h = (h ^ b) * 0x01000193u;
    }
    return h;
}
