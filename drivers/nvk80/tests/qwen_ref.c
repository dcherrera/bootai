/*
 * qwen_ref.c — model/qwen2.c's forward pass, scalar (qwen_ref.h)
 */

#include "qwen_ref.h"
#include "fmath_ref.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef volatile float vf;

/* fast_rms_norm: two SSE accumulators (8 lanes), sse_hsum, the scalar tail */
static void rms(const float *x, const float *w, float *out, int n, float eps) {
    vf acc[8];
    for (int l = 0; l < 8; l++) acc[l] = 0.0f;
    int i = 0;
    for (; i + 7 < n; i += 8)
        for (int l = 0; l < 8; l++) {
            vf p = x[i + l] * x[i + l];
            acc[l] = acc[l] + p;
        }
    vf t[4];
    for (int l = 0; l < 4; l++) t[l] = acc[l] + acc[4 + l];
    vf a = t[0] + t[2], b = t[1] + t[3];
    vf sum = a + b;
    for (; i < n; i++) {
        vf p = x[i] * x[i];
        sum = sum + p;
    }
    vf mean = sum / (float)n;
    vf me = mean + eps;
    vf rt = sqrtf(me);
    vf scale = 1.0f / rt;
    for (i = 0; i < n; i++) {
        vf xs = x[i] * scale;
        out[i] = xs * w[i];
    }
}

/* rms_norm_per_head: serial sums */
static void rms_head(float *vec, const float *w, int heads, int hd, float eps) {
    for (int h = 0; h < heads; h++) {
        float *v = &vec[h * hd];
        vf sum = 0.0f;
        for (int i = 0; i < hd; i++) {
            vf p = v[i] * v[i];
            sum = sum + p;
        }
        vf mean = sum / (float)hd;
        vf me = mean + eps;
        vf rt = sqrtf(me);
        vf scale = 1.0f / rt;
        for (int i = 0; i < hd; i++) {
            vf xs = v[i] * scale;
            v[i] = xs * w[i];
        }
    }
}

/* matvec_f32: 8 lanes, sse_hsum(acc0 + acc1), the tail */
static void mv_f32(const float *x, const float *w, float *out, int rows, int cols) {
    for (int r = 0; r < rows; r++) {
        const float *row = &w[(size_t)r * (size_t)cols];
        vf acc[8];
        for (int l = 0; l < 8; l++) acc[l] = 0.0f;
        int j = 0;
        for (; j + 7 < cols; j += 8)
            for (int l = 0; l < 8; l++) {
                vf p = row[j + l] * x[j + l];
                acc[l] = acc[l] + p;
            }
        vf t[4];
        for (int l = 0; l < 4; l++) t[l] = acc[l] + acc[4 + l];
        vf a = t[0] + t[2], b = t[1] + t[3];
        vf sum = a + b;
        for (; j < cols; j++) {
            vf p = row[j] * x[j];
            sum = sum + p;
        }
        out[r] = sum;
    }
}

/* ba_matvec_q8: 16 lanes, the 8-wide cleanup, (acc0 + acc1) + (acc2 + acc3), sse_hsum, the tail, scale */
static void mv_q8(const float *x, const ba_q8_weight *q, float *out, int rows, int cols) {
    for (int r = 0; r < rows; r++) {
        const int8_t *row = &q->data[(size_t)r * (size_t)cols];
        vf acc[16];
        for (int m = 0; m < 16; m++) acc[m] = 0.0f;
        int j = 0;
        for (; j + 15 < cols; j += 16)
            for (int m = 0; m < 16; m++) {
                vf p = (float)row[j + m] * x[j + m];
                acc[m] = acc[m] + p;
            }
        for (; j + 7 < cols; j += 8)
            for (int m = 0; m < 8; m++) {
                vf p = (float)row[j + m] * x[j + m];
                acc[m] = acc[m] + p;
            }
        vf t[4];
        for (int l = 0; l < 4; l++) {
            vf a = acc[l] + acc[4 + l], b = acc[8 + l] + acc[12 + l];
            t[l] = a + b;
        }
        vf a = t[0] + t[2], b = t[1] + t[3];
        vf sum = a + b;
        for (; j < cols; j++) {
            vf p = (float)row[j] * x[j];
            sum = sum + p;
        }
        vf o = sum * q->scales[r];
        out[r] = o;
    }
}

static void matvec(const ba_model *m, const float *x, const float *f32, const ba_q8_weight *q8, float *out, int rows, int cols) {
    if (m->quant == 2) mv_q8(x, q8, out, rows, cols);
    else mv_f32(x, f32, out, rows, cols);
}

/* ba_rope_apply_cached / ba_rope_apply (the cos/sin of one position, the same pairs) */
static void rope(float *vec, int heads, int hd, const float *cs, const float *sn) {
    int half = hd / 2;
    for (int h = 0; h < heads; h++) {
        float *v = &vec[h * hd];
        for (int i = 0; i < half; i++) {
            vf x0 = v[i], x1 = v[i + half];
            vf a = x0 * cs[i], b = x1 * sn[i], c = x1 * cs[i], d = x0 * sn[i];
            v[i] = a - b;
            v[i + half] = c + d;
        }
    }
}

int qref_init(qref *r, const ba_model *m) {
    const ba_model_config *c = &m->config;
    int kv = c->n_kv_heads * c->head_dim, qd = c->n_heads * c->head_dim, big = c->ffn_dim > qd ? c->ffn_dim : qd;
    memset(r, 0, sizeof *r);
    r->maxlen = m->kv.max_len;
    r->k_cache = calloc((size_t)c->n_layers * (size_t)r->maxlen * (size_t)kv, 4);
    r->v_cache = calloc((size_t)c->n_layers * (size_t)r->maxlen * (size_t)kv, 4);
    r->x = calloc((size_t)c->n_embd, 4);
    r->ln = calloc((size_t)c->n_embd, 4);
    r->q = calloc((size_t)qd, 4);
    r->k = calloc((size_t)kv, 4);
    r->v = calloc((size_t)kv, 4);
    r->attn = calloc((size_t)qd, 4);
    r->gate = calloc((size_t)big, 4);
    r->up = calloc((size_t)big, 4);
    r->scores = calloc((size_t)r->maxlen, 4);
    r->logits = calloc((size_t)c->vocab_size, 4);
    return r->k_cache && r->v_cache && r->x && r->logits ? 0 : -1;
}

void qref_free(qref *r) {
    free(r->k_cache); free(r->v_cache); free(r->x); free(r->ln); free(r->q); free(r->k); free(r->v);
    free(r->attn); free(r->gate); free(r->up); free(r->scores); free(r->logits);
    memset(r, 0, sizeof *r);
}

void qref_step(qref *r, const ba_model *m, int token, int pos, int n_layers, int head) {
    const ba_model_config *cfg = &m->config;
    int c = cfg->n_embd, nq = cfg->n_heads, nkv = cfg->n_kv_heads, hd = cfg->head_dim, kv = nkv * hd, qd = nq * hd;
    int ffn = cfg->ffn_dim, group = nq / nkv, half = hd / 2;
    if (pos == 0) r->len = r->start = 0;
    memcpy(r->x, &m->embed[(size_t)token * (size_t)c], (size_t)c * 4u);
    vf attn_scale = 1.0f / sqrtf((float)hd);
    float cs[128], sn[128];
    if (m->ws.rope_cos && pos < m->ws.rope_max_seq) {
        memcpy(cs, &m->ws.rope_cos[pos * half], (size_t)half * 4u);
        memcpy(sn, &m->ws.rope_sin[pos * half], (size_t)half * 4u);
    } else {
        vf theta_step = cfg->rope_theta;
        for (int p = half; p > 1; p >>= 1) theta_step = sqrtf(theta_step);
        vf inv_freq = 1.0f;
        for (int i = 0; i < half; i++) {
            vf angle = (float)pos * inv_freq;
            cs[i] = cosf(angle);
            sn[i] = sinf(angle);
            inv_freq = inv_freq / theta_step;
        }
    }
    /* model/kv_cache.c's append, the same for every layer */
    int slot;
    if (r->len < r->maxlen) { slot = (r->start + r->len) % r->maxlen; r->len++; }
    else { slot = r->start; r->start = (r->start + 1) % r->maxlen; }
    for (int l = 0; l < n_layers; l++) {
        const ba_layer_weights *lw = &m->layers[l];
        float *kc = &r->k_cache[(size_t)l * (size_t)r->maxlen * (size_t)kv], *vc = &r->v_cache[(size_t)l * (size_t)r->maxlen * (size_t)kv];
        rms(r->x, lw->ln1_w, r->ln, c, cfg->rms_eps);
        matvec(m, r->ln, lw->q_proj, &lw->q_proj_q8, r->q, qd, c);
        matvec(m, r->ln, lw->k_proj, &lw->k_proj_q8, r->k, kv, c);
        matvec(m, r->ln, lw->v_proj, &lw->v_proj_q8, r->v, kv, c);
        if (lw->q_bias) {
            for (int i = 0; i < qd; i++) { vf s = r->q[i] + lw->q_bias[i]; r->q[i] = s; }
            for (int i = 0; i < kv; i++) { vf s = r->k[i] + lw->k_bias[i]; r->k[i] = s; }
            for (int i = 0; i < kv; i++) { vf s = r->v[i] + lw->v_bias[i]; r->v[i] = s; }
        }
        if (cfg->has_qk_norm && lw->q_norm) {
            rms_head(r->q, lw->q_norm, nq, hd, cfg->rms_eps);
            rms_head(r->k, lw->k_norm, nkv, hd, cfg->rms_eps);
        }
        rope(r->q, nq, hd, cs, sn);
        rope(r->k, nkv, hd, cs, sn);
        memcpy(&kc[slot * kv], r->k, (size_t)kv * 4u);
        memcpy(&vc[slot * kv], r->v, (size_t)kv * 4u);
        int total = r->len;
        memset(r->attn, 0, (size_t)qd * 4u);
        for (int qh = 0; qh < nq; qh++) {
            int kvh = qh / group;
            const float *qv = &r->q[qh * hd];
            vf max_s = -1e30f;
            for (int t = 0; t < total; t++) {
                const float *kt = &kc[((r->start + t) % r->maxlen) * kv + kvh * hd];
                vf a[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                for (int j = 0; j < hd; j += 4)
                    for (int l = 0; l < 4; l++) { vf p = qv[j + l] * kt[j + l]; a[l] = a[l] + p; }
                vf s02 = a[0] + a[2], s13 = a[1] + a[3];
                vf dot = s02 + s13;
                vf sc = dot * attn_scale;
                r->scores[t] = sc;
                if (r->scores[t] > max_s) max_s = r->scores[t];
            }
            vf sum_e = 0.0f;
            for (int t = 0; t < total; t++) {
                vf dd = r->scores[t] - max_s;
                r->scores[t] = fref_expf(dd);
                sum_e = sum_e + r->scores[t];
            }
            vf inv = 1.0f / sum_e;
            for (int t = 0; t < total; t++) { vf s = r->scores[t] * inv; r->scores[t] = s; }
            float *y = &r->attn[qh * hd];
            for (int t = 0; t < total; t++) {
                const float *vt = &vc[((r->start + t) % r->maxlen) * kv + kvh * hd];
                for (int j = 0; j < hd; j++) { vf p = r->scores[t] * vt[j]; y[j] = y[j] + p; }
            }
        }
        float *xo = r->up;   /* o_proj's output, then the residual */
        matvec(m, r->attn, lw->o_proj, &lw->o_proj_q8, xo, c, qd);
        for (int i = 0; i < c; i++) { vf s = r->x[i] + xo[i]; r->x[i] = s; }
        rms(r->x, lw->ln2_w, r->ln, c, cfg->rms_eps);
        matvec(m, r->ln, lw->gate_proj, &lw->gate_proj_q8, r->gate, ffn, c);
        matvec(m, r->ln, lw->up_proj, &lw->up_proj_q8, r->up, ffn, c);
        for (int i = 0; i < ffn; i++) { vf g = fref_silu(r->gate[i]) * r->up[i]; r->gate[i] = g; }
        float fo[8192];
        matvec(m, r->gate, lw->down_proj, &lw->down_proj_q8, fo, c, ffn);
        for (int i = 0; i < c; i++) { vf s = r->x[i] + fo[i]; r->x[i] = s; }
    }
    if (!head) return;
    rms(r->x, m->ln_out_w, r->ln, c, cfg->rms_eps);
    if (m->lm_head) mv_f32(r->ln, m->lm_head, r->logits, cfg->vocab_size, c);
    else mv_q8(r->ln, &m->lm_head_q8, r->logits, cfg->vocab_size, c);
}
