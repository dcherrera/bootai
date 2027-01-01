/*
 * ba_mlkem.c — the one compilation unit for mlkem-native (ML-KEM-768, FIPS 203), built with
 * BootAI's config. The vendored files are included unmodified.
 */

#define MLK_CONFIG_FILE "efi/crypto/ba_mlkem_config.h"
#include "efi/crypto/mlkem/mlkem_native.c"
