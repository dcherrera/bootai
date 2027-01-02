/*
 * gpu_qwen.c — BootAI's Qwen forward pass on a K80 die (gpu_qwen.h)
 *
 * The per-token graph, in model/qwen2.c's order (each node a kernel in drivers/nvk80/kernels):
 *   embed (x = the token's row)
 *   per layer: rmsnorm(x, ln1) -> ln; q, k, v = matvec(ln) (+ bias in the matvec's epilogue);
 *              [qknorm q, qknorm k]; rope (q in place, k and v into the cache slot); attn -> attn;
 *              x = o(attn) + x; rmsnorm(x, ln2) -> ln; gate, up = matvec(ln); gate = silu(gate) * up;
 *              x = down(gate) + x
 *   rmsnorm(x, ln_out) -> ln; logits = lm_head(ln)
 * What changes per token is six state words (token, KV slot, total, start, the RoPE cos/sin rows),
 * written before the graph's one kick; the KV ring's counters follow model/kv_cache.c.
 */

#include "gpu_qwen.h"

float sqrtf(float x);
float cosf(float x);
float sinf(float x);

gq_ctx g_gq;
const char *g_gq_why = "";

enum { N_EMBED, N_RMS1, N_Q, N_K, N_V, N_QN, N_KN, N_ROPE, N_ATTN, N_O, N_RMS2, N_GATE, N_UP, N_SILU, N_DOWN,
       N_RMSF, N_HEAD, N_KINDS };
static uint8_t g_kind[NVK80_GRAPH_NODES], g_lay[NVK80_GRAPH_NODES];
static uint64_t g_bytes[NVK80_GRAPH_NODES];   /* what a node reads and writes, without the KV cache */
static uint32_t g_nodes;

static int why(const char *s) { g_gq_why = s; return -1; }
static uint32_t fbits(float f) { uint32_t v; __builtin_memcpy(&v, &f, 4); return v; }

uint32_t gq_nodes(void) { return g_nodes; }
uint64_t gq_node_bytes(uint32_t node) { return node < g_nodes ? g_bytes[node] : 0; }
int gq_node_kind(uint32_t node) { return node < g_nodes ? g_kind[node] : -1; }
void gq_use(ba_model *m) { g_gq.m = m; }

const char *gq_node_name(uint32_t node, uint32_t *layer) {
    static const char *const name[N_KINDS] = { "embed", "rmsnorm1", "q", "k", "v", "qknorm q", "qknorm k", "rope",
                                               "attn", "o+res", "rmsnorm2", "gate", "up", "silu*up", "down+res",
                                               "rmsnorm out", "lm_head" };
    if (node >= g_nodes) return 0;
    if (layer) *layer = g_lay[node];
    return name[g_kind[node]];
}

static uint8_t g_stage[2u << 20];

/* what went up as is, for gq_verify */
#define GQ_UPS 1024
static struct { nvk80_ptr p; const void *host; uint64_t bytes; } g_up[GQ_UPS];
static uint32_t g_nup;

/* device memory for bytes from host (0 = none to copy); 0 = failed */
static nvk80_ptr put(const void *host, uint64_t bytes) {
    nvk80_ptr p = nvk80_alloc(g_gq.die, bytes);
    if (!p) { why("the die's heap is full"); return 0; }
    if (host && nvk80_upload(g_gq.die, p, host, bytes) != 0) { why("upload failed"); return 0; }
    if (host && g_nup < GQ_UPS) {
        g_up[g_nup].p = p;
        g_up[g_nup].host = host;
        g_up[g_nup++].bytes = bytes;
    }
    g_gq.weight_bytes += host ? bytes : 0;
    return p;
}

/* ---- bf16 on the die (K80 Phase 7.3) ----
 * A quant-4 model's f32 weights are bf16 values (their low 16 bits 0): each goes up as its top half, in
 * matvec_bf16's lane-major layout, and the kernel widens it back exactly. A tensor with any other bits
 * stays f32. */
int gq_no_bf16;

static int is_bf16(const float *f, uint64_t n) {
    const uint32_t *u = (const uint32_t *)(const void *)f;
    for (uint64_t i = 0; i < n; i++)
        if (u[i] & 0xffffu) return 0;
    return 1;
}

/* bytes a lane-major row: T = ceil(cols / 8 / 8) trips of 128, then 16 for a cols % 8 tail; 0 = the
 * kernel can't take it (odd cols, or x too big for its shared memory) */
static uint32_t bf16_stride(int cols) {
    uint32_t g = (uint32_t)cols / 8u, t = (g + 7u) / 8u;
    if (cols < 8 || (cols & 1) || t * 256u + 32u > 0x8000u) return 0;
    return t * 128u + (cols % 8 ? 16u : 0u);
}

typedef struct { nvk80_ptr p; uint64_t at; uint32_t fill; int bad; } stream;
static void emit(stream *s, uint16_t v) {
    g_stage[s->fill++] = (uint8_t)v;
    g_stage[s->fill++] = (uint8_t)(v >> 8);
    if (s->fill == sizeof g_stage) {
        if (nvk80_upload(g_gq.die, (nvk80_ptr)(s->p + s->at), g_stage, s->fill) != 0) s->bad = 1;
        s->at += s->fill;
        s->fill = 0;
    }
}
static uint16_t top(const float *f, uint64_t i) {
    uint32_t u;
    __builtin_memcpy(&u, f + i, 4);
    return (uint16_t)(u >> 16);
}

/* rows x cols f32 (bf16 values) up in the lane-major layout: trip k, lane m, group 8k + g; 0 = failed */
static nvk80_ptr put_bf16(const float *f, int rows, int cols, uint32_t stride) {
    uint32_t G = (uint32_t)cols / 8u, T = (G + 7u) / 8u, tail = (uint32_t)cols % 8u;
    stream s = { 0, 0, 0, 0 };
    if (!(s.p = put(0, (uint64_t)rows * stride))) return 0;
    for (int r = 0; r < rows; r++) {
        const float *row = f + (uint64_t)r * (uint32_t)cols;
        for (uint32_t k = 0; k < T; k++)
            for (uint32_t m = 0; m < 8; m++)
                for (uint32_t g = 0; g < 8; g++) {
                    uint32_t grp = k * 8u + g;
                    emit(&s, grp < G ? top(row, grp * 8u + m) : 0);
                }
        if (tail)
            for (uint32_t i = 0; i < 8; i++) emit(&s, i < tail ? top(row, G * 8u + i) : 0);
    }
    if (s.fill && nvk80_upload(g_gq.die, (nvk80_ptr)(s.p + s.at), g_stage, s.fill) != 0) s.bad = 1;
    if (s.bad) { why("upload failed"); return 0; }
    g_gq.weight_bytes += (uint64_t)rows * stride;
    return s.p;
}

static int put_mat(gq_mat *d, const float *f32, const ba_q8_weight *q8, int rows, int cols) {
    uint64_t n = (uint64_t)rows * (uint64_t)cols;
    d->bf16_stride = 0;
    if (g_gq.q8) {
        if (!q8->data || !(d->data = put(q8->data, n)) || !(d->scales = put(q8->scales, (uint64_t)rows * 4u))) return -1;
        return 0;
    }
    if (!f32) return -1;
    d->scales = 0;
    uint32_t st = gq_no_bf16 ? 0 : bf16_stride(cols);
    if (st && is_bf16(f32, n)) {
        if (!(d->data = put_bf16(f32, rows, cols, st))) return -1;
        d->bf16_stride = st;
        g_gq.bf16_mats++;
        return 0;
    }
    if (!(d->data = put(f32, n * 4u))) return -1;
    g_gq.f32_mats++;
    return 0;
}

static int log2_of(int v) {
    int l = 0;
    while ((1 << l) < v) l++;
    return (1 << l) == v ? l : -1;
}

void gq_unload(void) {
    if (g_gq.ready) nvk80_heap_reset(g_gq.die);
    g_gq.ready = 0;
    g_gq.m = 0;
}

int gq_ok(const ba_model *m) {
    return g_gq.ready && g_gq.m == m && nvk80_gen(g_gq.die) == g_gq.gen;
}

int gq_load(int die, ba_model *m) {
    const ba_model_config *cfg = &m->config;
    gq_unload();
    g_gq_why = "";
    for (uint32_t i = 0; i < sizeof g_gq; i++) ((uint8_t *)&g_gq)[i] = 0;
    g_nup = 0;
    g_gq.graph = -1;
    g_gq.die = die;
    g_gq.c = cfg->n_embd;
    g_gq.nq = cfg->n_heads;
    g_gq.nkv = cfg->n_kv_heads;
    g_gq.hd = cfg->head_dim;
    g_gq.half = cfg->head_dim / 2;
    g_gq.lhalf = log2_of(g_gq.half);
    g_gq.q_dim = g_gq.nq * g_gq.hd;
    g_gq.kv_dim = g_gq.nkv * g_gq.hd;
    g_gq.ffn = cfg->ffn_dim;
    g_gq.vocab = cfg->vocab_size;
    g_gq.n_layers = cfg->n_layers;
    g_gq.maxlen = m->kv.max_len;
    g_gq.q8 = m->quant == 2;
    g_gq.qk_norm = cfg->has_qk_norm && m->layers[0].q_norm;
    g_gq.bias = m->layers[0].q_bias != 0;
    int maxcols = g_gq.q8 ? 3072 : 8192;
    if (!m->embed) return why("the die path needs the f32 embedding (a netload model)");
    if (!m->lm_head && !m->lm_head_q8.data) return why("the die path needs an f32 or Q8 lm_head");
    if (g_gq.n_layers < 1 || g_gq.n_layers > GQ_MAX_LAYERS || 1 + g_gq.n_layers * 14 + 2 > NVK80_GRAPH_NODES)
        return why("too many layers for one graph");
    if (g_gq.lhalf < 0 || g_gq.hd > 128 || g_gq.hd % 32) return why("head_dim must be 32, 64 or 128");
    if (!g_gq.nkv || g_gq.nq % g_gq.nkv || g_gq.maxlen < 1 || g_gq.maxlen > 2048) return why("heads or KV length");
    if (g_gq.c > maxcols || g_gq.q_dim > maxcols || g_gq.ffn > maxcols || (g_gq.q8 && (g_gq.c % 4 || g_gq.q_dim % 4 || g_gq.ffn % 4)))
        return why("a matrix wider than the matvec kernels take");
    if (nvk80_ready(die) != 0) return why("the die has no compute channel (gpu gr N ctx)");
    nvk80_heap_reset(die);
    g_gq.gen = nvk80_gen(die);
    if ((g_gq.k_embed = nvk80_kernel(die, "embed")) < 0 || (g_gq.k_rms = nvk80_kernel(die, "rmsnorm")) < 0 ||
        (g_gq.k_qkn = nvk80_kernel(die, "qknorm")) < 0 || (g_gq.k_mvf = nvk80_kernel(die, "matvec_f32")) < 0 ||
        (g_gq.k_mvq = nvk80_kernel(die, "matvec_q8")) < 0 || (g_gq.k_rope = nvk80_kernel(die, "rope")) < 0 ||
        (g_gq.k_attn = nvk80_kernel(die, "attn")) < 0 || (g_gq.k_silu = nvk80_kernel(die, "silu_mul")) < 0 ||
        (g_gq.k_mvb = nvk80_kernel(die, "matvec_bf16")) < 0 || (g_gq.k_embb = nvk80_kernel(die, "embed_bf16")) < 0)
        return why("a kernel did not load");

    uint64_t c4 = (uint64_t)g_gq.c * 4u, cache = (uint64_t)g_gq.maxlen * (uint64_t)g_gq.kv_dim * 4u;
    uint32_t est = gq_no_bf16 || m->lm_head != m->embed ? 0 : bf16_stride(g_gq.c);
    if (est && is_bf16(m->embed, (uint64_t)g_gq.vocab * (uint64_t)g_gq.c)) {   /* the tied head in bf16, read by both */
        if (!(g_gq.embed = put_bf16(m->embed, g_gq.vocab, g_gq.c, est))) return -1;
        g_gq.embed_stride = est;
        g_gq.bf16_mats++;
    } else if (!(g_gq.embed = put(m->embed, (uint64_t)g_gq.vocab * c4))) {
        return -1;
    }
    if (!(g_gq.ln_out = put(m->ln_out_w, c4))) return -1;
    if (m->lm_head == m->embed) {
        g_gq.head.data = g_gq.embed;
        g_gq.head.bf16_stride = g_gq.embed_stride;
    } else if (m->lm_head) {
        uint32_t hst = gq_no_bf16 ? 0 : bf16_stride(g_gq.c);
        if (hst && is_bf16(m->lm_head, (uint64_t)g_gq.vocab * (uint64_t)g_gq.c)) {
            if (!(g_gq.head.data = put_bf16(m->lm_head, g_gq.vocab, g_gq.c, hst))) return -1;
            g_gq.head.bf16_stride = hst;
            g_gq.bf16_mats++;
        } else if (!(g_gq.head.data = put(m->lm_head, (uint64_t)g_gq.vocab * c4))) {
            return -1;
        }
    } else {
        if (!(g_gq.head.data = put(m->lm_head_q8.data, (uint64_t)g_gq.vocab * (uint64_t)g_gq.c)) ||
            !(g_gq.head.scales = put(m->lm_head_q8.scales, (uint64_t)g_gq.vocab * 4u)))
            return -1;
    }
    for (int i = 0; i < g_gq.n_layers; i++) {
        const ba_layer_weights *lw = &m->layers[i];
        gq_layer *d = &g_gq.layer[i];
        if (!(d->ln1 = put(lw->ln1_w, c4)) || !(d->ln2 = put(lw->ln2_w, c4)) ||
            put_mat(&d->q, lw->q_proj, &lw->q_proj_q8, g_gq.q_dim, g_gq.c) ||
            put_mat(&d->k, lw->k_proj, &lw->k_proj_q8, g_gq.kv_dim, g_gq.c) ||
            put_mat(&d->v, lw->v_proj, &lw->v_proj_q8, g_gq.kv_dim, g_gq.c) ||
            put_mat(&d->o, lw->o_proj, &lw->o_proj_q8, g_gq.c, g_gq.q_dim) ||
            put_mat(&d->gate, lw->gate_proj, &lw->gate_proj_q8, g_gq.ffn, g_gq.c) ||
            put_mat(&d->up, lw->up_proj, &lw->up_proj_q8, g_gq.ffn, g_gq.c) ||
            put_mat(&d->down, lw->down_proj, &lw->down_proj_q8, g_gq.c, g_gq.ffn) ||
            !(d->kc = put(0, cache)) || !(d->vc = put(0, cache)))
            return -1;
        if (g_gq.qk_norm && (!(d->q_norm = put(lw->q_norm, (uint64_t)g_gq.hd * 4u)) ||
                             !(d->k_norm = put(lw->k_norm, (uint64_t)g_gq.hd * 4u))))
            return -1;
        if (g_gq.bias && (!(d->q_bias = put(lw->q_bias, (uint64_t)g_gq.q_dim * 4u)) ||
                          !(d->k_bias = put(lw->k_bias, (uint64_t)g_gq.kv_dim * 4u)) ||
                          !(d->v_bias = put(lw->v_bias, (uint64_t)g_gq.kv_dim * 4u))))
            return -1;
    }
    if (m->ws.rope_cos && m->ws.rope_sin) {
        uint64_t rb = (uint64_t)m->ws.rope_max_seq * (uint64_t)g_gq.half * 4u;
        if (!(g_gq.rope_cos = put(m->ws.rope_cos, rb)) || !(g_gq.rope_sin = put(m->ws.rope_sin, rb))) return -1;
    }
    int big = g_gq.ffn > g_gq.q_dim ? g_gq.ffn : g_gq.q_dim;
    if (!(g_gq.rope_spare = put(0, (uint64_t)g_gq.hd * 4u)) || !(g_gq.state = put(0, 64)) || !(g_gq.x = put(0, c4)) ||
        !(g_gq.ln = put(0, c4)) || !(g_gq.q = put(0, (uint64_t)g_gq.q_dim * 4u)) ||
        !(g_gq.k = put(0, (uint64_t)g_gq.kv_dim * 4u)) || !(g_gq.v = put(0, (uint64_t)g_gq.kv_dim * 4u)) ||
        !(g_gq.attn = put(0, (uint64_t)g_gq.q_dim * 4u)) || !(g_gq.gate = put(0, (uint64_t)big * 4u)) ||
        !(g_gq.up = put(0, (uint64_t)big * 4u)) || !(g_gq.logits = put(0, (uint64_t)g_gq.vocab * 4u)))
        return -1;
    g_gq.m = m;
    g_gq.graph = -1;
    if (gq_graph(g_gq.n_layers, 1) != 0) return -1;
    g_gq.ready = 1;
    return 0;
}

static int node(int kind, int layer, int kernel, uint32_t gx, uint32_t gy, const uint64_t *args, uint32_t n,
                uint64_t bytes) {
    uint32_t grid[3] = { gx, gy, 1 };
    int i = nvk80_graph_add(g_gq.die, g_gq.graph, kernel, grid, args, n);
    if (i < 0) return why("a graph node was refused");
    g_kind[i] = (uint8_t)kind;
    g_lay[i] = (uint8_t)layer;
    g_bytes[i] = bytes;
    g_nodes = (uint32_t)i + 1u;
    return 0;
}

static uint32_t up_div(uint32_t a, uint32_t b) { return (a + b - 1u) / b; }

/* out = mat @ x (+ add) */
static int matvec(int kind, int layer, const gq_mat *w, nvk80_ptr x, nvk80_ptr out, nvk80_ptr add, int rows, int cols) {
    uint64_t io = (uint64_t)cols * 4u + (uint64_t)rows * (add ? 8u : 4u), n = (uint64_t)rows * (uint64_t)cols;
    if (w->scales) {
        uint64_t a[7] = { w->data, w->scales, x, out, add, (uint32_t)rows, (uint32_t)cols };
        return node(kind, layer, g_gq.k_mvq, up_div((uint32_t)rows, 64u), 1, a, 7, n + (uint64_t)rows * 4u + io);
    }
    if (w->bf16_stride) {
        uint64_t a[7] = { w->data, x, out, add, (uint32_t)rows, (uint32_t)cols, w->bf16_stride };
        return node(kind, layer, g_gq.k_mvb, up_div((uint32_t)rows, 32u), 1, a, 7, (uint64_t)rows * w->bf16_stride + io);
    }
    uint64_t a[6] = { w->data, x, out, add, (uint32_t)rows, (uint32_t)cols };
    return node(kind, layer, g_gq.k_mvf, up_div((uint32_t)rows, 32u), 1, a, 6, n * 4u + io);
}

static int rmsnorm(int kind, int layer, nvk80_ptr x, nvk80_ptr w, nvk80_ptr out) {
    uint64_t a[5] = { x, w, out, (uint32_t)g_gq.c, fbits(g_gq.m->config.rms_eps) };
    return node(kind, layer, g_gq.k_rms, 1, 1, a, 5, (uint64_t)g_gq.c * 12u);
}

int gq_graph(int n_layers, int head) {
    const int d = g_gq.die, c = g_gq.c;
    float eps = g_gq.m->config.rms_eps;
    if (g_gq.graph >= 0) nvk80_graph_free(d, g_gq.graph);
    g_nodes = 0;
    if ((g_gq.graph = nvk80_graph_new(d, NVK80_GRAPH_NODES)) < 0) return why("no graph free");
    g_gq.graph_layers = n_layers;
    g_gq.graph_head = head;
    uint64_t ae[5] = { g_gq.embed, g_gq.x, g_gq.state, (uint32_t)c, g_gq.embed_stride };
    if (node(N_EMBED, 0, g_gq.embed_stride ? g_gq.k_embb : g_gq.k_embed, up_div((uint32_t)c, 256u), 1, ae,
             g_gq.embed_stride ? 5u : 4u, (uint64_t)c * (g_gq.embed_stride ? 6u : 8u)))
        return -1;
    float attn_scale = 1.0f / sqrtf((float)g_gq.hd);
    for (int l = 0; l < n_layers; l++) {
        const gq_layer *L = &g_gq.layer[l];
        if (rmsnorm(N_RMS1, l, g_gq.x, L->ln1, g_gq.ln) ||
            matvec(N_Q, l, &L->q, g_gq.ln, g_gq.q, L->q_bias, g_gq.q_dim, c) ||
            matvec(N_K, l, &L->k, g_gq.ln, g_gq.k, L->k_bias, g_gq.kv_dim, c) ||
            matvec(N_V, l, &L->v, g_gq.ln, g_gq.v, L->v_bias, g_gq.kv_dim, c))
            return -1;
        if (g_gq.qk_norm) {
            uint64_t aq[4] = { g_gq.q, L->q_norm, (uint32_t)g_gq.hd, fbits(eps) };
            uint64_t ak[4] = { g_gq.k, L->k_norm, (uint32_t)g_gq.hd, fbits(eps) };
            if (node(N_QN, l, g_gq.k_qkn, (uint32_t)g_gq.nq, 1, aq, 4, (uint64_t)g_gq.q_dim * 8u) ||
                node(N_KN, l, g_gq.k_qkn, (uint32_t)g_gq.nkv, 1, ak, 4, (uint64_t)g_gq.kv_dim * 8u))
                return -1;
        }
        uint64_t ar[9] = { g_gq.q, g_gq.k, g_gq.v, L->kc, L->vc, g_gq.state, (uint32_t)g_gq.nq, (uint32_t)g_gq.nkv,
                           (uint32_t)g_gq.lhalf };
        uint64_t aa[10] = { g_gq.q, L->kc, L->vc, g_gq.attn, g_gq.state, (uint32_t)g_gq.maxlen, (uint32_t)g_gq.kv_dim,
                            (uint32_t)g_gq.hd, fbits(attn_scale), (uint32_t)(g_gq.nq / g_gq.nkv) };
        uint64_t as[3] = { g_gq.gate, g_gq.up, (uint32_t)g_gq.ffn };
        if (node(N_ROPE, l, g_gq.k_rope, up_div((uint32_t)((g_gq.nq + g_gq.nkv) * g_gq.half), 256u), 1, ar, 9,
                 (uint64_t)(g_gq.q_dim + g_gq.kv_dim) * 12u) ||
            node(N_ATTN, l, g_gq.k_attn, (uint32_t)(g_gq.nq / g_gq.nkv), (uint32_t)g_gq.nkv, aa, 10, (uint64_t)g_gq.q_dim * 8u) ||
            matvec(N_O, l, &L->o, g_gq.attn, g_gq.x, g_gq.x, c, g_gq.q_dim) ||
            rmsnorm(N_RMS2, l, g_gq.x, L->ln2, g_gq.ln) ||
            matvec(N_GATE, l, &L->gate, g_gq.ln, g_gq.gate, 0, g_gq.ffn, c) ||
            matvec(N_UP, l, &L->up, g_gq.ln, g_gq.up, 0, g_gq.ffn, c) ||
            node(N_SILU, l, g_gq.k_silu, up_div((uint32_t)g_gq.ffn, 256u), 1, as, 3, (uint64_t)g_gq.ffn * 12u) ||
            matvec(N_DOWN, l, &L->down, g_gq.gate, g_gq.x, g_gq.x, c, g_gq.ffn))
            return -1;
    }
    if (head && (rmsnorm(N_RMSF, 0, g_gq.x, g_gq.ln_out, g_gq.ln) ||
                 matvec(N_HEAD, 0, &g_gq.head, g_gq.ln, g_gq.logits, 0, g_gq.vocab, c)))
        return -1;
    return 0;
}

/* model/rope.c's ba_rope_apply, its cos/sin for one position (the rows the cached table holds) */
static void rope_row(int pos, float *cs, float *sn) {
    float theta_step = g_gq.m->config.rope_theta;
    for (int p = g_gq.half; p > 1; p >>= 1) theta_step = sqrtf(theta_step);
    float inv_freq = 1.0f;
    for (int i = 0; i < g_gq.half; i++) {
        float angle = (float)pos * inv_freq;
        cs[i] = cosf(angle);
        sn[i] = sinf(angle);
        inv_freq /= theta_step;
    }
}

int gq_step(ba_model *m, int token) {
    if (!gq_ok(m)) return why("the model is not on the die (gpu qwen N load)");
    if (token < 0 || token >= g_gq.vocab) return why("token out of range");
    const int d = g_gq.die;
    int pos = m->position;
    if (pos == 0) g_gq.len = g_gq.start = 0;
    uint32_t slot;
    if (g_gq.len < (uint32_t)g_gq.maxlen) {
        slot = (g_gq.start + g_gq.len) % (uint32_t)g_gq.maxlen;
        g_gq.len++;
    } else {
        slot = g_gq.start;
        g_gq.start = (g_gq.start + 1u) % (uint32_t)g_gq.maxlen;
    }
    uint32_t st[6] = { (uint32_t)token, slot, g_gq.len, g_gq.start, 0, 0 };
    if (g_gq.rope_cos && pos < m->ws.rope_max_seq) {
        st[4] = g_gq.rope_cos + (uint32_t)pos * (uint32_t)g_gq.half * 4u;
        st[5] = g_gq.rope_sin + (uint32_t)pos * (uint32_t)g_gq.half * 4u;
    } else {
        float row[256];
        rope_row(pos, row, row + g_gq.half);
        if (nvk80_poke(d, g_gq.rope_spare, (const uint32_t *)(const void *)row, (uint32_t)g_gq.hd)) return why("poke failed");
        st[4] = g_gq.rope_spare;
        st[5] = g_gq.rope_spare + (uint32_t)g_gq.half * 4u;
    }
    if (nvk80_poke(d, g_gq.state, st, 6) != 0) return why("poke failed");
    nvk80_time t;
    if (nvk80_graph_run(d, g_gq.graph, 20000000u, &t) != 0) return why("the graph did not finish");
    g_gq.run_ns += t.kick_ns;
    if (g_gq.graph_head) {
        if (nvk80_download(d, m->ws.logits, g_gq.logits, (uint64_t)g_gq.vocab * 4u) != 0) return why("logits download failed");
    }
    g_gq.tokens++;
    m->position++;
    return 0;
}

float *gq_forward(ba_model *m, int token) {
    return gq_step(m, token) == 0 ? m->ws.logits : 0;
}

/* every tensor that went up as is (f32, Q8, norms, biases, tables), downloaded and compared with the host's
 * bytes: the mismatched words, the first at *first_t (the upload's index) and *first_off; 0 = all equal */
uint64_t gq_verify(uint32_t *first_t, uint64_t *first_off, uint32_t *want, uint32_t *got) {
    uint64_t bad = 0;
    for (uint32_t t = 0; t < g_nup; t++) {
        const uint8_t *h = g_up[t].host;
        for (uint64_t at = 0; at < g_up[t].bytes; at += sizeof g_stage) {
            uint64_t n = g_up[t].bytes - at < sizeof g_stage ? g_up[t].bytes - at : sizeof g_stage;
            if (nvk80_download(g_gq.die, g_stage, (nvk80_ptr)(g_up[t].p + at), n) != 0) return ~0ull;
            for (uint64_t i = 0; i + 4 <= n; i += 4) {
                uint32_t a, b;
                __builtin_memcpy(&a, h + at + i, 4);
                __builtin_memcpy(&b, g_stage + i, 4);
                if (a == b) continue;
                if (!bad++) { *first_t = t; *first_off = at + i; *want = a; *got = b; }
            }
        }
    }
    return bad;
}

uint32_t gq_uploads(void) { return g_nup; }
