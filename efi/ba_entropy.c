/*
 * ba_entropy.c — random bytes for SSH (ssh spec §5, netboot spec §6.2).
 *
 * Sources, all mixed into one ChaCha20 DRBG (ssh/ba_drbg.c):
 *   EFI_RNG_PROTOCOL, when the firmware has one (OVMF with virtio-rng does; DUET does not)
 *   CPU jitter: TSC deltas around a cache-touching loop, health-tested (SP 800-90B RCT + APT)
 * With neither (no RNG protocol and the jitter fails its health tests) there is no output and
 * SSH refuses to start. Never a silent fallback: `rng` prints which sources are in use.
 * RDRAND is not used: CPUs such as the Pentium 2117U have none.
 */

#include "efi.h"
#include "efi/ba_entropy.h"
#include "ssh/ba_drbg.h"
#include "efi/crypto/monocypher.h"

static EFI_GUID g_rng_guid = { 0x3152bca5, 0xeade, 0x433d, { 0x86, 0x2e, 0xc0, 0x1c, 0xdc, 0x29, 0x1f, 0x44 } };

typedef struct EFI_RNG_PROTOCOL EFI_RNG_PROTOCOL;
struct EFI_RNG_PROTOCOL {
    EFI_STATUS (EFIAPI *GetInfo)(EFI_RNG_PROTOCOL *This, UINTN *ListSize, EFI_GUID *List);
    EFI_STATUS (EFIAPI *GetRNG)(EFI_RNG_PROTOCOL *This, EFI_GUID *Algorithm, UINTN Length, uint8_t *Value);
};

static ba_drbg g_drbg;
static int g_have_fw_rng;
static int g_have_jitter;
static int g_jitter_status;        /* last health result: 0 ok, -1 RCT, -2 APT, 1 not run */
static uint32_t g_samples[BA_JITTER_SAMPLES];
static volatile uint8_t g_scratch[16384];

static inline uint64_t tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static int collect_jitter(void) {
    uint32_t idx = 0;
    for (int i = 0; i < BA_JITTER_SAMPLES; i++) {
        uint64_t t0 = tsc();
        for (int k = 0; k < 64; k++) {
            idx = (idx * 1103515245u + 12345u + (uint32_t)t0) & (sizeof(g_scratch) - 1);
            g_scratch[idx] ^= (uint8_t)k;
        }
        g_samples[i] = (uint32_t)(tsc() - t0);
    }
    return ba_drbg_seed_jitter(&g_drbg, g_samples, BA_JITTER_SAMPLES);
}

static int fw_rng(uint8_t *out, UINTN n) {
    EFI_RNG_PROTOCOL *rng = 0;
    if (gBS->LocateProtocol(&g_rng_guid, 0, (void **)&rng) != EFI_SUCCESS || !rng) return -1;
    return rng->GetRNG(rng, 0, n, out) == EFI_SUCCESS ? 0 : -1;
}

int ba_entropy_init(void) {
    uint8_t buf[64];
    uint64_t t = tsc();
    ba_drbg_mix(&g_drbg, 'T', &t, sizeof(t));
    g_have_fw_rng = fw_rng(buf, sizeof(buf)) == 0;
    if (g_have_fw_rng) ba_drbg_seed_trusted(&g_drbg, buf, sizeof(buf));
    g_jitter_status = collect_jitter();
    g_have_jitter = g_jitter_status == 0;
    crypto_wipe(buf, sizeof(buf));
    return g_drbg.seeded ? 0 : -1;
}

int ba_entropy_reseed(void) {
    uint8_t buf[32];
    if (g_have_fw_rng && fw_rng(buf, sizeof(buf)) == 0) ba_drbg_mix(&g_drbg, 'R', buf, sizeof(buf));
    int j = collect_jitter();
    if (j == 0) g_have_jitter = 1;
    g_jitter_status = j;
    crypto_wipe(buf, sizeof(buf));
    return g_drbg.seeded ? 0 : -1;
}

void ba_entropy_mix(const void *data, UINTN n) { ba_drbg_mix(&g_drbg, 'M', data, n); }

int ba_entropy_get(void *out, UINTN n) { return ba_drbg_read(&g_drbg, (uint8_t *)out, n); }

static char *u32_dec(char *p, uint32_t v) {
    char t[10];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = t[--n];
    return p;
}

void ba_entropy_status(void) {
    efi_print_ascii("  rng: EFI_RNG_PROTOCOL ");
    efi_print_ascii(g_have_fw_rng ? "yes" : "no");
    efi_print_ascii(", cpu jitter ");
    efi_print_ascii(g_jitter_status == 0 ? "ok (health tests passed)" :
                    g_jitter_status == -1 ? "FAILED repetition count test" :
                    g_jitter_status == -2 ? "FAILED adaptive proportion test" : "not run");
    efi_print_ascii(", DRBG ");
    efi_print_ascii(g_drbg.seeded ? "seeded\r\n" : "NOT seeded (SSH refused)\r\n");

    /* jitter diagnostics from the last sample set: the commonest low byte's count in its worst
     * 512-sample window (the APT fails above BA_APT_CUTOFF), and the range of TSC deltas */
    int worst = 0;
    for (int w = 0; w + BA_APT_WINDOW <= BA_JITTER_SAMPLES; w += BA_APT_WINDOW) {
        uint16_t hist[256] = { 0 };
        for (int i = w; i < w + BA_APT_WINDOW; i++)
            if (++hist[(uint8_t)g_samples[i]] > worst) worst = hist[(uint8_t)g_samples[i]];
    }
    uint32_t lo = 0xffffffffu, hi = 0;
    for (int i = 0; i < BA_JITTER_SAMPLES; i++) {
        if (g_samples[i] < lo) lo = g_samples[i];
        if (g_samples[i] > hi) hi = g_samples[i];
    }
    char line[96], *p = line;
    const char *a = "  rng: jitter worst byte share ";
    while (*a) *p++ = *a++;
    p = u32_dec(p, (uint32_t)worst);
    a = "/512, delta ";
    while (*a) *p++ = *a++;
    p = u32_dec(p, lo);
    *p++ = '-';
    p = u32_dec(p, hi);
    a = " ticks\r\n";
    while (*a) *p++ = *a++;
    *p = 0;
    efi_print_ascii(line);
}
