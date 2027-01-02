/*
 * gpu_qwen_cmd.c — `gpu qwen N ...`: BootAI's Qwen on a K80 die (efi/gpu_qwen.c) checked against
 * BootAI's own CPU path (model/qwen2.c, efi/uefi_libc.c) on the die itself
 *
 *   gpu qwen N math [K]        the kernels' float blocks (fmath.kas) on K inputs each (default 1 M):
 *                              divss, sqrtss, BootAI's expf, fast_silu, as bits
 *   gpu qwen N load [f32]      the loaded model's weights onto die N (bf16 where they are bf16 values; f32: all
 *                              f32), the token graph recorded
 *   gpu qwen N layer [T]       one layer (plus the final norm and lm_head) for T tokens beside a
 *                              one-layer CPU copy: q, the K/V cache slot, attention, up, silu*up, x,
 *                              the norm and the logits compared as bits at every token
 *   gpu qwen N check [T]       the whole model beside a CPU copy: a chat prompt, then T greedy tokens
 *                              (on past an end of turn); every token's logits as bits, the tokens,
 *                              tok/s of both
 *   gpu qwen N verify          every tensor that went up as is, read back and compared with the host's
 *                              bytes (bf16 matrices are rewritten on the way, so not those)
 *   gpu qwen N on | off        chat, /v1 and the REPL run on the die (ba_model_forward's hook)
 *   gpu qwen N prof            the last token's per-kernel GPU time and GB/s
 *   gpu qwen N                 status
 */

#include "efi.h"
#include "gpu_qwen.h"
#include "http_fetch.h"

int uefi_snprintf(char *buf, size_t n, const char *fmt, ...);
float sqrtf(float x);
float expf(float x);
void *memcpy(void *dest, const void *src, size_t n);

extern ba_model     *g_model;
extern ba_tokenizer *g_tok;

static void say(const char *fmt, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    char buf[240];
    uefi_snprintf(buf, sizeof buf, fmt, a, b, c, d);
    efi_print_ascii(buf);
}

static uint64_t tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t us_since(uint64_t t0) { return (tsc() - t0) * 1000u / ba_tsc_per_ms(); }

static uint32_t bits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static float flt(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

static uint64_t g_rng = 0x2545f4914f6cdd1dull;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}
static uint32_t rfloat(void) {
    uint32_t v = rnd(), k = rnd() % 8u;
    if (k == 0) v &= 0x807fffffu;
    else if (k == 1) v = (v & 0x807fffffu) | ((rnd() % 4u) << 23);
    else if (k == 2) v = (v & 0x807fffffu) | ((250u + rnd() % 5u) << 23);
    else if (k == 3) v &= 0xbf800000u | (rnd() & 0x7fu);
    else if (k >= 4) v = (v & 0x807fffffu) | ((118u + rnd() % 16u) << 23);
    return ((v >> 23) & 0xffu) == 0xffu ? v & 0xbfffffffu : v;
}

static uint32_t cpu_op(int op, uint32_t a, uint32_t b) {
    volatile float x = flt(a), y = flt(b);
    switch (op) {
    case 0: return bits(x / y);
    case 1: return bits(sqrtf(x));
    case 2: return bits(expf(x));
    default: return bits(ba_silu(x));
    }
}

#define MATH_CHUNK 65536u
static void math(int die, uint64_t k) {
    static const char *const name[4] = { "div (divss)", "sqrt (sqrtss)", "expf (BootAI's)", "fast_silu" };
    uint32_t *a = uefi_malloc(MATH_CHUNK * 4u), *b = uefi_malloc(MATH_CHUNK * 4u), *o = uefi_malloc(MATH_CHUNK * 4u);
    uint64_t mark = nvk80_heap_mark(die);
    int kern = nvk80_kernel(die, "fmath");
    nvk80_ptr pa = nvk80_alloc(die, MATH_CHUNK * 4u), pb = nvk80_alloc(die, MATH_CHUNK * 4u), po = nvk80_alloc(die, MATH_CHUNK * 4u);
    if (!a || !b || !o || kern < 0 || !pa || !pb || !po) { efi_print_ascii("  gpu qwen math: no memory or kernel\r\n"); goto out; }
    for (int op = 0; op < 4; op++) {
        uint64_t bad = 0, done = 0, ns = 0;
        uint32_t fa = 0, fb = 0, fc = 0, fg = 0;
        while (done < k) {
            uint32_t n = k - done > MATH_CHUNK ? MATH_CHUNK : (uint32_t)(k - done);
            for (uint32_t i = 0; i < n; i++) {
                a[i] = rfloat();
                b[i] = rfloat();
                if (!(b[i] & 0x7fffffffu)) b[i] |= 1u;
                if (op == 1) a[i] &= 0x7fffffffu;
                o[i] = 0xdeadbeefu;
            }
            if (!done) { a[0] = 0; a[1] = 0x80000000u; a[2] = 1; a[3] = 0x7f7fffffu; a[4] = 0xc2aea8f6u; a[5] = 0x41200001u; }
            nvk80_time t;
            uint32_t grid[3] = { (n + 255u) / 256u, 1, 1 };
            uint64_t args[5] = { pa, pb, po, n, (uint64_t)op };
            if (nvk80_upload(die, pa, a, n * 4u) || nvk80_upload(die, pb, b, n * 4u) || nvk80_upload(die, po, o, n * 4u) ||
                nvk80_launch(die, kern, grid, args, 5, &t) || nvk80_download(die, o, po, n * 4u))
                goto out;
            ns += t.kick_ns;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t w = cpu_op(op, a[i], b[i]);
                if (o[i] != w && !bad++) { fa = a[i]; fb = b[i]; fc = w; fg = o[i]; }
            }
            done += n;
        }
        efi_print_ascii("  ");
        efi_print_ascii(name[op]);
        say(": %llu of %llu bit-exact vs BootAI's CPU", done - bad, done, 0, 0);
        if (bad) say("; first: %08llx, %08llx: cpu %08llx die %08llx", fa, fb, fc, fg);
        say(" (%llu ms on the die)\r\n", ns / 1000000u, 0, 0, 0);
    }
out:
    nvk80_heap_release(die, mark);
    uefi_free(a);
    uefi_free(b);
    uefi_free(o);
}

/* ---- one layer, the whole model: the die beside a CPU copy of the loaded model ---- */

typedef struct { const char *name; uint64_t bad, first_t; uint32_t first_i, cpu, die; } cmp;

static float *g_buf;   /* a device buffer read back */

static void compare(cmp *c, nvk80_ptr p, const float *cpu, int n, uint64_t t) {
    if (nvk80_download(g_gq.die, g_buf, p, (uint64_t)n * 4u) != 0) { c->bad++; return; }
    for (int i = 0; i < n; i++)
        if (bits(g_buf[i]) != bits(cpu[i])) {
            if (!c->bad) { c->first_t = t; c->first_i = (uint32_t)i; c->cpu = bits(cpu[i]); c->die = bits(g_buf[i]); }
            c->bad++;
            return;
        }
}

static void report(const cmp *c, uint64_t tokens) {
    efi_print_ascii("    ");
    efi_print_ascii(c->name);
    if (!c->bad) { say(": bit-exact at all %llu tokens\r\n", tokens, 0, 0, 0); return; }
    say(": differs at %llu tokens; first token %llu [%llu]: cpu %08llx", c->bad, c->first_t, c->first_i, c->cpu);
    say(" die %08llx\r\n", c->die, 0, 0, 0);
}

/* a CPU copy of g_model with its own KV cache and workspace (layers: how many it runs) */
static int cpu_copy(ba_model *c, int layers) {
    *c = *g_model;
    c->config.n_layers = layers;
    c->position = 0;
    ba_kv_init(&c->kv, layers, g_model->kv.max_len, g_model->config.n_kv_heads, g_model->config.head_dim);
    ba_model_config wc = c->config;
    wc.max_seq_len = g_model->kv.max_len;
    ba_workspace_init(&c->ws, &wc);
    return c->kv.layers && c->ws.logits ? 0 : -1;
}

static void cpu_free(ba_model *c) {
    ba_kv_free(&c->kv);
    ba_workspace_free(&c->ws);
}

static int ready_model(int die) {
    if (!g_model) { efi_print_ascii("  gpu qwen: no model loaded (netload NAME)\r\n"); return -1; }
    if (!gq_ok(g_model) || g_gq.die != die) { efi_print_ascii("  gpu qwen: run gpu qwen N load first\r\n"); return -1; }
    return 0;
}

static void layer(int die, uint64_t T) {
    if (ready_model(die)) return;
    ba_model one, dev = *g_model;
    int kv = g_gq.kv_dim, big = g_gq.ffn > g_gq.q_dim ? g_gq.ffn : g_gq.q_dim;
    g_buf = uefi_malloc((uint64_t)(big > g_gq.vocab ? big : g_gq.vocab) * 4u);
    dev.ws.logits = uefi_malloc((uint64_t)g_gq.vocab * 4u);
    dev.position = 0;
    if (!g_buf || !dev.ws.logits || cpu_copy(&one, 1)) { efi_print_ascii("  gpu qwen layer: out of memory\r\n"); goto out; }
    gq_use(&dev);
    if (gq_graph(1, 1)) { efi_print_ascii("  gpu qwen layer: "); efi_print_ascii(g_gq_why); efi_print_ascii("\r\n"); goto out; }
    cmp c[9] = { { "q (after RoPE)", 0, 0, 0, 0, 0 }, { "K cache slot", 0, 0, 0, 0, 0 }, { "V cache slot", 0, 0, 0, 0, 0 },
                 { "attention out", 0, 0, 0, 0, 0 }, { "up", 0, 0, 0, 0, 0 }, { "silu(gate) * up", 0, 0, 0, 0, 0 },
                 { "x (after the layer)", 0, 0, 0, 0, 0 }, { "final norm", 0, 0, 0, 0, 0 }, { "logits", 0, 0, 0, 0, 0 } };
    uint64_t cpu_us = 0, die_us = 0, t;
    for (t = 0; t < T; t++) {
        int tok = (int)((t * 7919u + 13u) % (uint64_t)g_gq.vocab);
        uint64_t t0 = tsc();
        ba_qwen_forward(&one, tok);
        cpu_us += us_since(t0);
        t0 = tsc();
        if (gq_step(&dev, tok)) { efi_print_ascii("  gpu qwen layer: "); efi_print_ascii(g_gq_why); efi_print_ascii("\r\n"); break; }
        die_us += us_since(t0);
        const ba_kv_layer *L = &one.kv.layers[0];
        int slot = (L->cache_start + L->cache_len - 1) % L->max_len;
        compare(&c[0], g_gq.q, one.ws.q, g_gq.q_dim, t);
        compare(&c[1], g_gq.layer[0].kc + (nvk80_ptr)(slot * kv * 4), &L->k_cache[slot * kv], kv, t);
        compare(&c[2], g_gq.layer[0].vc + (nvk80_ptr)(slot * kv * 4), &L->v_cache[slot * kv], kv, t);
        compare(&c[3], g_gq.attn, one.ws.attn_out, g_gq.q_dim, t);
        compare(&c[4], g_gq.up, one.ws.ffn_up, g_gq.ffn, t);
        compare(&c[5], g_gq.gate, one.ws.ffn_gate, g_gq.ffn, t);
        compare(&c[6], g_gq.x, one.ws.x, g_gq.c, t);
        compare(&c[7], g_gq.ln, one.ws.ln_buf, g_gq.c, t);
        compare(&c[8], g_gq.logits, one.ws.logits, g_gq.vocab, t);
    }
    say("  gpu qwen layer: layer 0 + final norm + lm_head, %llu tokens (positions 0..%llu), die %llu:\r\n", t, t ? t - 1 : 0,
        (uint64_t)die, 0);
    for (int i = 0; i < 9; i++) report(&c[i], t);
    say("    cpu %llu us a token, die %llu us a token (one layer + head)\r\n", t ? cpu_us / t : 0, t ? die_us / t : 0, 0, 0);
    cpu_free(&one);
out:
    gq_use(g_model);
    gq_graph(g_gq.n_layers, 1);
    uefi_free(g_buf);
    uefi_free(dev.ws.logits);
    g_buf = 0;
}

static int argmax(const float *l, int n) {
    int m = 0;
    for (int i = 1; i < n; i++)
        if (l[i] > l[m]) m = i;
    return m;
}

static void check(int die, uint64_t T) {
    static const char prompt[] = "<|im_start|>system\nYou are a helpful assistant.<|im_end|>\n"
                                 "<|im_start|>user\nWhat is a GPU? Answer in two sentences.<|im_end|>\n<|im_start|>assistant\n";
    if (ready_model(die)) return;
    if (!g_tok) { efi_print_ascii("  gpu qwen check: no vocabulary loaded\r\n"); return; }
    ba_model cpu;
    int *tok = uefi_malloc(4096 * sizeof(int)), n = 0, same_tok = 1;
    char *text = uefi_malloc(8192);
    if (!tok || !text || cpu_copy(&cpu, g_model->config.n_layers)) { efi_print_ascii("  gpu qwen check: out of memory\r\n"); goto out; }
    n = ba_tokenizer_encode(g_tok, prompt, tok, 4096);
    if (T > (uint64_t)(4096 - (n > 0 ? n : 0))) T = (uint64_t)(4096 - (n > 0 ? n : 0));
    if (n <= 0) { efi_print_ascii("  gpu qwen check: the prompt did not encode\r\n"); goto out_cpu; }
    ba_model_reset(g_model);
    gq_use(g_model);
    uint64_t pre_cpu = 0, pre_die = 0, dec_cpu = 0, dec_die = 0, lbad = 0, first_bad = 0, steps = 0;
    uint64_t bad_n = 0, bad_j = 0, bad_c = 0, bad_d = 0;
    int tl = 0, total = n + (int)T, vocab = g_gq.vocab;
    for (int i = 0; i < total; i++) {
        int t = tok[i];
        uint64_t t0 = tsc();
        ba_qwen_forward(&cpu, t);
        uint64_t a = us_since(t0);
        t0 = tsc();
        if (gq_step(g_model, t)) { efi_print_ascii("  gpu qwen check: "); efi_print_ascii(g_gq_why); efi_print_ascii("\r\n"); break; }
        uint64_t b = us_since(t0);
        if (i < n) { pre_cpu += a; pre_die += b; } else { dec_cpu += a; dec_die += b; }
        steps++;
        int diff = 0, fj = -1;
        for (int j = 0; j < vocab; j++)
            if (bits(cpu.ws.logits[j]) != bits(g_model->ws.logits[j])) { if (fj < 0) fj = j; diff++; }
        if (diff && !lbad++) {
            first_bad = (uint64_t)i;
            bad_n = (uint64_t)diff;
            bad_j = (uint64_t)fj;
            bad_c = bits(cpu.ws.logits[fj]);
            bad_d = bits(g_model->ws.logits[fj]);
        }
        if (i + 1 >= n && i + 1 < total) {   /* the next token: greedy on each side */
            int c = argmax(cpu.ws.logits, vocab), d = argmax(g_model->ws.logits, vocab);
            if (c != d) same_tok = 0;
            tok[i + 1] = c;   /* on past an end of turn: T tokens, for long contexts */
        }
    }
    tl = ba_tokenizer_decode(g_tok, tok + n, total > n ? total - n : 0, text, 8191);
    text[tl > 0 ? tl : 0] = 0;
    uint64_t gen = total > n ? (uint64_t)(total - n) : 0;
    say("  gpu qwen check: die %llu, %llu prompt tokens + %llu greedy tokens, %llu steps\r\n", (uint64_t)die, (uint64_t)n, gen, steps);
    if (!lbad) say("    logits: bit-exact at all %llu steps\r\n", steps, 0, 0, 0);
    else say("    logits: differ at %llu of %llu steps (first at step %llu)\r\n", lbad, steps, first_bad, 0);
    if (lbad) say("      there: %llu of the logits differ, the first [%llu] cpu %08llx die %08llx\r\n", bad_n, bad_j, bad_c, bad_d);
    efi_print_ascii(same_tok ? "    tokens: identical (greedy, CPU and die)\r\n" : "    tokens: DIFFER\r\n");
    say("    prefill: cpu %llu ms, die %llu ms; decode: cpu %llu ms, die %llu ms\r\n", pre_cpu / 1000u, pre_die / 1000u,
        dec_cpu / 1000u, dec_die / 1000u);
    if (dec_cpu && dec_die && gen > 1)
        say("    decode tok/s x100: cpu %llu, die %llu\r\n", (gen - 1) * 100000000u / dec_cpu, (gen - 1) * 100000000u / dec_die, 0, 0);
    if (pre_cpu && pre_die)
        say("    prefill tok/s x100: cpu %llu, die %llu\r\n", (uint64_t)n * 100000000u / pre_cpu, (uint64_t)n * 100000000u / pre_die, 0, 0);
    efi_print_ascii("    text: ");
    efi_print_ascii(text);
    efi_print_ascii("\r\n");
    ba_model_reset(g_model);
out_cpu:
    cpu_free(&cpu);
out:
    uefi_free(tok);
    uefi_free(text);
}

/* ---- chat and /v1 on the die ---- */

static float *die_forward(ba_model *m, int token) {
    if (!gq_ok(m)) {
        efi_print_ascii("  gpu qwen: this model is not on the die; back to the CPU\r\n");
        ba_model_forward_hook = 0;
        return 0;
    }
    float *l = gq_forward(m, token);
    if (!l) {
        efi_print_ascii("  gpu qwen: ");
        efi_print_ascii(g_gq_why);
        efi_print_ascii("; back to the CPU\r\n");
        ba_model_forward_hook = 0;
    }
    return l;
}

static void prof(int die) {
    if (ready_model(die)) return;
    if (!g_gq.tokens) { efi_print_ascii("  gpu qwen prof: run a token first\r\n"); return; }
    static const int order[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    uint64_t ns[17] = { 0 }, by[17] = { 0 }, cnt[17] = { 0 }, all = 0, allb = 0;
    for (uint32_t i = 0; i < gq_nodes(); i++) {
        int k = gq_node_kind(i);
        uint64_t t = nvk80_graph_node_ns(die, g_gq.graph, i);
        ns[k] += t;
        by[k] += gq_node_bytes(i);
        cnt[k]++;
        all += t;
        allb += gq_node_bytes(i);
    }
    say("  gpu qwen prof: the last token, %llu launches, %llu us on the die (release to release), %llu MB moved\r\n",
        gq_nodes(), all / 1000u, allb >> 20, 0);
    for (unsigned j = 0; j < sizeof order / sizeof order[0]; j++) {
        int k = order[j];
        if (!cnt[k]) continue;
        uint32_t node = 0;
        for (uint32_t i = 0; i < gq_nodes(); i++) if (gq_node_kind(i) == k) { node = i; break; }
        efi_print_ascii("    ");
        efi_print_ascii(gq_node_name(node, 0));
        uint64_t mbs = ns[k] ? by[k] * 1000u / ns[k] : 0;
        say(": %llu x, %llu us, %llu.%02llu GB/s\r\n", cnt[k], ns[k] / 1000u, mbs / 1000u, (mbs % 1000u) / 10u);
    }
    if (g_gq.tokens)
        say("    host: %llu tokens, %llu us a graph run (kick to release)\r\n", g_gq.tokens, g_gq.run_ns / g_gq.tokens / 1000u, 0, 0);
}

static int num(const char **s, uint64_t *v) {
    const char *p = *s;
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return -1;
    *v = 0;
    while (*p >= '0' && *p <= '9') *v = *v * 10u + (uint64_t)(*p++ - '0');
    *s = p;
    return 0;
}

static int word(const char **s, const char *w) {
    const char *p = *s;
    while (*p == ' ') p++;
    int i = 0;
    while (w[i] && p[i] == w[i]) i++;
    if (w[i] || (p[i] && p[i] != ' ')) return 0;
    *s = p + i;
    return 1;
}

void ba_gpu_qwen(const char *args) {
    const char *p = args;
    uint64_t die, k;
    if (num(&p, &die) != 0 || die > 7) goto usage;
    if (nvk80_ready((int)die) != 0) return;
    int d = (int)die;
    if (word(&p, "math")) {
        if (num(&p, &k) != 0) k = 1u << 20;
        math(d, k);
    } else if (word(&p, "load")) {
        if (!g_model) { efi_print_ascii("  gpu qwen: no model loaded (netload NAME)\r\n"); return; }
        gq_no_bf16 = word(&p, "f32");
        uint64_t t0 = tsc();
        if (gq_load(d, g_model) != 0) { efi_print_ascii("  gpu qwen load: "); efi_print_ascii(g_gq_why); efi_print_ascii("\r\n"); return; }
        uint64_t ms = us_since(t0) / 1000u;
        say("  gpu qwen load: %llu layers, %llu MB of weights on die %llu in %llu ms", (uint64_t)g_gq.n_layers,
            g_gq.weight_bytes >> 20, die, ms);
        say(" (%llu MB of the heap); %llu launches a token; %llu matrices bf16, %llu f32\r\n", nvk80_heap_used(d) >> 20,
            gq_nodes(), g_gq.bf16_mats, g_gq.f32_mats);
    } else if (word(&p, "layer")) {
        if (num(&p, &k) != 0) k = 8;
        layer(d, k);
    } else if (word(&p, "check")) {
        if (num(&p, &k) != 0) k = 32;
        check(d, k);
    } else if (word(&p, "on")) {
        if (ready_model(d)) return;
        ba_model_reset(g_model);
        ba_model_forward_hook = die_forward;
        efi_print_ascii("  gpu qwen: chat, /v1 and the REPL now run on the die\r\n");
    } else if (word(&p, "off")) {
        ba_model_forward_hook = 0;
        if (g_model) ba_model_reset(g_model);
        efi_print_ascii("  gpu qwen: back on the CPU\r\n");
    } else if (word(&p, "verify")) {
        if (ready_model(d)) return;
        uint32_t t = 0, a = 0, b = 0;
        uint64_t off = 0, bad = gq_verify(&t, &off, &a, &b);
        say("  gpu qwen verify: %llu uploads read back, %llu words differ", gq_uploads(), bad, 0, 0);
        if (bad) say("; the first: upload %llu at +0x%llx, want %08llx got %08llx", t, off, a, b);
        efi_print_ascii("\r\n");
    } else if (word(&p, "prof")) {
        prof(d);
    } else if (!*p || word(&p, "status")) {
        efi_print_ascii(g_model && gq_ok(g_model) ? "  gpu qwen: model on the die" : "  gpu qwen: model not on the die");
        efi_print_ascii(ba_model_forward_hook ? "; forward on the die" : "; forward on the CPU");
        say("; %llu tokens run on the die\r\n", g_gq.tokens, 0, 0, 0);
    } else {
        goto usage;
    }
    return;
usage:
    efi_print_ascii("  gpu qwen N [math [K] | load | layer [T] | check [T] | on | off | prof]\r\n");
}
