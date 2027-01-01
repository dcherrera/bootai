# Vendored: Ingot stream decoder

Source: https://github.com/dcherrera/Ingot, commit b17c218d627417282a35a20c41d15142eb7f845f plus
the decode-speed branches ingot-read-view (237cdc3, 7aa70f8, 1defd0a), ingot-match-k1 (1cffa24)
and ingot-sha256-ssse3 (f5a94eb) (ingot/core, ingot/codec, ingot/container); re-copy from main
once those are merged (dcherrera/Ingot#4-#7). Copied unmodified: only the files the stream
decoder (`ingot_stream_decode`) links, plus their headers. No encoder, CLI, CUDA or IngotTS code.

Licence: AGPL-3.0-or-later, Copyright (C) 2026 David (Corey) Herrera and the Ingot contributors
(`LICENSE`, `NOTICE`; an SPDX line in every file).

Built into BootAI (Makefile `INGOT_SRC`) freestanding: libc comes from `efi/ingot_compat/` and
`efi/ingot_libc.c` (no files, no threads: Ingot runs on one core). The host test
(`make test-ingot`) builds the same files against the host libc.

To update: copy the same files from a newer Ingot commit, rebuild (`make efi`, `make test-ingot`,
`test/netboot/qemu_netload.sh ingot`), and change the commit above. A new decoder file shows up as
an undefined symbol at link time; add it to `INGOT_SRC` and here.

Files:
- ingot/codec/ingot_block.c
- ingot/codec/ingot_block.h
- ingot/codec/ingot_blockdelta.c
- ingot/codec/ingot_delta.c
- ingot/codec/ingot_delta.h
- ingot/codec/ingot_fcoder.c
- ingot/codec/ingot_fcoder.h
- ingot/codec/ingot_kquant.c
- ingot/codec/ingot_kquant_fields.c
- ingot/codec/ingot_kquant_fields.h
- ingot/codec/ingot_match.c
- ingot/codec/ingot_match.h
- ingot/codec/ingot_plain.c
- ingot/codec/ingot_plain.h
- ingot/codec/ingot_predict.c
- ingot/codec/ingot_predict.h
- ingot/codec/ingot_q8.c
- ingot/codec/ingot_q8.h
- ingot/codec/ingot_q8_given.c
- ingot/codec/ingot_q8grid.c
- ingot/codec/ingot_q8grid.h
- ingot/codec/ingot_q8grid_search.c
- ingot/codec/ingot_qtensor.c
- ingot/codec/ingot_qtensor.h
- ingot/codec/ingot_qtype.h
- ingot/codec/ingot_step.h
- ingot/codec/ingot_tensor_codec.c
- ingot/codec/ingot_tensor_codec.h
- ingot/container/ingot_base.c
- ingot/container/ingot_base.h
- ingot/container/ingot_dirtail.c
- ingot/container/ingot_dirtail.h
- ingot/container/ingot_format.h
- ingot/container/ingot_header.c
- ingot/container/ingot_header.h
- ingot/container/ingot_layout.c
- ingot/container/ingot_layout.h
- ingot/container/ingot_reader.c
- ingot/container/ingot_reader.h
- ingot/container/ingot_stream.c
- ingot/container/ingot_stream.h
- ingot/container/ingot_writer.h
- ingot/core/ingot_bf16.h
- ingot/core/ingot_bits.h
- ingot/core/ingot_error.c
- ingot/core/ingot_error.h
- ingot/core/ingot_ggml.c
- ingot/core/ingot_ggml.h
- ingot/core/ingot_hash.c
- ingot/core/ingot_hash.h
- ingot/core/ingot_input.c
- ingot/core/ingot_input.h
- ingot/core/ingot_parallel.c
- ingot/core/ingot_parallel.h
- ingot/core/ingot_rans.c
- ingot/core/ingot_rans.h
- ingot/core/ingot_safetensors.c
- ingot/core/ingot_safetensors.h
- ingot/core/ingot_sha256.c
- ingot/core/ingot_sha256.h
- ingot/core/ingot_version.h
