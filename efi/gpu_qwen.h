/*
 * gpu_qwen.h — BootAI's Qwen forward pass on a K80 die (drivers/nvk80's shim and kernels)
 *
 * gq_load uploads a loaded ba_model's weights to the die and records the per-token launch graph;
 * gq_forward then runs one token, the same float operations in the same order as model/qwen2.c's
 * ba_qwen_forward, so its logits are bit for bit the CPU's. Plain C over model.h and nvk80.h only:
 * the host tests run it on the fake die (drivers/nvk80/tests/test_qwen.c).
 */

#pragma once

#include "model/model.h"
#include "drivers/nvk80/nvk80.h"

#define GQ_MAX_LAYERS 64

typedef struct {
    nvk80_ptr data, scales;          /* Q8: int8 + f32 per row; f32 or bf16: data only */
    uint32_t  bf16_stride;           /* bf16, matvec_bf16's lane-major layout: bytes a row; 0 = not bf16 */
} gq_mat;

typedef struct {
    nvk80_ptr ln1, ln2, q_norm, k_norm, q_bias, k_bias, v_bias, kc, vc;
    gq_mat    q, k, v, o, gate, up, down;
} gq_layer;

typedef struct {
    int        die, ready;
    uint32_t   gen;                  /* nvk80_gen when loaded: a new gr ctx drops it */
    ba_model  *m;
    int        c, nq, nkv, hd, half, lhalf, q_dim, kv_dim, ffn, vocab, n_layers, maxlen, q8, qk_norm, bias;
    int        k_embed, k_rms, k_qkn, k_mvf, k_mvq, k_rope, k_attn, k_silu, k_mvb, k_embb;
    uint32_t   embed_stride;         /* the embedding in bf16 (lane-major) when it is the tied head; 0 = f32 */
    uint64_t   bf16_mats, f32_mats;  /* matrices that went up as bf16, as f32 */
    nvk80_ptr  embed, ln_out, state, rope_cos, rope_sin, rope_spare;
    nvk80_ptr  x, ln, q, k, v, attn, gate, up, logits;
    gq_mat     head;                 /* lm_head: f32 (the tied embedding) or Q8 */
    gq_layer   layer[GQ_MAX_LAYERS];
    int        graph, graph_layers, graph_head;
    uint32_t   len, start;           /* the device KV ring, as model/kv_cache.c's counters */
    uint64_t   weight_bytes, upload_ns, tokens, run_ns, logits_ns;
} gq_ctx;

extern gq_ctx g_gq;

/* 0 = m is on die (weights uploaded, graph recorded); -1 the reason printed. Needs `gpu gr N ctx`. */
int    gq_load(int die, ba_model *m);
void   gq_unload(void);
int    gq_ok(const ba_model *m);       /* 1 = g_gq holds m and its die state is still there */
/* (re)record the graph: embed, layers [0, n) and, when head, the final norm and lm_head */
int    gq_graph(int n_layers, int head);
/* one token at m->position (the CPU path's bookkeeping: position++, the KV ring); the logits into
 * m->ws.logits when the graph has the head. 0 ok */
int    gq_step(ba_model *m, int token);
/* ba_model_forward's shape: the logits, or 0 */
float *gq_forward(ba_model *m, int token);
/* the graph's nodes: what each is (kind, its name and layer) and the bytes it moves (the KV cache not
 * counted); with nvk80_graph_node_ns, a profile of the last step */
uint32_t    gq_nodes(void);
int         gq_node_kind(uint32_t node);
const char *gq_node_name(uint32_t node, uint32_t *layer);
uint64_t    gq_node_bytes(uint32_t node);
/* steps run on m from now on: a shallow copy of the loaded model (the same weights), with its own
 * position and logits (the checks run the die beside a CPU copy) */
void        gq_use(ba_model *m);
extern const char *g_gq_why;
uint64_t gq_verify(uint32_t *first_t, uint64_t *first_off, uint32_t *want, uint32_t *got);   /* 0 = the die holds what went up */
uint32_t gq_uploads(void);
/* 1 = every matrix as f32 even where its values are bf16 (gpu qwen N load f32: the A/B) */
extern int gq_no_bf16;
