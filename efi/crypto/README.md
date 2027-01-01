# Monocypher (vendored)

X25519, ChaCha20, Poly1305 and Ed25519 (with SHA-512) for BootAI's SSH server (`ssh/`).

- **Upstream:** https://monocypher.org/ (https://github.com/LoupVaillant/Monocypher)
- **Version:** 4.0.3 (release tarball `monocypher-4.0.3.tar.gz`)
- **Licence:** CC0-1.0 OR BSD-2-Clause (`MONOCYPHER-LICENSE`). BootAI uses it under BSD-2-Clause; see `NOTICE`.

| File | Upstream path | sha256 |
|---|---|---|
| `monocypher.c` | `src/monocypher.c` | `57eb914fc88136119bd41655cccb8c250048bf54d470540625186f8ab16f64be` |
| `monocypher.h` | `src/monocypher.h` | `c494da712122da7ff679fdcf318a5317e84972b6c950fe9d896212947797facd` |
| `monocypher-ed25519.c` | `src/optional/monocypher-ed25519.c` | `60fce3578fb00b00da96490653d993c4cb427b1e1be38183285c66e04d22cc18` |
| `monocypher-ed25519.h` | `src/optional/monocypher-ed25519.h` | `abc4fad381879f5c29176ebe014b9189956b3dfe0a3e36459b6990bc57212380` |

Do not hand-edit these files. To update: fetch the release tarball, check it against the GitHub tag, copy
the four files here flat, and update the table. `make test-ssh-crypto` runs the known-answer tests.

# mlkem-native (vendored)

ML-KEM-768 (FIPS 203) for the `mlkem768x25519-sha256` key exchange in `ssh/ba_ssh_transport.c`.

- **Upstream:** https://github.com/pq-code-package/mlkem-native (PQCA; a fork of the Kyber reference code, with
  CBMC proofs of memory and type safety for the C code and constant-time testing)
- **Version:** v2.1.0 (tag commit `4d69d6b0358e678e3a694ea1bb8404a41770f68e`)
- **Licence:** Apache-2.0 OR ISC OR MIT (`mlkem/LICENSE`, the upstream file with all three texts); BootAI uses it
  under MIT. See `NOTICE`.
- **What is here:** upstream `mlkem/` without `src/native/`, `src/fips202/native/`, `mlkem_native_asm.S` and
  `README.md`: portable C only (no AVX2 or other assembly backends; BootAI runs on CPUs without AVX).
  `mlkem/SHA256SUMS` lists every file (`cd efi/crypto/mlkem && shasum -a 256 -c SHA256SUMS`).
- **Build:** `ba_mlkem.c` is the one compilation unit (it includes `mlkem/mlkem_native.c`); `ba_mlkem_config.h`
  is BootAI's configuration (ML-KEM-768, namespace `ba_mlkem_`, derandomized API only, BootAI's memcpy/memset);
  `ba_mlkem.h` is the header to include. No data relocations and no VEX instructions in the object (BootAI
  applies no relocations). Stack: about 17 KB for one encapsulation (gcc `-fstack-usage`: 13.3 KB in
  `indcpa_enc` plus its deepest callee).

Do not hand-edit these files. To update: fetch the release tag, copy the same subset, regenerate `SHA256SUMS`,
and run `make test-ssh-mlkem` (the NIST ACVP vectors) and `make test-ssh`.
