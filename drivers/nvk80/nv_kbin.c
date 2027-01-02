/*
 * nv_kbin.c — our kernels: NVKB images (nvkb.h, made by tools/kepas) checked, loaded and launched
 *
 * Parse: every field is checked against the blob and the GK110 limits before anything reaches the
 * die (nv_kbin_parse says which rule failed). Load: the code goes into the kernel state's code
 * segment (CODE_ADDRESS, set once per channel; each kernel at its own PROGRAM_OFFSET, 256-aligned)
 * and the module gets a constant buffer 0 with its constant data in place. Launch: the parameters
 * are written into cb0 at the offsets the image gives, one QMD per launch is built from the image's
 * header (registers, shared memory and the L1 split, CTA shape) and the caller's grid, and up to
 * NV_KLAUNCH_MAX launches go in one kick, each followed by SERIALIZE so each starts after the one
 * before. Each launch's release is a four-word report: payload, then the GPU's timestamp, so the
 * time between launches is read off the die, not the host.
 */

#include "nv_internal.h"

#define SUBC_CP                1
#define CP_SERIALIZE           0x0110
#define CP_LAUNCH_DESC_ADDRESS 0x02b4
#define CP_LAUNCH              0x02bc
#define PTIMER_LO              0x009400u
#define PTIMER_HI              0x009410u

static uint32_t rd32(const uint8_t *b, uint32_t off) {
    return (uint32_t)b[off] | (uint32_t)b[off + 1] << 8 | (uint32_t)b[off + 2] << 16 | (uint32_t)b[off + 3] << 24;
}

const char *nv_kbin_why(int rc) {
    switch (rc) {   /* a switch, not a table of pointers (no absolute relocations in the driver) */
    case NV_KBIN_OK:      return "ok";
    case NV_KBIN_SHORT:   return "shorter than a header";
    case NV_KBIN_MAGIC:   return "not NVKB";
    case NV_KBIN_VERSION: return "version or ISA not ours";
    case NV_KBIN_SIZE:    return "size field wrong";
    case NV_KBIN_SUM:     return "checksum wrong";
    case NV_KBIN_CODE:    return "code outside the image or not whole instructions";
    case NV_KBIN_SCHED:   return "a code group without its sched word";
    case NV_KBIN_REGS:    return "registers: 1..255, and threads x registers <= 64K";
    case NV_KBIN_BLOCK:   return "CTA shape: 1..1024 threads";
    case NV_KBIN_SHARED:  return "shared memory over 48 KB";
    case NV_KBIN_LOCAL:   return "local memory (not supported yet)";
    case NV_KBIN_BARRIERS: return "more than 16 barriers";
    case NV_KBIN_CB0:     return "cb0 size";
    case NV_KBIN_PARAMS:  return "parameter table";
    case NV_KBIN_CONST:   return "constant data";
    case NV_KBIN_NAME:    return "name";
    case NV_KBIN_NOMEM:   return "no room in VRAM or the code segment";
    default:              return "?";
    }
}

/* a NUL-terminated string at off, inside the image */
static int str_ok(const uint8_t *b, uint32_t n, uint32_t off) {
    if (off >= n) return 0;
    for (uint32_t i = off; i < n; i++)
        if (!b[i]) return i > off;
    return 0;
}

int nv_kbin_parse(const uint8_t *b, uint32_t n, nv_kbin *k) {
    uint32_t h[NVKB_H_WORDS];
    if (!b || n < NVKB_HDR_BYTES) return NV_KBIN_SHORT;
    for (uint32_t i = 0; i < NVKB_H_WORDS; i++) h[i] = rd32(b, i * 4u);
    if (h[NVKB_H_MAGIC] != NVKB_MAGIC) return NV_KBIN_MAGIC;
    if (h[NVKB_H_VERSION] != (NVKB_VERSION | NVKB_ISA_GK110 << 16) || h[NVKB_H_FLAGS]) return NV_KBIN_VERSION;
    if (h[NVKB_H_SIZE] != n || (n & 7u)) return NV_KBIN_SIZE;
    if (h[NVKB_H_CHECKSUM] != nvkb_fnv1a(b, n)) return NV_KBIN_SUM;
    uint32_t co = h[NVKB_H_CODE_OFF], cb = h[NVKB_H_CODE_BYTES];
    if (co < NVKB_HDR_BYTES || (co & 7u) || !cb || (cb & 7u) || cb > n || co > n - cb || cb > NV_CODE_BYTES)
        return NV_KBIN_CODE;
    for (uint32_t g = 0; g < cb; g += 64u)   /* GK110: every 64-byte group opens with a sched word (0x08 << 56) */
        if ((rd32(b, co + g + 4u) & 0xfc000000u) != 0x08000000u || (rd32(b, co + g) & 3u)) return NV_KBIN_SCHED;
    uint32_t bx = h[NVKB_H_BLOCK_X], by = h[NVKB_H_BLOCK_Y], bz = h[NVKB_H_BLOCK_Z];
    if (!bx || !by || !bz || bx > NVKB_MAX_THREADS || by > NVKB_MAX_THREADS || bz > 64u ||
        bx * by * bz > NVKB_MAX_THREADS)
        return NV_KBIN_BLOCK;
    uint32_t regs = h[NVKB_H_REGS];
    if (!regs || regs > NVKB_MAX_REGS || regs * bx * by * bz > NVKB_SM_REGS) return NV_KBIN_REGS;
    if (h[NVKB_H_SHARED] > NVKB_MAX_SHARED) return NV_KBIN_SHARED;
    if (h[NVKB_H_LOCAL]) return NV_KBIN_LOCAL;
    if (h[NVKB_H_BARRIERS] > NVKB_MAX_BARRIERS) return NV_KBIN_BARRIERS;
    uint32_t cb0 = h[NVKB_H_CB0_BYTES];
    if (!cb0 || (cb0 & 15u) || cb0 > NVKB_MAX_CB0) return NV_KBIN_CB0;
    uint32_t po = h[NVKB_H_PARAM_OFF], np = h[NVKB_H_NPARAMS];
    if (np > NVKB_MAX_PARAMS || po > n || np * NVKB_PARAM_BYTES > n - po || (po & 3u)) return NV_KBIN_PARAMS;
    uint32_t used_lo[NVKB_MAX_PARAMS], used_hi[NVKB_MAX_PARAMS];
    for (uint32_t i = 0; i < np; i++) {
        uint32_t e = po + i * NVKB_PARAM_BYTES, kind = rd32(b, e + NVKB_P_KIND * 4u), off = rd32(b, e + NVKB_P_CB0 * 4u);
        uint32_t sz = kind == NVKB_KIND_U64 ? 8u : 4u;
        if ((kind != NVKB_KIND_U32 && kind != NVKB_KIND_F32 && kind != NVKB_KIND_U64) || (off & (sz - 1u)) ||
            off > cb0 - sz || !str_ok(b, n, rd32(b, e + NVKB_P_NAME * 4u)))
            return NV_KBIN_PARAMS;
        for (uint32_t j = 0; j < i; j++)
            if (off < used_hi[j] && off + sz > used_lo[j]) return NV_KBIN_PARAMS;
        used_lo[i] = off;
        used_hi[i] = off + sz;
    }
    uint32_t xo = h[NVKB_H_CONST_OFF], xb = h[NVKB_H_CONST_BYTES], xc = h[NVKB_H_CONST_CB0];
    if ((xb & 3u) || (xc & 3u) || xo > n || xb > n - xo || xc > cb0 || xb > cb0 - xc) return NV_KBIN_CONST;
    for (uint32_t j = 0; xb && j < np; j++)
        if (xc < used_hi[j] && xc + xb > used_lo[j]) return NV_KBIN_CONST;
    if (!str_ok(b, n, h[NVKB_H_NAME_OFF])) return NV_KBIN_NAME;
    k->blob = b;
    k->bytes = n;
    k->code_off = co;
    k->code_bytes = cb;
    k->regs = regs;
    k->shared = h[NVKB_H_SHARED];
    k->local = 0;
    k->barriers = h[NVKB_H_BARRIERS];
    k->block[0] = bx;
    k->block[1] = by;
    k->block[2] = bz;
    k->nparams = np;
    k->param_off = po;
    k->const_off = xo;
    k->const_bytes = xb;
    k->const_cb0 = xc;
    k->cb0_bytes = cb0;
    k->name = (const char *)b + h[NVKB_H_NAME_OFF];
    return NV_KBIN_OK;
}

/* the kernel state's VRAM, (re)made when the arena was reset under it (every channel setup) */
int nv_kernel_ready(const nv_gpu *g, nv_kernel *k) {
    if (k->code && k->arena == nv_arena_gen(g)) return 0;
    k->code = nv_vram_alloc(g, NV_CODE_BYTES, 0x1000);
    k->qmd = nv_vram_alloc(g, NV_KLAUNCH_MAX * NV_QMD_WORDS * 4u, 0x1000);
    k->sem = nv_vram_alloc(g, NV_KLAUNCH_MAX * 16u, 0x1000);
    k->out = nv_vram_alloc(g, NV_FIXTURE_WORDS * 4u, 0x1000);
    k->tls = nv_vram_alloc(g, NV_TLS_PER_MP * NV_TLS_MPS, 0x20000);
    k->arena = nv_arena_gen(g);
    k->gen++;
    k->code_used = 0;
    k->setup_done = 0;
    if (!k->code || !k->qmd || !k->sem || !k->out || !k->tls) { k->code = 0; return -1; }
    return 0;
}

int nv_kmod_load(const nv_gpu *g, nv_kernel *k, nv_kmod *m, const uint8_t *b, uint32_t n) {
    nv_kbin kb;
    int rc = nv_kbin_parse(b, n, &kb);
    m->gen = 0;
    if (rc) return rc;
    if (nv_kernel_ready(g, k) || kb.code_bytes > NV_CODE_BYTES - k->code_used) return NV_KBIN_NOMEM;
    uint64_t cb0 = nv_vram_alloc(g, (kb.cb0_bytes + 0xffu) & ~0xffu, 0x100);
    if (!cb0) return NV_KBIN_NOMEM;
    for (uint32_t i = 0; i < kb.code_bytes; i += 4u) nv_vram_wr32(g, k->code + k->code_used + i, rd32(b, kb.code_off + i));
    for (uint32_t i = 0; i < kb.const_bytes; i += 4u) nv_vram_wr32(g, cb0 + kb.const_cb0 + i, rd32(b, kb.const_off + i));
    m->kb = kb;
    m->cb0 = cb0;
    m->code_at = k->code_used;
    k->code_used = (k->code_used + kb.code_bytes + 0xffu) & ~0xffu;
    m->gen = k->gen;
    return NV_KBIN_OK;
}

uint64_t nv_ptimer_ns(const nv_gpu *g) {
    uint32_t hi, lo;
    do {
        hi = nv_rd32(g, PTIMER_HI);
        lo = nv_rd32(g, PTIMER_LO);
    } while (hi != nv_rd32(g, PTIMER_HI));
    return ((uint64_t)hi << 32) | lo;
}

int nv_kmod_launch(const nv_gpu *g, nv_grctx *r, nv_kernel *k, const nv_kmod *m, nv_klaunch *l) {
    uint32_t q[NV_QMD_WORDS], w[256], n = 0;
    const nv_kbin *kb = &m->kb;
    l->stage = NV_KERNEL_ALLOC;
    l->ns = 0;
    for (uint32_t j = 0; j < NV_KLAUNCH_MAX; j++) l->ts[j] = 0;
    if (!r->ready || !r->cchan || !k->code || k->arena != nv_arena_gen(g) || m->gen != k->gen || !m->gen) return -1;
    if (l->launches < 1 || l->launches > NV_KLAUNCH_MAX || l->nargs != kb->nparams || !l->grid[0] ||
        !l->grid[1] || !l->grid[2] || l->grid[1] > 0xffffu || l->grid[2] > 0xffffu)
        return -1;

    l->stage = NV_KERNEL_UPLOAD;
    for (uint32_t i = 0; i < kb->nparams; i++) {
        uint32_t e = kb->param_off + i * NVKB_PARAM_BYTES;
        uint32_t kind = rd32(kb->blob, e + NVKB_P_KIND * 4u), off = rd32(kb->blob, e + NVKB_P_CB0 * 4u);
        nv_vram_wr32(g, m->cb0 + off, (uint32_t)l->arg[i]);
        if (kind == NVKB_KIND_U64) nv_vram_wr32(g, m->cb0 + off + 4u, (uint32_t)(l->arg[i] >> 32));
    }
    uint32_t first = k->seq + 1u;
    k->seq += l->launches;
    for (uint32_t j = 0; j < l->launches; j++) {
        nv_qmd_args a = {
            /* the QMD's cb size in 256-byte units' worth (a 16-byte size trapped LAUNCH on the die) */
            .cb0 = nv_arena_va(m->cb0), .cb0_size = (kb->cb0_bytes + 0xffu) & ~0xffu,
            .sem = nv_arena_va(k->sem + 16u * j), .payload = first + j, .four_words = !l->one_word,
            .grid = { l->grid[0], l->grid[1], l->grid[2] },
            .block = { kb->block[0], kb->block[1], kb->block[2] },
            .regs = kb->regs, .shared = kb->shared, .program = m->code_at, .barriers = kb->barriers,
        };
        for (uint32_t i = 0; i < 4; i++) nv_vram_wr32(g, k->sem + 16u * j + 4u * i, 0);
        nv_qmd_fill(q, &a);
        for (uint32_t i = 0; i < NV_QMD_WORDS; i++) nv_vram_wr32(g, k->qmd + (j * NV_QMD_WORDS + i) * 4u, q[i]);
    }

    l->stage = NV_KERNEL_LAUNCH;
    n = nv_cp_prologue(r, k, w);
    for (uint32_t j = 0; j < l->launches; j++) {
        w[n++] = NV_PB_INC(SUBC_CP, CP_LAUNCH_DESC_ADDRESS, 1);
        w[n++] = (uint32_t)(nv_arena_va(k->qmd + j * NV_QMD_WORDS * 4u) >> 8);
        w[n++] = NV_PB_INC(SUBC_CP, CP_LAUNCH, 1);
        w[n++] = 3;
        w[n++] = NV_PB_INC(SUBC_CP, CP_SERIALIZE, 1);
        w[n++] = 0;
    }
    uint64_t t0 = nv_ptimer_ns(g);
    if (nv_chan_push(g, r->cchan, w, n) != 0 || nv_chan_kick(g, r->cchan) != 0) return -1;

    l->stage = NV_KERNEL_WAIT;
    uint64_t last = k->sem + 16u * (l->launches - 1u);
    if (nv_vram_wait(g, last, first + l->launches - 1u, l->timeout_us ? l->timeout_us : 2000000u, &l->sem_seen) != 0)
        return -1;
    l->ns = nv_ptimer_ns(g) - t0;
    for (uint32_t j = 0; j < l->launches && !l->one_word; j++)
        l->ts[j] = (uint64_t)nv_vram_rd32(g, k->sem + 16u * j + 12u) << 32 | nv_vram_rd32(g, k->sem + 16u * j + 8u);
    l->stage = NV_KERNEL_CHECK;
    return 0;
}
