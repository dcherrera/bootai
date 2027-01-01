/*
 * ba_mlkem_config.h — BootAI's build configuration for the vendored mlkem-native (efi/crypto/mlkem/).
 *
 * ML-KEM-768 only, portable C (no native/assembly backends: BootAI runs on CPUs without AVX), derandomized API
 * only (the SSH core passes bytes from its own DRBG, so mlkem-native needs no randombytes()).
 * memcpy/memset come from BootAI's efi/ba_mem.c (libc on the host tests). Keep mlkem-native's
 * default constant-time value barrier (inline asm) and zeroization.
 */

#ifndef BA_MLKEM_CONFIG_H
#define BA_MLKEM_CONFIG_H

#define MLK_CONFIG_PARAMETER_SET 768
#define MLK_CONFIG_NAMESPACE_PREFIX ba_mlkem
#define MLK_CONFIG_NO_RANDOMIZED_API

#if !defined(__ASSEMBLER__)
#include <stddef.h>
void *memcpy(void *dest, const void *src, size_t n);
void *memset(void *dest, int c, size_t n);
#define MLK_CONFIG_CUSTOM_MEMCPY
#define MLK_CONFIG_CUSTOM_MEMSET
#define mlk_memcpy memcpy
#define mlk_memset memset
#endif

#endif /* BA_MLKEM_CONFIG_H */
