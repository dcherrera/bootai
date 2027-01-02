/*
 * nv_shim.c — the driver calls a host's inference path uses (nvk80.h): device memory, data in and out,
 * our kernels by name, and launch graphs
 *
 * Memory: a heap in VRAM after the arena (PA NV_DATA_PA up), seen by the channels at VA NV_DATA_VA up
 * (VA = PA + NV_DATA_VA - NV_DATA_PA), every address below 4 GB so our kernels' 32-bit global
 * addresses reach it. Each allocation is 4 KB-aligned and mapped (4 KB pages) when it is handed out.
 * The heap belongs to one kernel state: after `gpu gr N ctx` (a new arena and VM) it is empty again
 * and nvk80_gen says so. Bulk data goes through the copy engine and one DMA staging buffer; the CE
 * moves whole 4 KB pages, so uploads and downloads start on a page of their own allocation.
 *
 * Graphs: launches recorded once (kernel, grid, arguments) and written to VRAM on their first run:
 * per node a QMD, a cb0 with its arguments and constants, and a four-word release (payload, GPU
 * timestamp); then one push segment of LAUNCH_DESC_ADDRESS, LAUNCH, SERIALIZE per node. A run is one
 * GPFIFO entry pointing at that segment (plus the channel's compute setup the first time), one kick,
 * and a wait on the last node's release. What changes between runs (a token, a position) lives in
 * device memory the kernels read, written with nvk80_poke before the run: a CUDA-graph-style replay.
 */

#include "nv_internal.h"
#include "nvk80.h"

#include "fmath.h"       /* kepas's NVKB images of the kernels (drivers/nvk80/kernels) */
#include "embed.h"
#include "rmsnorm.h"
#include "qknorm.h"
#include "matvec_f32.h"
#include "matvec_q8.h"
#include "rope.h"
#include "attn.h"
#include "silu_mul.h"
#include "clock.h"
#include "matvec_bf16.h"
#include "embed_bf16.h"

#define SUBC_CP                1
#define CP_SERIALIZE           0x0110
#define CP_LAUNCH_DESC_ADDRESS 0x02b4
#define CP_LAUNCH              0x02bc
#define STAGE_BYTES            0x00400000u
#define HEAP_TOP               (0x100000000ull - NV_DATA_VA)   /* bytes of heap below VA 4 GB */
#define NODE_WORDS             6
/* Each graph slot's QMDs sit at a fixed place at the heap's bottom, never handed out: SKED writes its own
 * words (48..51, at times more) into the last graph's QMDs when the next graph first runs, so memory that
 * held QMDs must only ever hold QMDs (on the die they landed on the next load's weights). */
#define QMD_POOL               ((uint64_t)NVK80_GRAPHS * NVK80_GRAPH_NODES * NV_QMD_WORDS * 4u)

/* the built-in kernels by index (if-chains, no table of pointers: the driver's objects carry no
 * absolute relocations, check-nvk80-got) */
#define NIMAGES 12
static int image(int i, const char **name, const uint8_t **img, uint32_t *n) {
#define IMG(k, s, a) if (i == k) { *name = s; *img = a; *n = sizeof a; return 0; }
    IMG(0, "fmath", nvkb_fmath)
    IMG(1, "embed", nvkb_embed)
    IMG(2, "rmsnorm", nvkb_rmsnorm)
    IMG(3, "qknorm", nvkb_qknorm)
    IMG(4, "matvec_f32", nvkb_matvec_f32)
    IMG(5, "matvec_q8", nvkb_matvec_q8)
    IMG(6, "rope", nvkb_rope)
    IMG(7, "attn", nvkb_attn)
    IMG(8, "silu_mul", nvkb_silu_mul)
    IMG(9, "clock", nvkb_clock)
    IMG(10, "matvec_bf16", nvkb_matvec_bf16)
    IMG(11, "embed_bf16", nvkb_embed_bf16)
#undef IMG
    return -1;
}

typedef struct {
    uint8_t  kernel;
    uint8_t  nargs;
    uint32_t grid[3];
    uint64_t args[NVK80_GRAPH_ARGS];
} gnode;

typedef struct {
    int      used, sealed;
    uint32_t n, max, gen;
    gnode   *node;
    uint64_t qmd, cb0, sem, seg;    /* PA in the heap */
    uint32_t cb0_stride;
} graph;

typedef struct {
    uint32_t gen;                   /* nv_kernel.gen the heap belongs to */
    uint64_t top;                   /* bytes handed out */
    uint64_t mapped;                /* bytes mapped so far (a prefix of the heap) */
    nv_kmod  mod[NIMAGES];
    graph    gr[NVK80_GRAPHS];
    uint8_t *stage;
    uint64_t stage_pa;
} heap;

static heap g_heap[NV_MAX_GPUS];

static int say(const char *s) {
    nv_puts("  gpu: ");
    nv_puts(s);
    nv_puts("\r\n");
    return -1;
}

static uint64_t page_up(uint64_t n) { return (n + 0xfffu) & ~(uint64_t)0xfffu; }
static uint64_t pa_of(uint32_t va) { return (uint64_t)va - NV_DATA_VA + NV_DATA_PA; }
static uint64_t va_of(uint64_t pa) { return pa - NV_DATA_PA + NV_DATA_VA; }

static int die_ok(int die) {
    if (die < 0 || die >= g_nv.ngpu) return 0;
    if (!nv_chip_ok(&g_nv.gpu[die], 0) || !nv_grctx_of(&g_nv.gpu[die])->ready) return 0;
    return 1;
}

/* the heap of die's current kernel state (emptied when the state was remade); 0 = none */
static heap *heap_of(int die) {
    if (!die_ok(die)) return 0;
    const nv_gpu *g = &g_nv.gpu[die];
    nv_kernel *k = nv_kernel_of(g);
    if (nv_kernel_ready(g, k) != 0) return 0;
    heap *h = &g_heap[die];
    if (h->gen != k->gen) {
        h->gen = k->gen;
        h->top = QMD_POOL;
        h->mapped = 0;
        for (int i = 0; i < NIMAGES; i++) h->mod[i].gen = 0;
        for (int i = 0; i < NVK80_GRAPHS; i++) h->gr[i].used = 0;
    }
    return h;
}

uint32_t nvk80_gen(int die) {
    heap *h = heap_of(die);
    return h ? h->gen : 0;
}

int nvk80_heap_reset(int die) {
    heap *h = heap_of(die);
    if (!h) return -1;
    h->top = QMD_POOL;
    for (int i = 0; i < NVK80_GRAPHS; i++) h->gr[i].used = 0;
    return 0;
}

uint64_t nvk80_heap_used(int die) {
    heap *h = heap_of(die);
    return h ? h->top - QMD_POOL : 0;   /* handed out: the QMD pool is not */
}

uint64_t nvk80_heap_mark(int die) { return die >= 0 && die < NV_MAX_GPUS ? g_heap[die].top : 0; }
void nvk80_heap_release(int die, uint64_t mark) {
    if (die >= 0 && die < NV_MAX_GPUS && mark <= g_heap[die].top) g_heap[die].top = mark;
}

nvk80_ptr nvk80_alloc(int die, uint64_t bytes) {
    heap *h = heap_of(die);
    if (!h || !bytes) return 0;
    uint64_t at = h->top, len = page_up(bytes);
    if (len > HEAP_TOP - at) return 0;
    const nv_gpu *g = &g_nv.gpu[die];
    if (at + len > h->mapped) {
        nv_pramin_forget(g);
        if (nv_vm_map(g, &nv_fifo_of(g)->vm, NV_DATA_VA + h->mapped, NV_DATA_PA + h->mapped, at + len - h->mapped, 0) ||
            nv_vm_flush(g, &nv_fifo_of(g)->vm, 0))
            return 0;
        h->mapped = at + len;
    }
    h->top = at + len;
    return (nvk80_ptr)(NV_DATA_VA + at);
}

/* host <-> VRAM through the staging buffer and the copy engine; dir 1 = to the die. The CE moves
 * whole pages: an upload starts a page (it writes the rest of its last page), a download may start
 * anywhere (the pages around it are read, the bytes asked for kept). 0 ok */
static int copy(int die, heap *h, uint32_t va, void *host, uint64_t bytes, int dir) {
    const nv_gpu *g = &g_nv.gpu[die];
    uint32_t skip = va & 0xfffu;
    if ((dir && skip) || va < NV_DATA_VA || (uint64_t)va - NV_DATA_VA + bytes > h->top) return say("copy: not in the heap");
    if (!h->stage && !(h->stage = nv_dma_alloc(STAGE_BYTES, &h->stage_pa))) return say("no DMA memory");
    nv_ce *ce = nv_ce_up(g);
    if (!ce) return say("the copy engine did not come up");
    uint8_t *p = host;
    uint64_t at = pa_of(va - skip);
    for (uint64_t done = 0; done < bytes; skip = 0) {
        uint64_t len = bytes - done > STAGE_BYTES - skip ? STAGE_BYTES - skip : bytes - done, pad = page_up(skip + len);
        uint64_t mb = pad >= 0x100000u ? (pad & ~(uint64_t)0xfffffu) : 0, s = h->stage_pa;
        if (dir) {
            for (uint64_t i = 0; i < len; i++) h->stage[i] = p[done + i];
            for (uint64_t i = len; i < pad; i++) h->stage[i] = 0;
        }
        if (mb && nv_ce_copy(g, ce, dir ? at : s, dir ? NV_CE_VRAM : NV_CE_HOST, dir ? s : at,
                             dir ? NV_CE_HOST : NV_CE_VRAM, mb, 2000000u) != 0)
            return say("copy: the copy engine failed");
        if (pad > mb && nv_ce_copy(g, ce, dir ? at + mb : s + mb, dir ? NV_CE_VRAM : NV_CE_HOST, dir ? s + mb : at + mb,
                                   dir ? NV_CE_HOST : NV_CE_VRAM, pad - mb, 2000000u) != 0)
            return say("copy: the copy engine failed");
        if (!dir)
            for (uint64_t i = 0; i < len; i++) p[done + i] = h->stage[skip + i];
        done += len;
        at += pad;
    }
    return 0;
}

int nvk80_upload(int die, nvk80_ptr dst, const void *src, uint64_t bytes) {
    heap *h = heap_of(die);
    if (!h) return say("no compute channel: run gpu gr N ctx first");
    return bytes ? copy(die, h, dst, (void *)(uintptr_t)src, bytes, 1) : 0;
}

int nvk80_download(int die, void *dst, nvk80_ptr src, uint64_t bytes) {
    heap *h = heap_of(die);
    if (!h) return say("no compute channel: run gpu gr N ctx first");
    return bytes ? copy(die, h, src, dst, bytes, 0) : 0;
}

int nvk80_poke(int die, nvk80_ptr dst, const uint32_t *w, uint32_t n) {
    heap *h = heap_of(die);
    if (!h || (dst & 3u) || dst < NV_DATA_VA || (uint64_t)dst - NV_DATA_VA + 4ull * n > h->top) return -1;
    const nv_gpu *g = &g_nv.gpu[die];
    nv_pramin_forget(g);
    for (uint32_t i = 0; i < n; i++) nv_vram_wr32(g, pa_of(dst) + 4u * i, w[i]);
    return 0;
}

int nvk80_peek(int die, nvk80_ptr src, uint32_t *w, uint32_t n) {
    heap *h = heap_of(die);
    if (!h || (src & 3u) || src < NV_DATA_VA || (uint64_t)src - NV_DATA_VA + 4ull * n > h->top) return -1;
    const nv_gpu *g = &g_nv.gpu[die];
    nv_pramin_forget(g);
    for (uint32_t i = 0; i < n; i++) w[i] = nv_vram_rd32(g, pa_of(src) + 4u * i);
    return 0;
}

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int nvk80_kernel(int die, const char *name) {
    heap *h = heap_of(die);
    if (!h) return say("no compute channel: run gpu gr N ctx first");
    for (int i = 0; i < NIMAGES; i++) {
        const char *nm;
        const uint8_t *img;
        uint32_t bytes;
        if (image(i, &nm, &img, &bytes) || !streq(name, nm)) continue;
        if (h->mod[i].gen != h->gen) {
            const nv_gpu *g = &g_nv.gpu[die];
            int rc = nv_kmod_load(g, nv_kernel_of(g), &h->mod[i], img, bytes);
            if (rc != NV_KBIN_OK) return say(nv_kbin_why(rc));
        }
        return i;
    }
    return say("no such kernel");
}

const nv_kbin *nv_shim_kbin(int die, int kernel) {
    heap *h = heap_of(die);
    return h && kernel >= 0 && kernel < NIMAGES && h->mod[kernel].gen == h->gen ? &h->mod[kernel].kb : 0;
}

int nvk80_graph_new(int die, uint32_t max_nodes) {
    heap *h = heap_of(die);
    if (!h || !max_nodes || max_nodes > NVK80_GRAPH_NODES) return -1;
    for (int i = 0; i < NVK80_GRAPHS; i++) {
        graph *gr = &h->gr[i];
        if (gr->used) continue;
        if (!gr->node && !(gr->node = nv_alloc(NVK80_GRAPH_NODES * sizeof(gnode)))) return -1;
        gr->used = 1;
        gr->sealed = 0;
        gr->n = 0;
        gr->max = max_nodes;
        gr->gen = h->gen;
        return i;
    }
    return -1;
}

static graph *graph_of(heap *h, int gi) {
    if (!h || gi < 0 || gi >= NVK80_GRAPHS || !h->gr[gi].used || h->gr[gi].gen != h->gen) return 0;
    return &h->gr[gi];
}

int nvk80_graph_free(int die, int gi) {
    graph *gr = graph_of(heap_of(die), gi);
    if (!gr) return -1;
    gr->used = 0;   /* its VRAM stays allocated until the heap is reset */
    return 0;
}

int nvk80_graph_add(int die, int gi, int kernel, const uint32_t grid[3], const uint64_t *args, uint32_t nargs) {
    heap *h = heap_of(die);
    graph *gr = graph_of(h, gi);
    const nv_kbin *kb = nv_shim_kbin(die, kernel);
    if (!gr || gr->sealed || gr->n >= gr->max || !kb || nargs != kb->nparams || nargs > NVK80_GRAPH_ARGS ||
        !grid[0] || !grid[1] || !grid[2] || grid[1] > 0xffffu || grid[2] > 0xffffu)
        return -1;
    gnode *nd = &gr->node[gr->n];
    nd->kernel = (uint8_t)kernel;
    nd->nargs = (uint8_t)nargs;
    for (int i = 0; i < 3; i++) nd->grid[i] = grid[i];
    for (uint32_t i = 0; i < nargs; i++) nd->args[i] = args[i];
    return (int)gr->n++;
}

static uint32_t rd32(const uint8_t *b, uint32_t off) {
    return (uint32_t)b[off] | (uint32_t)b[off + 1] << 8 | (uint32_t)b[off + 2] << 16 | (uint32_t)b[off + 3] << 24;
}

/* the graph's QMDs, cb0s, releases and push segment into VRAM */
static int seal(int die, heap *h, graph *gr) {
    const nv_gpu *g = &g_nv.gpu[die];
    uint32_t stride = 256;
    for (uint32_t j = 0; j < gr->n; j++) {
        uint32_t c = (h->mod[gr->node[j].kernel].kb.cb0_bytes + 0xffu) & ~0xffu;
        if (c > stride) stride = c;
    }
    nvk80_ptr c = nvk80_alloc(die, (uint64_t)gr->n * stride), s = nvk80_alloc(die, (uint64_t)gr->n * 16u);
    nvk80_ptr p = nvk80_alloc(die, (uint64_t)gr->n * NODE_WORDS * 4u);
    if (!c || !s || !p) return say("graph: the heap is full");
    gr->qmd = NV_DATA_PA + (uint64_t)(gr - h->gr) * NVK80_GRAPH_NODES * NV_QMD_WORDS * 4u;
    gr->cb0 = pa_of(c);
    gr->sem = pa_of(s);
    gr->seg = pa_of(p);
    gr->cb0_stride = stride;
    nv_pramin_forget(g);
    for (uint32_t j = 0; j < gr->n; j++) {
        const gnode *nd = &gr->node[j];
        const nv_kbin *kb = &h->mod[nd->kernel].kb;
        uint64_t cb = gr->cb0 + (uint64_t)j * stride;
        for (uint32_t i = 0; i < kb->const_bytes; i += 4u) nv_vram_wr32(g, cb + kb->const_cb0 + i, rd32(kb->blob, kb->const_off + i));
        for (uint32_t i = 0; i < kb->nparams; i++) {
            uint32_t e = kb->param_off + i * NVKB_PARAM_BYTES;
            uint32_t kind = rd32(kb->blob, e + NVKB_P_KIND * 4u), off = rd32(kb->blob, e + NVKB_P_CB0 * 4u);
            nv_vram_wr32(g, cb + off, (uint32_t)nd->args[i]);
            if (kind == NVKB_KIND_U64) nv_vram_wr32(g, cb + off + 4u, (uint32_t)(nd->args[i] >> 32));
        }
        nv_qmd_args a = {
            .cb0 = va_of(cb),
            .cb0_size = (kb->cb0_bytes + 0xffu) & ~0xffu,
            .sem = va_of(gr->sem) + 16u * j, .payload = j + 1u, .four_words = 1,
            .grid = { nd->grid[0], nd->grid[1], nd->grid[2] },
            .block = { kb->block[0], kb->block[1], kb->block[2] },
            .regs = kb->regs, .shared = kb->shared, .program = h->mod[nd->kernel].code_at, .barriers = kb->barriers,
        };
        uint32_t w[NV_QMD_WORDS];
        nv_qmd_fill(w, &a);
        for (uint32_t i = 0; i < NV_QMD_WORDS; i++) nv_vram_wr32(g, gr->qmd + (j * NV_QMD_WORDS + i) * 4u, w[i]);
        uint32_t seg[NODE_WORDS] = {
            NV_PB_INC(SUBC_CP, CP_LAUNCH_DESC_ADDRESS, 1),
            (uint32_t)((va_of(gr->qmd) + (uint64_t)j * NV_QMD_WORDS * 4u) >> 8),
            NV_PB_INC(SUBC_CP, CP_LAUNCH, 1), 3,
            NV_PB_INC(SUBC_CP, CP_SERIALIZE, 1), 0,
        };
        for (uint32_t i = 0; i < NODE_WORDS; i++) nv_vram_wr32(g, gr->seg + (j * NODE_WORDS + i) * 4u, seg[i]);
    }
    gr->sealed = 1;
    return 0;
}

int nvk80_graph_run(int die, int gi, uint32_t timeout_us, nvk80_time *t) {
    heap *h = heap_of(die);
    graph *gr = graph_of(h, gi);
    if (!gr || !gr->n) return say("graph: none, or empty");
    const nv_gpu *g = &g_nv.gpu[die];
    nv_grctx *r = nv_grctx_of(g);
    nv_kernel *k = nv_kernel_of(g);
    for (uint32_t j = 0; j < gr->n; j++)
        if (h->mod[gr->node[j].kernel].gen != h->gen) return say("graph: a kernel from another state");
    if (!gr->sealed && seal(die, h, gr) != 0) return -1;
    nv_pramin_forget(g);
    uint64_t last = gr->sem + 16u * (gr->n - 1u);
    nv_vram_wr32(g, last, 0);
    uint32_t w[256], n = nv_cp_prologue(r, k, w);
    uint64_t t0 = nv_ptimer_ns(g);
    if ((n && nv_chan_push(g, r->cchan, w, n) != 0) ||
        nv_chan_push_ref(g, r->cchan, va_of(gr->seg), gr->n * NODE_WORDS) != 0 ||
        nv_chan_kick(g, r->cchan) != 0)
        return say("graph: the kick failed");
    uint32_t seen = 0;
    if (nv_vram_wait(g, last, gr->n, timeout_us ? timeout_us : 4000000u, &seen) != 0) {
        nv_puts("  gpu: graph: never finished; GR intr 0x400100 ");
        nv_put_hex(nv_rd32(g, 0x400100), 8);
        nv_puts(" trap 0x400108 ");
        nv_put_hex(nv_rd32(g, 0x400108), 8);
        nv_puts(" MP warp error 0x504648 ");
        nv_put_hex(nv_rd32(g, 0x504648), 8);
        nv_puts("\r\n");
        return -1;
    }
    if (t) {
        t->kick_ns = nv_ptimer_ns(g) - t0;
        t->launches = gr->n;
        t->upload_ns = t->launch_ns = t->bytes = 0;
    }
    return 0;
}

uint64_t nvk80_graph_node_ns(int die, int gi, uint32_t node) {
    graph *gr = graph_of(heap_of(die), gi);
    if (!gr || !gr->sealed || node >= gr->n) return 0;
    const nv_gpu *g = &g_nv.gpu[die];
    nv_pramin_forget(g);
    uint64_t at = gr->sem + 16u * node;
    uint64_t t1 = (uint64_t)nv_vram_rd32(g, at + 12u) << 32 | nv_vram_rd32(g, at + 8u);
    if (!node) return 0;
    uint64_t t0 = (uint64_t)nv_vram_rd32(g, at - 4u) << 32 | nv_vram_rd32(g, at - 8u);
    return t1 > t0 ? t1 - t0 : 0;
}

int nvk80_launch(int die, int kernel, const uint32_t grid[3], const uint64_t *args, uint32_t nargs, nvk80_time *t) {
    uint64_t mark = nvk80_heap_mark(die);
    int gi = nvk80_graph_new(die, 1);
    if (gi < 0) return say("launch: no graph free");
    int rc = nvk80_graph_add(die, gi, kernel, grid, args, nargs) < 0 ? say("launch: bad kernel, grid or arguments")
                                                                    : nvk80_graph_run(die, gi, 0, t);
    nvk80_graph_free(die, gi);
    nvk80_heap_release(die, mark);
    return rc;
}


