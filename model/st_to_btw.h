/*
 * st_to_btw.h — a .btw (quant 4 = bf16) built from a Hugging Face BF16 safetensors file and
 * its config.json, both in memory. The 16-bit weights are copied as they are and the norms and
 * biases widened to f32 (bf16 -> f32 is exact), so the loaded model has the original weights
 * bit for bit. Used by the .ingot netload path: Ingot rebuilds the exact safetensors file.
 * Pure C (no UEFI calls): the host tests build it as is.
 */

#ifndef BOOTAI_ST_TO_BTW_H
#define BOOTAI_ST_TO_BTW_H

#include <stdint.h>

#define BA_BTW_QUANT_BF16 4

/* Results */
#define BA_ST_OK          0
#define BA_ST_ERR_CONFIG -1   /* config.json: a key missing or out of range, unknown model_type */
#define BA_ST_ERR_FILE   -2   /* not a safetensors file, or a tensor runs past its end */
#define BA_ST_ERR_TENSOR -3   /* a tensor missing, or the wrong dtype or shape */
#define BA_ST_ERR_SPACE  -4   /* dst too small */
#define BA_ST_ERR_NOMEM  -5

typedef struct {
    uint32_t arch;          /* .btw arch: 0 qwen3, 1 qwen2, 2 llama */
    uint32_t n_layers, n_embd, n_heads, n_kv_heads, head_dim, ffn_dim, vocab_size;
    uint32_t max_seq_len, has_qk_norm, has_qkv_bias, tie_embed;
    float    rope_theta, rms_eps;
} ba_hf_config;

/* Parse config.json (top-level keys, as foundry's model_convert reads them). */
int ba_hf_config_parse(const char *json, int len, ba_hf_config *cfg);

/* Bytes of the .btw for cfg (header + weights), as written by ba_st_to_btw. */
uint64_t ba_btw_size(const ba_hf_config *cfg);

/*
 * Write the .btw into dst (ba_btw_size bytes). Every tensor must be in st with its expected
 * shape; 2-D weights must be BF16, norms and biases BF16 or F32. Tensor names may carry the
 * "model." prefix or not. Returns BA_ST_OK or a BA_ST_ERR_*; *bad (may be NULL) gets the
 * name of the first tensor that failed, or "".
 */
int ba_st_to_btw(const void *st, uint64_t st_size, const ba_hf_config *cfg,
                 void *dst, uint64_t dst_size, const char **bad);

const char *ba_st_strerror(int rc);

#endif /* BOOTAI_ST_TO_BTW_H */
