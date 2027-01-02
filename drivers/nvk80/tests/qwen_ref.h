/*
 * qwen_ref.h — model/qwen2.c's ba_qwen_forward written out scalar, lane by lane, for the host tests
 * (the CPU path itself is x86 SSE code against BootAI's libc; on the die, efi/gpu_qwen_cmd.c compares
 * with it directly). Every SSE accumulator is its lanes, every reduction the same tree, expf is
 * BootAI's (fmath_ref.h), the division and sqrtf the host's IEEE ones.
 */

#pragma once

#include "../../../model/model.h"

typedef struct {
    int    maxlen, len, start;
    float *k_cache, *v_cache;          /* [n_layers][maxlen * kv_dim] */
    float *x, *ln, *q, *k, *v, *attn, *gate, *up, *scores, *logits;
} qref;

int  qref_init(qref *r, const ba_model *m);
void qref_free(qref *r);
/* one token at position pos through layers [0, n_layers) and, when head, the final norm + lm_head */
void qref_step(qref *r, const ba_model *m, int token, int pos, int n_layers, int head);
