/*
 * ba_mlkem.h — ML-KEM-768 (FIPS 203) from the vendored mlkem-native, BootAI's build:
 *   ba_mlkem_keypair_derand(pk, sk, coins[64])
 *   ba_mlkem_enc_derand(ct, ss, pk, coins[32])      -- checks pk (FIPS 203 §7.2), -4 if invalid
 *   ba_mlkem_dec(ss, ct, sk)                        -- checks sk, implicit rejection on a bad ct
 * All return 0 on success. Sizes: MLKEM768_PUBLICKEYBYTES etc.
 */

#ifndef BA_MLKEM_H
#define BA_MLKEM_H

#define MLK_CONFIG_FILE "efi/crypto/ba_mlkem_config.h"
#include "efi/crypto/mlkem/mlkem_native.h"
#undef MLK_CONFIG_FILE

#endif /* BA_MLKEM_H */
