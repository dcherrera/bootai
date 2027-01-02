/*
 * test_qwen.c — BootAI's Qwen forward on the fake die (efi/gpu_qwen.c over the shim and the kernels,
 * the grids run by the functional SM) against qwen_ref.c, model/qwen2.c's float order written scalar
 *
 * Two small models, each through one layer (the 6.1 gate) and then all layers with the head:
 *   A: f32 weights (BootAI's netload .btw), Q/K/V biases, the tied f32 embedding as lm_head
 *      (Qwen2.5's shape); cols % 8 = 4 on down (the matvec tail), a KV ring of 6 run for 9 tokens
 *      (it wraps) and a RoPE table of 5 rows (later positions take rope.c's uncached cos/sin)
 *   B: Q8 weights, QK-norm, a Q8 lm_head (Qwen3's shape), 4 q heads on 1 KV head
 *   C: 270 positions (more than attention's 256 threads), n_embd % 8 = 4
 * Every token compares the logits and the last layer's q, the K/V cache, attention out, gate,
 * up, x and the norm output as bits.
 *
 *   make test-nvk80
 */

#include "fake_nv.h"
#include "fake_pgraph.h"
#include "qwen_ref.h"
#include "../../../efi/gpu_qwen.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *uefi_malloc(size_t n) { return malloc(n); }
extern const char *g_gq_why;

static int failures, checks;

#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL %s:%d %s\n", __func__, __LINE__, what); } \
} while (0)

static void board(void) {
    fake_k80_board();
    fake_fifo_init();
    fake_gr_init(5);
    fake.fifo = 1;
    fake.vram_mb = FAKE_VRAM_MB;
    fake_set_reg(0, NV_POSTED_REG, 2);
    fake_set_reg(0, NV_PMC_ENABLE, 0xe011212du);
    fake_set_reg(0, 0x100800, 6);
    nv_scan();
    const nv_gpu *g = &g_nv.gpu[0];
    nv_fifo_of(g)->ready = 0;
    nv_pramin_forget(g);
    nv_pgob_result pr;
    nv_gr_pgob(g, &pr);
    nv_cmd("gr 0 ctx");
}

static uint32_t g_rng;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}
static float rf(float scale) { return (float)(int32_t)rnd() * (scale / 2147483648.0f); }

static float *fv(int n, float scale, float base) {
    float *v = malloc((size_t)n * 4u);
    for (int i = 0; i < n; i++) v[i] = base + rf(scale);
    return v;
}

static void q8(ba_q8_weight *w, int rows, int cols) {
    w->data = malloc((size_t)rows * (size_t)cols);
    w->scales = malloc((size_t)rows * 4u);
    for (int i = 0; i < rows * cols; i++) w->data[i] = (int8_t)((int)(rnd() % 255u) - 127);
    for (int i = 0; i < rows; i++) w->scales[i] = (float)(rnd() % 1000u + 1u) * 2e-5f;
}

typedef struct { int c, nq, nkv, hd, ffn, vocab, layers, maxlen, rope_rows, quant, qkn, bias, bf; } shape;

/* weights as bf16 values (a quant-4 .btw's): the low 16 bits cleared */
static void to_bf16(float *v, int n) {
    for (int i = 0; i < n; i++) {
        uint32_t u;
        memcpy(&u, v + i, 4);
        u &= 0xffff0000u;
        memcpy(v + i, &u, 4);
    }
}

static ba_model *model(const shape *s) {
    ba_model *m = calloc(1, sizeof *m);
    ba_model_config *c = &m->config;
    c->n_layers = s->layers; c->n_embd = s->c; c->n_heads = s->nq; c->n_kv_heads = s->nkv; c->head_dim = s->hd;
    c->ffn_dim = s->ffn; c->vocab_size = s->vocab; c->max_seq_len = s->maxlen; c->rope_theta = 10000.0f;
    c->rms_eps = s->quant == 2 ? 0.25f : 1e-6f;   /* B: large enough that where eps is added shows */ c->has_qk_norm = s->qkn; c->has_qkv_bias = s->bias;
    m->quant = s->quant;
    int qd = s->nq * s->hd, kv = s->nkv * s->hd;
    m->embed = fv(s->vocab * s->c, 0.5f, 0.0f);
    m->embed[3 * s->c + 1] = -0.0f;
    m->ln_out_w = fv(s->c, 0.2f, 1.0f);
    m->layers = calloc((size_t)s->layers, sizeof *m->layers);
    for (int l = 0; l < s->layers; l++) {
        ba_layer_weights *w = &m->layers[l];
        w->ln1_w = fv(s->c, 0.2f, 1.0f);
        w->ln2_w = fv(s->c, 0.2f, 1.0f);
        if (s->quant == 2) {
            q8(&w->q_proj_q8, qd, s->c); q8(&w->k_proj_q8, kv, s->c); q8(&w->v_proj_q8, kv, s->c);
            q8(&w->o_proj_q8, s->c, qd); q8(&w->gate_proj_q8, s->ffn, s->c); q8(&w->up_proj_q8, s->ffn, s->c);
            q8(&w->down_proj_q8, s->c, s->ffn);
        } else {
            w->q_proj = fv(qd * s->c, 0.3f, 0.0f); w->k_proj = fv(kv * s->c, 0.3f, 0.0f); w->v_proj = fv(kv * s->c, 0.3f, 0.0f);
            w->o_proj = fv(s->c * qd, 0.2f, 0.0f); w->gate_proj = fv(s->ffn * s->c, 0.4f, 0.0f);
            w->up_proj = fv(s->ffn * s->c, 0.3f, 0.0f); w->down_proj = fv(s->c * s->ffn, 0.2f, 0.0f);
        }
        if (s->qkn) { w->q_norm = fv(s->hd, 0.2f, 1.0f); w->k_norm = fv(s->hd, 0.2f, 1.0f); }
        if (s->bias) { w->q_bias = fv(qd, 0.1f, 0.0f); w->k_bias = fv(kv, 0.1f, 0.0f); w->v_bias = fv(kv, 0.1f, 0.0f); }
    }
    if (s->quant == 2) q8(&m->lm_head_q8, s->vocab, s->c);
    else m->lm_head = m->embed;
    if (s->bf) {
        to_bf16(m->embed, s->vocab * s->c);
        for (int l = 0; l < s->layers; l++) {
            ba_layer_weights *w = &m->layers[l];
            to_bf16(w->q_proj, qd * s->c); to_bf16(w->k_proj, kv * s->c); to_bf16(w->v_proj, kv * s->c);
            to_bf16(w->o_proj, s->c * qd); to_bf16(w->gate_proj, s->ffn * s->c); to_bf16(w->up_proj, s->ffn * s->c);
            to_bf16(w->down_proj, s->c * s->ffn);
        }
        m->layers[s->layers - 1].down_proj[5] += 1e-3f;   /* one matrix not bf16: it stays f32 */
    }
    m->kv.max_len = s->maxlen;
    int half = s->hd / 2;
    m->ws.rope_half_dim = half;
    m->ws.rope_max_seq = s->rope_rows;
    m->ws.rope_cos = malloc((size_t)s->rope_rows * (size_t)half * 4u);
    m->ws.rope_sin = malloc((size_t)s->rope_rows * (size_t)half * 4u);
    float step = c->rope_theta;
    for (int p = half; p > 1; p >>= 1) step = sqrtf(step);
    for (int pos = 0; pos < s->rope_rows; pos++) {
        float inv = 1.0f;
        for (int i = 0; i < half; i++) {
            float a = (float)pos * inv;
            m->ws.rope_cos[pos * half + i] = cosf(a);
            m->ws.rope_sin[pos * half + i] = sinf(a);
            inv /= step;
        }
    }
    m->ws.logits = calloc((size_t)s->vocab, 4);
    return m;
}

/* the device buffer p (n floats) against want; 0 = the same bits */
static int same(const char *what, nvk80_ptr p, const float *want, int n, int tok) {
    float *got = malloc((size_t)n * 4u);
    int rc = nvk80_download(0, got, p, (uint64_t)n * 4u) ? -1 : memcmp(got, want, (size_t)n * 4u) ? -2 : 0;
    if (rc == -2)
        for (int i = 0; i < n; i++)
            if (memcmp(&got[i], &want[i], 4)) {
                printf("    token %d: %s[%d] want %a got %a\n", tok, what, i, (double)want[i], (double)got[i]);
                break;
            }
    free(got);
    return rc;
}

/* T tokens through n layers (and the head): 0 = every compared buffer bit-exact at every token */
static int run(ba_model *m, const shape *s, int n, int head, int T) {
    qref r;
    if (qref_init(&r, m)) return -1;
    if (gq_graph(n, head)) { printf("    graph: %s\n", g_gq_why); return -1; }
    int kv = s->nkv * s->hd, qd = s->nq * s->hd, bad = 0;
    m->position = 0;
    for (int t = 0; t < T && !bad; t++) {
        int tok = (t * 7 + 3) % s->vocab, pos = m->position;
        qref_step(&r, m, tok, pos, n, head);
        if (gq_step(m, tok)) { printf("    step: %s (launch_err %d, sm %s)\n", g_gq_why, fake_pgraph.launch_err, fake_sm_why(fake_pgraph.sm.err)); bad = 1; break; }
        const gq_layer *L = &g_gq.layer[n - 1];
        int slot = (r.start + r.len - 1) % r.maxlen;
        bad |= same("q", g_gq.q, r.q, qd, t) != 0;
        bad |= same("k cache", L->kc + (nvk80_ptr)(slot * kv * 4), &r.k_cache[((size_t)(n - 1) * (size_t)r.maxlen + (size_t)slot) * (size_t)kv], kv, t) != 0;
        bad |= same("v cache", L->vc + (nvk80_ptr)(slot * kv * 4), &r.v_cache[((size_t)(n - 1) * (size_t)r.maxlen + (size_t)slot) * (size_t)kv], kv, t) != 0;
        bad |= same("attn", g_gq.attn, r.attn, qd, t) != 0;
        bad |= same("up", g_gq.up, r.up, s->ffn, t) != 0;
        bad |= same("silu*up", g_gq.gate, r.gate, s->ffn, t) != 0;
        bad |= same("x", g_gq.x, r.x, s->c, t) != 0;
        bad |= same("ln", g_gq.ln, r.ln, s->c, t) != 0;
        if (head) bad |= memcmp(m->ws.logits, r.logits, (size_t)s->vocab * 4u) != 0;
        if (head && memcmp(m->ws.logits, r.logits, (size_t)s->vocab * 4u)) printf("    token %d: logits differ\n", t);
    }
    qref_free(&r);
    return bad ? -2 : 0;
}

static void test_model(const char *name, const shape *s, int T) {
    g_rng = 0x51f15eedu ^ (uint32_t)s->quant;
    ba_model *m = model(s);
    printf("  model %s\n", name);
    int rc = gq_load(0, m);
    if (rc) printf("    load: %s\n", g_gq_why);
    CHECK(rc == 0 && gq_ok(m), "loaded onto the die");
    if (rc) return;
    CHECK(run(m, s, 1, 0, T) == 0, "one layer: every buffer bit-exact, every token (6.1)");
    CHECK(run(m, s, s->layers, 1, T) == 0, "every layer and the head: logits bit-exact, every token");
    CHECK(g_gq.tokens == (uint64_t)(2 * T), "tokens counted");
    /* a new prompt: position 0 starts the KV ring again, as ba_model_reset */
    CHECK(run(m, s, s->layers, 1, 3) == 0, "again from position 0");
}

static void test_refusals(void) {
    shape s = { 64, 4, 2, 48, 96, 40, 1, 4, 4, 0, 0, 0, 0 };
    g_rng = 7;
    ba_model *m = model(&s);
    CHECK(gq_load(0, m) == -1 && strstr(g_gq_why, "head_dim"), "head_dim 48: refused");
    s.hd = 32;
    float *e = m->embed;
    m->embed = 0;
    m->config.head_dim = 32;
    CHECK(gq_load(0, m) == -1 && strstr(g_gq_why, "f32 embedding"), "no f32 embedding: refused");
    m->embed = e;
    CHECK(gq_load(0, m) == 0, "then it loads");
    nv_cmd("gr 0 ctx");
    CHECK(!gq_ok(m) && gq_step(m, 1) == -1, "a new gr ctx drops it");
}

int main(void) {
    board();
    shape a = { 72, 4, 2, 32, 100, 50, 2, 6, 5, 0, 0, 1, 0 };
    shape b = { 64, 4, 1, 32, 96, 40, 2, 8, 8, 2, 1, 0, 0 };
    test_model("A (f32, bias, tied head)", &a, 9);
    test_model("B (Q8, QK-norm, Q8 head)", &b, 5);
    shape c = { 68, 4, 2, 32, 64, 40, 1, 300, 300, 0, 0, 0, 0 };   /* n_embd % 8 = 4: the norms' and matvecs' tails */
    test_model("C (a KV of 300, 270 tokens: attention's scores in two rounds of 256)", &c, 270);
    shape d = { 68, 4, 2, 32, 100, 50, 2, 6, 5, 0, 0, 1, 1 };   /* bf16: ffn 100 = 12 groups + 4 (padded trips, a tail) */
    test_model("D (bf16 values: lane-major matvecs, embedding and tied head; one matrix left f32)", &d, 9);
    CHECK(g_gq.bf16_mats == 14 && g_gq.f32_mats == 1 && g_gq.embed_stride == 144 && g_gq.layer[0].down.bf16_stride == 272 &&
          g_gq.layer[1].down.bf16_stride == 0 && g_gq.layer[0].gate.bf16_stride == 144, "D: which matrices went up as bf16");
    shape e = { 70, 4, 2, 32, 98, 40, 1, 6, 5, 0, 0, 0, 1 };    /* tails of 6 and 2 */
    test_model("E (bf16, cols % 8 = 6 and 2)", &e, 5);
    gq_no_bf16 = 1;
    test_model("D with load f32 (the A/B)", &d, 3);
    CHECK(g_gq.bf16_mats == 0 && g_gq.embed_stride == 0, "load f32: nothing bf16");
    uint32_t vt = 0, va = 0, vb = 0;
    uint64_t voff = 0;
    CHECK(gq_uploads() > 0 && gq_verify(&vt, &voff, &va, &vb) == 0, "verify: the die holds what went up");
    uint32_t poke = 0x7fa00000u;
    CHECK(nvk80_poke(0, g_gq.layer[0].q.data + 8u, &poke, 1) == 0 && gq_verify(&vt, &voff, &va, &vb) == 1 && vb == poke,
          "verify: a changed word is found");
    gq_no_bf16 = 0;
    test_refusals();
    printf("nv qwen tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
