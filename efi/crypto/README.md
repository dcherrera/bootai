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
