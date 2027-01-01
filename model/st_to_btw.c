/*
 * st_to_btw.c — .btw (quant 4 = bf16) from a BF16 safetensors file + config.json, in memory.
 * Layout and key reading follow foundry's convert.c (fc_export_weights), so the file equals a
 * model_convert .btw except that the 16-bit weights stay bf16 (model_convert rounds to f16).
 * The safetensors header is read with the vendored Ingot parser (ingot_fs_open_buffer).
 */

#include "st_to_btw.h"
#include "third_party/ingot/ingot/core/ingot_safetensors.h"

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint32_t version, arch, quant, n_layers, n_embd, n_heads, n_kv_heads, head_dim, ffn_dim;
    uint32_t vocab_size;
    float    rope_theta, rms_eps;
    uint32_t max_seq_len, has_qk_norm, has_qkv_bias;
    uint8_t  reserved[64];
} st_btw_header;

_Static_assert(sizeof(st_btw_header) == 128, "btw header is 128 bytes");

/* ---- config.json ---- */

/* Value after "key": (the first such key), or 0 */
static const char *json_value(const char *json, int len, const char *key) {
    int kl = 0;
    while (key[kl]) kl++;
    for (int i = 0; i + kl + 2 <= len; i++) {
        if (json[i] != '"') continue;
        int j = 0;
        while (j < kl && json[i + 1 + j] == key[j]) j++;
        if (j < kl || json[i + 1 + kl] != '"') continue;
        int p = i + 2 + kl;
        while (p < len && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) p++;
        if (p >= len || json[p] != ':') continue;
        p++;
        while (p < len && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) p++;
        return p < len ? json + p : 0;
    }
    return 0;
}

/* Unsigned integer key; 0 if missing or not a number */
static int json_uint(const char *json, int len, const char *key, uint32_t *out) {
    const char *v = json_value(json, len, key);
    if (!v || *v < '0' || *v > '9') return 0;
    uint64_t n = 0;
    const char *end = json + len;
    while (v < end && *v >= '0' && *v <= '9') {
        n = n * 10 + (uint64_t)(*v++ - '0');
        if (n > 0x7fffffff) return 0;
    }
    *out = (uint32_t)n;
    return 1;
}

/* Decimal number ("1e-06", "1000000.0"); 0 if missing */
static int json_float(const char *json, int len, const char *key, float *out) {
    const char *v = json_value(json, len, key), *end = json + len;
    if (!v) return 0;
    int neg = 0, digits = 0, exp10 = 0;
    uint64_t mant = 0;
    if (v < end && (*v == '-' || *v == '+')) neg = *v++ == '-';
    for (int frac = 0; v < end; v++) {
        if (*v == '.' && !frac) { frac = 1; continue; }
        if (*v < '0' || *v > '9') break;
        digits++;
        if (mant < 100000000000000000ull) { mant = mant * 10 + (uint64_t)(*v - '0'); exp10 -= frac; }
        else if (!frac) exp10++;
    }
    if (!digits) return 0;
    if (v < end && (*v == 'e' || *v == 'E')) {
        v++;
        int eneg = 0, e = 0;
        if (v < end && (*v == '-' || *v == '+')) eneg = *v++ == '-';
        while (v < end && *v >= '0' && *v <= '9' && e < 400) e = e * 10 + (*v++ - '0');
        exp10 += eneg ? -e : e;
    }
    double x = (double)mant;
    for (; exp10 > 0; exp10--) x *= 10.0;
    for (; exp10 < 0; exp10++) x /= 10.0;
    *out = (float)(neg ? -x : x);
    return 1;
}

static int json_bool(const char *json, int len, const char *key, int dflt) {
    const char *v = json_value(json, len, key);
    if (!v) return dflt;
    return *v == 't' ? 1 : *v == 'f' ? 0 : dflt;
}

/* "model_type": its value starts with s */
static int json_str_starts(const char *json, int len, const char *key, const char *s) {
    const char *v = json_value(json, len, key), *end = json + len;
    if (!v || *v++ != '"') return 0;
    for (; *s; s++, v++)
        if (v >= end || *v != *s) return 0;
    return 1;
}

int ba_hf_config_parse(const char *json, int len, ba_hf_config *cfg) {
    ba_hf_config c = { 0 };
    if (json_str_starts(json, len, "model_type", "qwen3")) { c.arch = 0; c.has_qk_norm = 1; }
    else if (json_str_starts(json, len, "model_type", "qwen2")) { c.arch = 1; c.has_qkv_bias = 1; }
    else if (json_str_starts(json, len, "model_type", "llama") ||
             json_str_starts(json, len, "model_type", "mistral")) c.arch = 2;
    else return BA_ST_ERR_CONFIG;
    if (!json_uint(json, len, "num_hidden_layers", &c.n_layers) ||
        !json_uint(json, len, "hidden_size", &c.n_embd) ||
        !json_uint(json, len, "num_attention_heads", &c.n_heads) ||
        !json_uint(json, len, "intermediate_size", &c.ffn_dim) ||
        !json_uint(json, len, "vocab_size", &c.vocab_size))
        return BA_ST_ERR_CONFIG;
    if (!json_uint(json, len, "num_key_value_heads", &c.n_kv_heads)) c.n_kv_heads = c.n_heads;
    if (!json_uint(json, len, "max_position_embeddings", &c.max_seq_len)) c.max_seq_len = 4096;
    if (!json_float(json, len, "rope_theta", &c.rope_theta)) c.rope_theta = 10000.0f;
    if (!json_float(json, len, "rms_norm_eps", &c.rms_eps)) c.rms_eps = 1e-6f;
    c.tie_embed = (uint32_t)json_bool(json, len, "tie_word_embeddings", 1);
    if (!c.n_layers || c.n_layers > 1024 || !c.n_embd || c.n_embd > 65536 || !c.n_heads ||
        !c.n_kv_heads || c.n_kv_heads > c.n_heads || c.n_heads % c.n_kv_heads ||
        !c.ffn_dim || c.ffn_dim > 1u << 20 || !c.vocab_size || c.vocab_size > 1u << 22)
        return BA_ST_ERR_CONFIG;
    if (!json_uint(json, len, "head_dim", &c.head_dim)) {
        if (c.n_embd % c.n_heads) return BA_ST_ERR_CONFIG;
        c.head_dim = c.n_embd / c.n_heads;
    }
    if (!c.head_dim || c.head_dim > 1024) return BA_ST_ERR_CONFIG;
    *cfg = c;
    return BA_ST_OK;
}

/* ---- .btw ---- */

uint64_t ba_btw_size(const ba_hf_config *c) {
    uint64_t e = c->n_embd, q = (uint64_t)c->n_heads * c->head_dim;
    uint64_t kv = (uint64_t)c->n_kv_heads * c->head_dim, f = c->ffn_dim, v = c->vocab_size;
    uint64_t layer = 4 * e                                  /* input_layernorm (f32) */
                   + 2 * (q * e + 2 * kv * e + e * q)       /* q, k, v, o (bf16) */
                   + (c->has_qk_norm ? 8 * (uint64_t)c->head_dim : 0)
                   + (c->has_qkv_bias ? 4 * (q + 2 * kv) : 0)
                   + 4 * e                                  /* post_attention_layernorm */
                   + 2 * 3 * f * e;                         /* gate, up, down (bf16) */
    return sizeof(st_btw_header) + 2 * v * e + layer * c->n_layers + 4 * e + (c->tie_embed ? 0 : 2 * v * e);
}

typedef struct {
    ingot_fs_file *f;
    const uint8_t *data;      /* tensor data section */
    uint64_t       data_len;
    uint8_t       *out, *end;
    const char    *prefix;
    char           name[160];
} st_job;

static void name_set(st_job *j, const char *a, int layer, const char *b) {
    int n = 0;
    for (const char *s = j->prefix; *s && n < 150; s++) j->name[n++] = *s;
    for (const char *s = a; *s && n < 150; s++) j->name[n++] = *s;
    if (layer >= 0) {
        char t[12];
        int k = 0;
        unsigned v = (unsigned)layer;
        do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (k && n < 150) j->name[n++] = t[--k];
        for (const char *s = b; *s && n < 159; s++) j->name[n++] = *s;
    }
    j->name[n] = 0;
}

/*
 * Copy tensor j->name (shape rows x cols; cols 0 = 1-D) to the output: as bf16 (half != 0,
 * BF16 only) or widened to f32 (BF16 or F32 source).
 */
static int put(st_job *j, uint64_t rows, uint64_t cols, int half) {
    ingot_fs_tensor_info *t = ingot_fs_get_info(j->f, j->name);
    if (!t) return BA_ST_ERR_TENSOR;
    uint64_t n = cols ? rows * cols : rows;
    int ok = cols ? t->ndim == 2 && (uint64_t)t->shape[0] == rows && (uint64_t)t->shape[1] == cols
                  : t->ndim == 1 && (uint64_t)t->shape[0] == rows;
    int bf16 = t->dtype == INGOT_FS_DTYPE_BF16, f32 = t->dtype == INGOT_FS_DTYPE_F32;
    ok = ok && (bf16 || (f32 && !half)) && t->data_size == n * (bf16 ? 2 : 4) &&
         t->data_offset <= j->data_len && t->data_size <= j->data_len - t->data_offset;
    const uint8_t *src = j->data + t->data_offset;
    ingot_fs_free_info(t);
    if (!ok) return BA_ST_ERR_TENSOR;
    uint64_t need = n * (half ? 2 : 4);
    if ((uint64_t)(j->end - j->out) < need) return BA_ST_ERR_SPACE;
    if (half || f32) {
        for (uint64_t i = 0; i < need; i++) j->out[i] = src[i];
    } else {
        for (uint64_t i = 0; i < n; i++) {   /* bf16 -> f32: the bf16 is the high half */
            j->out[4 * i] = 0;
            j->out[4 * i + 1] = 0;
            j->out[4 * i + 2] = src[2 * i];
            j->out[4 * i + 3] = src[2 * i + 1];
        }
    }
    j->out += need;
    return BA_ST_OK;
}

int ba_st_to_btw(const void *st, uint64_t st_size, const ba_hf_config *c,
                 void *dst, uint64_t dst_size, const char **bad) {
    static char bad_name[160];
    bad_name[0] = 0;
    if (bad) *bad = bad_name;
    const uint8_t *b = st;
    if (st_size < 8) return BA_ST_ERR_FILE;
    uint64_t hl = 0;
    for (int i = 7; i >= 0; i--) hl = (hl << 8) | b[i];
    if (hl > st_size - 8) return BA_ST_ERR_FILE;
    uint64_t size = ba_btw_size(c);
    if (dst_size < size) return BA_ST_ERR_SPACE;

    st_job j = { 0 };
    j.f = ingot_fs_open_buffer(st, (size_t)st_size);
    if (!j.f) return BA_ST_ERR_FILE;
    j.data = b + 8 + hl;
    j.data_len = st_size - 8 - hl;
    j.out = dst;
    j.end = j.out + size;
    j.prefix = ingot_fs_has_tensor(j.f, "model.embed_tokens.weight") ? "model." : "";

    st_btw_header *h = dst;
    uint8_t *hb = dst;
    for (unsigned i = 0; i < sizeof(*h); i++) hb[i] = 0;
    h->magic[0] = 'B'; h->magic[1] = 'T'; h->magic[2] = 'A'; h->magic[3] = 'I';
    h->version = 1;
    h->arch = c->arch;
    h->quant = BA_BTW_QUANT_BF16;
    h->n_layers = c->n_layers;
    h->n_embd = c->n_embd;
    h->n_heads = c->n_heads;
    h->n_kv_heads = c->n_kv_heads;
    h->head_dim = c->head_dim;
    h->ffn_dim = c->ffn_dim;
    h->vocab_size = c->vocab_size;
    h->rope_theta = c->rope_theta;
    h->rms_eps = c->rms_eps;
    h->max_seq_len = c->max_seq_len;
    h->has_qk_norm = c->has_qk_norm;
    h->has_qkv_bias = c->has_qkv_bias;
    j.out += sizeof(*h);

    uint64_t e = c->n_embd, q = (uint64_t)c->n_heads * c->head_dim;
    uint64_t kv = (uint64_t)c->n_kv_heads * c->head_dim, f = c->ffn_dim;
    int rc;
#define PUT(a, l, s, rows, cols, half) \
    do { name_set(&j, a, l, s); if ((rc = put(&j, rows, cols, half)) != BA_ST_OK) goto out; } while (0)
    PUT("embed_tokens.weight", -1, "", c->vocab_size, e, 1);
    for (int i = 0; i < (int)c->n_layers; i++) {
        PUT("layers.", i, ".input_layernorm.weight", e, 0, 0);
        PUT("layers.", i, ".self_attn.q_proj.weight", q, e, 1);
        PUT("layers.", i, ".self_attn.k_proj.weight", kv, e, 1);
        PUT("layers.", i, ".self_attn.v_proj.weight", kv, e, 1);
        PUT("layers.", i, ".self_attn.o_proj.weight", e, q, 1);
        if (c->has_qk_norm) {
            PUT("layers.", i, ".self_attn.q_norm.weight", c->head_dim, 0, 0);
            PUT("layers.", i, ".self_attn.k_norm.weight", c->head_dim, 0, 0);
        }
        if (c->has_qkv_bias) {
            PUT("layers.", i, ".self_attn.q_proj.bias", q, 0, 0);
            PUT("layers.", i, ".self_attn.k_proj.bias", kv, 0, 0);
            PUT("layers.", i, ".self_attn.v_proj.bias", kv, 0, 0);
        }
        PUT("layers.", i, ".post_attention_layernorm.weight", e, 0, 0);
        PUT("layers.", i, ".mlp.gate_proj.weight", f, e, 1);
        PUT("layers.", i, ".mlp.up_proj.weight", f, e, 1);
        PUT("layers.", i, ".mlp.down_proj.weight", e, f, 1);
    }
    PUT("norm.weight", -1, "", e, 0, 0);
    if (!c->tie_embed) {
        j.prefix = "";
        PUT("lm_head.weight", -1, "", c->vocab_size, e, 1);
    }
#undef PUT
    rc = j.out == j.end ? BA_ST_OK : BA_ST_ERR_SPACE;
out:
    if (rc != BA_ST_OK) {
        int i = 0;
        for (; i < (int)sizeof(bad_name) - 1 && j.name[i]; i++) bad_name[i] = j.name[i];
        bad_name[i] = 0;
    }
    ingot_fs_close(j.f);
    return rc;
}

const char *ba_st_strerror(int rc) {
    switch (rc) {
    case BA_ST_OK:         return "ok";
    case BA_ST_ERR_CONFIG: return "config.json: missing key or unsupported model_type";
    case BA_ST_ERR_FILE:   return "not a safetensors file";
    case BA_ST_ERR_TENSOR: return "tensor missing or wrong dtype/shape";
    case BA_ST_ERR_SPACE:  return "layout size mismatch";
    case BA_ST_ERR_NOMEM:  return "out of memory";
    }
    return "error";
}
