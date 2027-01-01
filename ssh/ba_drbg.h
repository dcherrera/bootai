/*
 * ba_drbg.h — the SSH server's random source: health-tested jitter samples conditioned into a
 * ChaCha20 DRBG (fast key erasure). Platform-independent; efi/ba_entropy.c gathers the samples
 * (TSC jitter) and the firmware's EFI_RNG_PROTOCOL output, when there is one.
 *
 * Health tests follow NIST SP 800-90B §4.4 with an assumed min-entropy of 0.25 bit per sample
 * (about half the 0.43 bit measured on a Pentium 2117U board, worst 512-sample window 380/512):
 *   repetition count test: 81 identical samples in a row fail it (1 + 20/H)
 *   adaptive proportion test: one value more than 468 times in a 512-sample window fails it
 *   (critbinom(512, 2^-H, 1 - 2^-20))
 * A failed test leaves the DRBG unseeded: no output, so SSH refuses rather than run weak.
 */

#ifndef BOOTAI_DRBG_H
#define BOOTAI_DRBG_H

#include <stddef.h>
#include <stdint.h>

#define BA_JITTER_SAMPLES 2048       /* per (re)seed: 2x the 1024 needed at 0.25 bit each */
#define BA_RCT_CUTOFF     81
#define BA_APT_WINDOW     512
#define BA_APT_CUTOFF     468

typedef struct {
    uint8_t key[32];
    int seeded;
} ba_drbg;

/* 0 if the samples pass both health tests; -1 (RCT) or -2 (APT) if not. Only the low 8 bits
 * of each sample are tested; all bits are hashed. */
int  ba_jitter_health(const uint32_t *samples, size_t n);

/* Mix input into the key: key = SHA-256(key || tag || data). Does not set `seeded`. */
void ba_drbg_mix(ba_drbg *d, uint8_t tag, const void *data, size_t n);

/* Health-test the samples, and if they pass mix them in and mark the DRBG seeded. 0 / -1 / -2. */
int  ba_drbg_seed_jitter(ba_drbg *d, const uint32_t *samples, size_t n);

/* Mark seeded from a source that needs no health test here (the firmware RNG). */
void ba_drbg_seed_trusted(ba_drbg *d, const void *data, size_t n);

/* n random bytes; -1 (and nothing written) if not seeded. */
int  ba_drbg_read(ba_drbg *d, uint8_t *out, size_t n);

#endif /* BOOTAI_DRBG_H */
