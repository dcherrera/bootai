/*
 * ba_entropy.h — random bytes for SSH: EFI_RNG_PROTOCOL and/or health-tested CPU jitter,
 * through a ChaCha20 DRBG. See ba_entropy.c.
 */

#ifndef BOOTAI_ENTROPY_H
#define BOOTAI_ENTROPY_H

#include "efi.h"

int  ba_entropy_init(void);                 /* 0 = seeded; -1 = no entropy source passed */
int  ba_entropy_reseed(void);               /* fresh jitter (+ firmware RNG); 0 = still seeded */
void ba_entropy_mix(const void *data, UINTN n);
int  ba_entropy_get(void *out, UINTN n);    /* 0 ok, -1 not seeded (nothing written) */
void ba_entropy_status(void);               /* the `rng` command */

#endif /* BOOTAI_ENTROPY_H */
