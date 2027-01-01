/*
 * gen_tiny.c — writes a tiny Qwen2-shaped model, the same bytes every run:
 *   DIR/model.safetensors (BF16 weights, "model." names, tied embedding) and DIR/config.json.
 * test/host/ingot/tiny.safetensors.ingot is this file encoded with Ingot (README.md), so the
 * host test can check that decoding it gives these bytes back.
 *
 *   gen_tiny DIR
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define V 128
#define E 32
#define HEADS 2
#define KV 1
#define HD 16
#define FFN 64
#define LAYERS 2

static uint64_t rng = 0x9e3779b97f4a7c15ull;

static uint32_t next32(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

/* bf16 of a value near center with spread (sum of 4 uniforms: roughly normal) */
static uint16_t bf16_near(float center, float spread) {
    float u = 0;
    for (int i = 0; i < 4; i++) u += (float)(next32() & 0xffff) / 65535.0f - 0.5f;
    float v = center + spread * u;
    uint32_t b;
    memcpy(&b, &v, 4);
    b += 0x7fff + ((b >> 16) & 1);      /* round to nearest even */
    return (uint16_t)(b >> 16);
}

typedef struct {
    char name[96];
    int64_t rows, cols;   /* cols 0: 1-D */
    float center, spread;
} tensor;

static tensor T[64];
static int NT;

static void add(const char *name, int64_t rows, int64_t cols, float center, float spread) {
    tensor *t = &T[NT++];
    snprintf(t->name, sizeof(t->name), "%s", name);
    t->rows = rows;
    t->cols = cols;
    t->center = center;
    t->spread = spread;
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: gen_tiny DIR\n"); return 2; }
    char n[96];
    add("model.embed_tokens.weight", V, E, 0, 0.08f);
    for (int l = 0; l < LAYERS; l++) {
        static const struct { const char *k; int64_t r, c; float m, s; } L[] = {
            { "input_layernorm.weight", E, 0, 1.0f, 0.2f },
            { "mlp.down_proj.weight", E, FFN, 0, 0.05f },
            { "mlp.gate_proj.weight", FFN, E, 0, 0.05f },
            { "mlp.up_proj.weight", FFN, E, 0, 0.05f },
            { "post_attention_layernorm.weight", E, 0, 1.0f, 0.2f },
            { "self_attn.k_proj.bias", KV * HD, 0, 0, 0.1f },
            { "self_attn.k_proj.weight", KV * HD, E, 0, 0.05f },
            { "self_attn.o_proj.weight", E, HEADS * HD, 0, 0.05f },
            { "self_attn.q_proj.bias", HEADS * HD, 0, 0, 0.1f },
            { "self_attn.q_proj.weight", HEADS * HD, E, 0, 0.05f },
            { "self_attn.v_proj.bias", KV * HD, 0, 0, 0.1f },
            { "self_attn.v_proj.weight", KV * HD, E, 0, 0.05f },
        };
        for (unsigned i = 0; i < sizeof(L) / sizeof(L[0]); i++) {
            snprintf(n, sizeof(n), "model.layers.%d.%s", l, L[i].k);
            add(n, L[i].r, L[i].c, L[i].m, L[i].s);
        }
    }
    add("model.norm.weight", E, 0, 1.0f, 0.2f);

    /* header JSON, padded with spaces to a multiple of 8 */
    static char hdr[16384];
    int h = snprintf(hdr, sizeof(hdr), "{\"__metadata__\":{\"format\":\"pt\"}");
    uint64_t off = 0;
    for (int i = 0; i < NT; i++) {
        uint64_t bytes = (uint64_t)T[i].rows * (T[i].cols ? T[i].cols : 1) * 2;
        if (T[i].cols)
            h += snprintf(hdr + h, sizeof(hdr) - h, ",\"%s\":{\"dtype\":\"BF16\",\"shape\":[%lld,%lld],"
                          "\"data_offsets\":[%llu,%llu]}", T[i].name, (long long)T[i].rows,
                          (long long)T[i].cols, (unsigned long long)off, (unsigned long long)(off + bytes));
        else
            h += snprintf(hdr + h, sizeof(hdr) - h, ",\"%s\":{\"dtype\":\"BF16\",\"shape\":[%lld],"
                          "\"data_offsets\":[%llu,%llu]}", T[i].name, (long long)T[i].rows,
                          (unsigned long long)off, (unsigned long long)(off + bytes));
        off += bytes;
    }
    h += snprintf(hdr + h, sizeof(hdr) - h, "}");
    while (h % 8) hdr[h++] = ' ';

    char path[512];
    snprintf(path, sizeof(path), "%s/model.safetensors", argv[1]);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 1; }
    uint8_t len8[8];
    for (int i = 0; i < 8; i++) len8[i] = (uint8_t)((uint64_t)h >> (8 * i));
    fwrite(len8, 1, 8, f);
    fwrite(hdr, 1, (size_t)h, f);
    for (int i = 0; i < NT; i++) {
        int64_t count = T[i].rows * (T[i].cols ? T[i].cols : 1);
        for (int64_t k = 0; k < count; k++) {
            uint16_t b = bf16_near(T[i].center, T[i].spread);
            uint8_t le[2] = { (uint8_t)b, (uint8_t)(b >> 8) };
            fwrite(le, 1, 2, f);
        }
    }
    if (fclose(f)) { perror(path); return 1; }

    snprintf(path, sizeof(path), "%s/config.json", argv[1]);
    f = fopen(path, "w");
    if (!f) { perror(path); return 1; }
    fprintf(f, "{\n  \"architectures\": [\"Qwen2ForCausalLM\"],\n  \"hidden_size\": %d,\n"
               "  \"intermediate_size\": %d,\n  \"max_position_embeddings\": 512,\n"
               "  \"model_type\": \"qwen2\",\n  \"num_attention_heads\": %d,\n"
               "  \"num_hidden_layers\": %d,\n  \"num_key_value_heads\": %d,\n"
               "  \"rms_norm_eps\": 1e-06,\n  \"rope_theta\": 1000000.0,\n"
               "  \"tie_word_embeddings\": true,\n  \"torch_dtype\": \"bfloat16\",\n"
               "  \"vocab_size\": %d\n}\n", E, FFN, HEADS, LAYERS, KV, V);
    return fclose(f) ? 1 : 0;
}
