# .ingot load path: host tests

`make test-ingot`: `gen_tiny` writes a small Qwen2-shaped BF16 `model.safetensors` + `config.json`
(the same bytes every run); `test_ingot` decodes the committed `tiny.safetensors.ingot` back to it
in odd-sized pieces, checks that cut and flipped `.ingot` files fail, and checks the config parse
and the bf16 `.btw` layout.

`tiny.safetensors.ingot` was made with Ingot commit b17c218 (the vendored one):
`ingot encode model.safetensors tiny.safetensors.ingot` on `gen_tiny`'s output. Remake it the same
way if `gen_tiny.c` changes.

A real model: `test_ingot --model DIR SHA256`, with `DIR/model.safetensors.ingot`, `config.json`,
`ref.btw` (foundry `model_convert`'s f16 `.btw` of the same model) and `model.safetensors.size`.
It checks the rebuilt file's SHA-256 and that every weight equals `ref.btw`'s after
`model_convert`'s own bf16 -> f16 step (f32 parts bit for bit), and prints the decode rate.

Speed as BootAI builds it (x86 Linux only): `make bench-ingot` builds `build/bench/bench_decode`,
the decoder and `model/ingot_decode.c` compiled with BootAI's code flags (`-ffreestanding`,
SSE4.2, no AVX) and linked with BootAI's `efi/ba_mem.c`. Run
`bench_decode FILE.ingot SIZE SHA256 [REPS [THREADS]]` (the original file's size and SHA-256;
THREADS 2 runs the file SHA-256 on an output thread, as BootAI does on a second core).
