/*
 * test_ingot.c — host tests for the .ingot load path: the vendored Ingot decoder behind
 * ba_ingot_decode (model/ingot_decode.c) and the bf16 .btw layout (model/st_to_btw.c).
 *
 *   test_ingot FIXTURE.ingot TINY_DIR
 *       the committed fixture decodes to TINY_DIR/model.safetensors (gen_tiny) byte for byte,
 *       fed in odd-sized pieces; flipped and cut .ingot files fail; config + layout checks.
 *   test_ingot --model DIR SHA256
 *       a real model: DIR/model.safetensors.ingot decodes to a file with SHA256; its bf16 .btw
 *       matches DIR/ref.btw (foundry model_convert, f16) weight for weight after model_convert's
 *       own bf16 -> f16 step, and bit for bit in the f32 parts. Prints decode MB/s (one thread).
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "model/ingot_decode.h"
#include "model/st_to_btw.h"
#include "efi/ba_sha256.h"

static int fails, checks;

#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t *slurp(const char *path, uint64_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { perror(path); exit(2); }
    fclose(f);
    b[n] = 0;
    *size = (uint64_t)n;
    return b;
}

/* Read callback over a memory buffer, in pieces of varying size (as a download arrives) */
typedef struct {
    const uint8_t *buf;
    uint64_t size, pos, limit;   /* limit: pretend the input ends here (a cut download) */
    uint32_t step;
} mem_feed;

static int feed(void *ctx, void *buf, size_t n, size_t *got) {
    mem_feed *m = ctx;
    uint64_t end = m->limit < m->size ? m->limit : m->size;
    m->step = m->step * 1103515245u + 12345u;
    size_t piece = 1 + (m->step >> 8) % 4099;
    if (piece > n) piece = n;
    if (piece > end - m->pos) piece = (size_t)(end - m->pos);
    memcpy(buf, m->buf + m->pos, piece);
    m->pos += piece;
    *got = piece;
    return 0;
}

static int progress_calls, g_threads = 1;
static uint64_t progress_done, progress_total;
static void on_progress(void *ctx, uint64_t done, uint64_t total) {
    (void)ctx;
    progress_done = done;
    progress_total = total;
    progress_calls++;
}

static int decode(const uint8_t *ing, uint64_t isize, uint64_t limit, uint8_t *out, uint64_t cap,
                  ba_ingot_result *r) {
    mem_feed m = { ing, isize, 0, limit, 7 };
    return ba_ingot_decode(feed, &m, on_progress, 0, g_threads, out, cap, r);
}

static void hex(const uint8_t *h, char *s) {
    for (int i = 0; i < 32; i++) sprintf(s + 2 * i, "%02x", h[i]);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* ---- the committed fixture ---- */

static void test_fixture(const char *fixture, const char *dir) {
    char path[512];
    uint64_t isize, ssize, csize;
    uint8_t *ing = slurp(fixture, &isize);
    snprintf(path, sizeof(path), "%s/model.safetensors", dir);
    uint8_t *src = slurp(path, &ssize);
    snprintf(path, sizeof(path), "%s/config.json", dir);
    char *cfgj = (char *)slurp(path, &csize);
    uint8_t want[32];
    ba_sha256(src, ssize, want);

    uint8_t *out = malloc(ssize);
    ba_ingot_result r;
    memset(out, 0xa5, ssize);
    int rc = decode(ing, isize, UINT64_MAX, out, ssize, &r);
    CHECK(rc == 0, "decode: %s", ba_ingot_strerror(rc));
    CHECK(r.size == ssize && !memcmp(out, src, ssize), "decoded bytes differ from gen_tiny's file");
    CHECK(!memcmp(r.sha256, want, 32), "result sha256 is not the source's");
    CHECK(progress_calls > 0, "no progress callback");
    CHECK(progress_done == ssize && progress_total == ssize, "progress did not end at the size");

    /* Two threads (the file SHA-256 on an output thread, as on an AP): the same bytes */
    g_threads = 2;
    memset(out, 0xa5, ssize);
    rc = decode(ing, isize, UINT64_MAX, out, ssize, &r);
    CHECK(rc == 0 && !memcmp(out, src, ssize) && !memcmp(r.sha256, want, 32),
          "two threads: %s", rc ? ba_ingot_strerror(rc) : "other bytes");
    g_threads = 1;

    /* A wrong size (the manifest disagrees with the file) fails */
    rc = decode(ing, isize, UINT64_MAX, out, ssize - 2, &r);
    CHECK(rc != 0, "decode into a short buffer succeeded");

    /* A cut download fails at every cut */
    for (uint64_t cut = 0; cut < isize; cut += isize / 7 + 1) {
        rc = decode(ing, isize, cut, out, ssize, &r);
        CHECK(rc != 0, "input cut at %llu of %llu decoded", (unsigned long long)cut,
              (unsigned long long)isize);
    }

    /* A flipped byte anywhere never yields different weights with rc 0; in a payload it fails */
    uint8_t *bad = malloc(isize);
    int failed = 0, tried = 0;
    for (uint64_t at = 0; at < isize; at += 97) {
        memcpy(bad, ing, isize);
        bad[at] ^= 0x10;
        memset(out, 0, ssize);
        rc = decode(bad, isize, UINT64_MAX, out, ssize, &r);
        tried++;
        if (rc) failed++;
        CHECK(rc != 0 || !memcmp(out, src, ssize), "flip at %llu decoded to other bytes with rc 0",
              (unsigned long long)at);
    }
    memcpy(bad, ing, isize);
    bad[isize / 2] ^= 0x01;                          /* inside the tensor payloads */
    rc = decode(bad, isize, UINT64_MAX, out, ssize, &r);
    CHECK(rc != 0, "flip in the payloads (byte %llu) decoded", (unsigned long long)(isize / 2));
    printf("  flips: %d of %d positions fail the decode\n", failed, tried);
    free(bad);

    /* config.json */
    ba_hf_config c;
    rc = ba_hf_config_parse(cfgj, (int)csize, &c);
    CHECK(rc == BA_ST_OK, "config parse %d", rc);
    CHECK(c.arch == 1 && c.n_layers == 2 && c.n_embd == 32 && c.n_heads == 2 && c.n_kv_heads == 1 &&
          c.head_dim == 16 && c.ffn_dim == 64 && c.vocab_size == 128 && c.max_seq_len == 512 &&
          c.has_qkv_bias == 1 && c.has_qk_norm == 0 && c.tie_embed == 1,
          "config fields (arch %u layers %u embd %u heads %u/%u hd %u ffn %u vocab %u)", c.arch,
          c.n_layers, c.n_embd, c.n_heads, c.n_kv_heads, c.head_dim, c.ffn_dim, c.vocab_size);
    CHECK(c.rope_theta == 1000000.0f && c.rms_eps == 1e-6f, "rope %g eps %g", c.rope_theta, c.rms_eps);
    ba_hf_config cx;
    CHECK(ba_hf_config_parse("{\"model_type\": \"gpt2\", \"hidden_size\": 8}", 40, &cx) == BA_ST_ERR_CONFIG,
          "unknown model_type accepted");

    /* .btw layout */
    uint64_t bsize = ba_btw_size(&c);
    /* header + embed + 2 x (norm, q, k, v, o, 3 biases, norm, gate, up, down) + norm */
    uint64_t expect = 128 + 2 * 128 * 32 +
                      2 * (4 * 32 + 2 * (32 * 32 + 16 * 32 + 16 * 32 + 32 * 32) + 4 * (32 + 16 + 16) +
                           4 * 32 + 2 * 3 * 64 * 32) + 4 * 32;
    CHECK(bsize == expect, "btw size %llu, want %llu", (unsigned long long)bsize, (unsigned long long)expect);
    uint8_t *btw = malloc(bsize + 16);
    const char *badname = "";
    memcpy(out, src, ssize);
    rc = ba_st_to_btw(out, ssize, &c, btw, bsize, &badname);
    CHECK(rc == BA_ST_OK, "st_to_btw: %s %s", ba_st_strerror(rc), badname);
    CHECK(!memcmp(btw, "BTAI", 4) && rd32(btw + 4) == 1 && rd32(btw + 8) == 1 && rd32(btw + 12) == 4 &&
          rd32(btw + 16) == 2 && rd32(btw + 20) == 32 && rd32(btw + 40) == 128 && rd32(btw + 60) == 1,
          "btw header");
    /* embed = the safetensors bytes of model.embed_tokens.weight (first tensor, data offset 0) */
    uint64_t hl = 0;
    for (int i = 7; i >= 0; i--) hl = hl << 8 | src[i];
    const uint8_t *data = src + 8 + hl;
    CHECK(!memcmp(btw + 128, data, 2 * 128 * 32), "embed is not copied as is");
    /* layer 0 input_layernorm: f32 = bf16 << 16, exact. gen_tiny order: embed, then layer 0's
     * input_layernorm right after it in the data section */
    const uint8_t *ln = btw + 128 + 2 * 128 * 32, *lnsrc = data + 2 * 128 * 32;
    int exact = 1;
    for (int i = 0; i < 32; i++)
        exact &= ln[4 * i] == 0 && ln[4 * i + 1] == 0 && ln[4 * i + 2] == lnsrc[2 * i] &&
                 ln[4 * i + 3] == lnsrc[2 * i + 1];
    CHECK(exact, "input_layernorm not widened bf16 -> f32 exactly");

    /* refusals */
    ba_hf_config wrong = c;
    wrong.ffn_dim = 65;
    uint8_t *btw2 = malloc(ba_btw_size(&wrong));
    rc = ba_st_to_btw(src, ssize, &wrong, btw2, ba_btw_size(&wrong), &badname);
    CHECK(rc == BA_ST_ERR_TENSOR && strstr(badname, "mlp.gate_proj"), "wrong shape: rc %d (%s)", rc, badname);
    free(btw2);
    wrong = c;
    wrong.n_layers = 3;
    btw2 = malloc(ba_btw_size(&wrong));
    rc = ba_st_to_btw(src, ssize, &wrong, btw2, ba_btw_size(&wrong), &badname);
    CHECK(rc == BA_ST_ERR_TENSOR && !strcmp(badname, "model.layers.2.input_layernorm.weight"),
          "missing layer: rc %d (%s)", rc, badname);
    free(btw2);
    rc = ba_st_to_btw(src, ssize, &c, btw, bsize - 1, &badname);
    CHECK(rc == BA_ST_ERR_SPACE, "short dst: rc %d", rc);
    rc = ba_st_to_btw(src, 20, &c, btw, bsize, &badname);
    CHECK(rc == BA_ST_ERR_FILE || rc == BA_ST_ERR_TENSOR, "cut safetensors: rc %d", rc);

    free(btw);
    free(out);
    free(src);
    free(ing);
    free(cfgj);
}

/* ---- a real model against foundry model_convert's .btw ---- */

/* model_convert's bf16 -> f16 (foundry convert.c bf16_to_f16: truncate, flush small to zero) */
static uint16_t mc_bf16_to_f16(uint16_t b) {
    uint32_t fbits = (uint32_t)b << 16;
    uint32_t sign = (fbits >> 16) & 0x8000;
    int32_t exp = (int32_t)((fbits >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = (fbits >> 13) & 0x3FF;
    if (exp <= 0) return (uint16_t)sign;
    if (exp >= 31) return (uint16_t)(sign | 0x7C00);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | mant);
}

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static int test_model(const char *dir, const char *want_hex) {
    char path[512];
    uint64_t isize, csize, rsize;
    snprintf(path, sizeof(path), "%s/model.safetensors.ingot", dir);
    uint8_t *ing = slurp(path, &isize);
    snprintf(path, sizeof(path), "%s/config.json", dir);
    char *cfgj = (char *)slurp(path, &csize);
    ba_hf_config c;
    int rc = ba_hf_config_parse(cfgj, (int)csize, &c);
    CHECK(rc == BA_ST_OK, "config.json: %s", ba_st_strerror(rc));
    if (rc) return 1;

    /* size of the original (the manifest's model.safetensors line), in DIR/model.safetensors.size */
    uint64_t cap = 0;
    snprintf(path, sizeof(path), "%s/model.safetensors.size", dir);
    FILE *sf = fopen(path, "r");
    if (!sf || fscanf(sf, "%llu", (unsigned long long *)&cap) != 1) { perror(path); return 2; }
    fclose(sf);
    uint8_t *out = malloc(cap);
    ba_ingot_result r;
    double t0 = now_s();
    rc = decode(ing, isize, UINT64_MAX, out, cap, &r);
    double dt = now_s() - t0;
    CHECK(rc == 0, "decode: %s", ba_ingot_strerror(rc));
    if (rc) return 1;
    char got[65];
    hex(r.sha256, got);
    CHECK(!strcmp(got, want_hex), "rebuilt sha256 %s, want %s", got, want_hex);
    uint8_t mine[32];
    ba_sha256(out, r.size, mine);
    CHECK(!memcmp(mine, r.sha256, 32), "ba_sha256 of the rebuilt file differs from Ingot's");
    printf("  decode: %.1f MB in %.2f s = %.1f MB/s (one thread), .ingot %.1f MB (%.3f of source), "
           "held %.1f MB\n", r.size / 1048576.0, dt, r.size / 1048576.0 / dt, isize / 1048576.0,
           (double)isize / r.size, r.held_peak / 1048576.0);

    uint64_t bsize = ba_btw_size(&c);
    uint8_t *btw = malloc(bsize);
    const char *bad = "";
    t0 = now_s();
    rc = ba_st_to_btw(out, r.size, &c, btw, bsize, &bad);
    printf("  bf16 layout: %.1f MB in %.2f s\n", bsize / 1048576.0, now_s() - t0);
    CHECK(rc == BA_ST_OK, "st_to_btw: %s %s", ba_st_strerror(rc), bad);
    free(out);
    free(ing);
    if (rc) return 1;

    snprintf(path, sizeof(path), "%s/ref.btw", dir);
    uint8_t *ref = slurp(path, &rsize);
    CHECK(rsize == bsize, "ref.btw %llu bytes, ours %llu", (unsigned long long)rsize, (unsigned long long)bsize);
    /* header: equal except quant (1 = f16 there, 4 = bf16 here) */
    CHECK(rd32(ref + 12) == 1 && rd32(btw + 12) == 4, "quant fields");
    int hdr_same = !memcmp(ref, btw, 12) && !memcmp(ref + 16, btw + 16, 128 - 16);
    CHECK(hdr_same, "btw header differs from model_convert's");

    /* walk the layout: 16-bit weights compared through model_convert's rounding, f32 exactly */
    uint64_t e = c.n_embd, q = (uint64_t)c.n_heads * c.head_dim, kv = (uint64_t)c.n_kv_heads * c.head_dim;
    uint64_t f = c.ffn_dim, at = 128, halves = 0, f32s = 0, half_bad = 0, f32_bad = 0;
#define HALF(n) do { for (uint64_t i = 0; i < (n); i++, at += 2) { \
        uint16_t b = (uint16_t)(btw[at] | btw[at + 1] << 8), h = (uint16_t)(ref[at] | ref[at + 1] << 8); \
        half_bad += mc_bf16_to_f16(b) != h; halves++; } } while (0)
#define F32(n) do { f32_bad += memcmp(btw + at, ref + at, 4 * (n)) != 0; f32s += (n); at += 4 * (n); } while (0)
    HALF((uint64_t)c.vocab_size * e);
    for (uint32_t l = 0; l < c.n_layers && at <= bsize; l++) {
        F32(e);
        HALF(q * e); HALF(kv * e); HALF(kv * e); HALF(e * q);
        if (c.has_qk_norm) { F32(c.head_dim); F32(c.head_dim); }
        if (c.has_qkv_bias) { F32(q); F32(kv); F32(kv); }
        F32(e);
        HALF(f * e); HALF(f * e); HALF(e * f);
    }
    F32(e);
    if (!c.tie_embed) HALF((uint64_t)c.vocab_size * e);
#undef HALF
#undef F32
    CHECK(at == bsize, "walk ended at %llu of %llu", (unsigned long long)at, (unsigned long long)bsize);
    CHECK(half_bad == 0, "%llu of %llu 16-bit weights differ from model_convert's f16",
          (unsigned long long)half_bad, (unsigned long long)halves);
    CHECK(f32_bad == 0, "%llu f32 segments differ", (unsigned long long)f32_bad);
    printf("  vs model_convert .btw: %llu 16-bit weights and %llu f32 values match\n",
           (unsigned long long)halves, (unsigned long long)f32s);
    free(ref);
    free(btw);
    free(cfgj);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "--model")) {
        test_model(argv[2], argv[3]);
    } else if (argc == 3) {
        test_fixture(argv[1], argv[2]);
    } else {
        fprintf(stderr, "usage: test_ingot FIXTURE.ingot TINY_DIR | --model DIR SHA256\n");
        return 2;
    }
    printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "ok", checks, fails);
    return fails ? 1 : 0;
}
