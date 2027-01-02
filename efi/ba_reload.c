/*
 * ba_reload.c — push + hot reload (ssh plan 5.x, ssh spec §7, netboot spec §6.2).
 *
 *   push <size> <sha256>   (SSH only) the image arrives on the channel's stdin into a RAM stage
 *                          (AllocatePages), then its size and SHA-256 are checked; a mismatch
 *                          leaves nothing staged
 *   reload [--watchdog S]  LoadImage from the stage. Any failure (nothing staged, not an x64 EFI
 *                          application, LoadImage refuses it) is reported and this image keeps
 *                          running. On success the reply goes out first; then the handoff record
 *                          (volatile variable BootAIHandoff), the model freed, mDNS and the NIC
 *                          stopped (no DMA into our buffers), the firmware watchdog armed
 *                          (default 180 s), StartImage. If StartImage comes back the new image
 *                          failed after it may have touched memory: reboot.
 *   reload --install       (in a reloaded image) write the image that is running over the file
 *                          this boot started from, once it is healthy (an explicit command)
 *
 * The new image reads the handoff at start ("reloaded from <hash>"), keeps the old stage for
 * --install, and disarms the watchdog once SSH listens again (ba_reload_healthy): a new image
 * that never gets SSH up is reset by the firmware into the installed (or boot server's) build.
 */

#include "efi.h"
#include "efi/ba_sha256.h"
#include "efi/ba_reload.h"
#include "ssh/ba_ssh.h"
#include "efi/ssh_server.h"

#ifndef BA_BUILD_COMMIT
#define BA_BUILD_COMMIT "unknown"
#endif

void rtl8111_shutdown(void);
void e1000e_shutdown(void);
void ba_release_model(void);
void efi_reboot(void);

#define STAGE_MAX        (64u * 1024 * 1024)
#define WATCHDOG_DEFAULT 180
#define HANDOFF_MAGIC    0x3146464f48414142ull       /* "BAHOFF1" */

typedef struct {
    uint64_t magic;
    uint32_t reloads;         /* reloads since the last cold boot, this one included */
    uint32_t via_ssh;         /* 1: disarm the watchdog only once SSH listens */
    uint8_t  old_sha[32];
    uint8_t  new_sha[32];
    uint32_t old_sha_known;
    uint32_t pad;
    uint64_t stage_addr;      /* the old image's stage (the running image's bytes), for --install */
    uint64_t stage_size;
    char     old_build[48];
} ba_handoff;

typedef struct {
    uint32_t Revision;
    EFI_HANDLE ParentHandle;
    void *SystemTable;
    EFI_HANDLE DeviceHandle;
    EFI_DEVICE_PATH_PROTOCOL *FilePath;
    void *Reserved;
    uint32_t LoadOptionsSize;
    void *LoadOptions;
    void *ImageBase;
    uint64_t ImageSize;
} loaded_image;

typedef EFI_STATUS (EFIAPI *watchdog_fn)(UINTN Timeout, uint64_t Code, UINTN DataSize, CHAR16 *Data);
typedef EFI_STATUS (EFIAPI *unload_fn)(EFI_HANDLE Image);

static EFI_GUID g_handoff_guid = { 0x6b6f6f42, 0x4941, 0x4f48, { 0x68, 0x61, 0x6e, 0x64, 0x6f, 0x66, 0x66, 0x31 } };
static CHAR16 g_handoff_name[] = { 'B', 'o', 'o', 't', 'A', 'I', 'H', 'a', 'n', 'd', 'o', 'f', 'f', 0 };

/* stage */
enum { STAGE_NONE = 0, STAGE_RECEIVING, STAGE_OK };
static int      g_stage_state;
static uint8_t *g_stage;
static UINTN    g_stage_pages;
static uint64_t g_stage_want, g_stage_got;
static uint8_t  g_stage_sha_want[32], g_stage_sha[32];
static ba_sha256_ctx g_stage_ctx;

/* this image */
static int      g_image_sha_known;
static uint8_t  g_image_sha[32];
static ba_handoff g_from;            /* the handoff we started with (magic 0 = cold boot) */
static int      g_watchdog_armed;

/* reload waiting for the SSH reply to go out */
static EFI_HANDLE g_pending;
static UINTN    g_pending_watchdog;

/* ---- small helpers ---- */

static void put_hex(char *o, const uint8_t *b, int n) {
    const char *h = "0123456789abcdef";
    for (int i = 0; i < n; i++) { o[2 * i] = h[b[i] >> 4]; o[2 * i + 1] = h[b[i] & 15]; }
    o[2 * n] = 0;
}

static int get_hex(const char *s, uint8_t *b, int n) {
    for (int i = 0; i < 2 * n; i++) {
        char c = s[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return -1;
        if (i & 1) b[i / 2] = (uint8_t)(b[i / 2] << 4 | v);
        else b[i / 2] = (uint8_t)v;
    }
    return s[2 * n] == 0 || s[2 * n] == ' ' ? 0 : -1;
}

static void put_u64(char *o, uint64_t v) {
    char t[24];
    int k = 0;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) *o++ = t[--k];
    *o = 0;
}

static void print_sha(const char *pre, const uint8_t sha[32], const char *post) {
    char hx[65];
    put_hex(hx, sha, 32);
    efi_print_ascii(pre);
    efi_print_ascii(hx);
    efi_print_ascii(post);
}

static void free_stage(void) {
    if (g_stage) gBS->FreePages((uint64_t)(UINTN)g_stage, g_stage_pages);
    g_stage = 0;
    g_stage_pages = 0;
    g_stage_state = STAGE_NONE;
}

/* A buffer out (len set) for the SSH callbacks: printed text captured the same way as commands */
static size_t emit(char *out, size_t cap, const char *a, const char *b) {
    size_t n = 0;
    for (const char *p = a; p && *p && n < cap; p++) out[n++] = *p;
    for (const char *p = b; p && *p && n < cap; p++) out[n++] = *p;
    return n;
}

/* ---- push (SSH exec with stdin) ---- */

int ba_push_begin(const char *args, char *out, size_t cap, size_t *len) {
    *len = 0;
    while (*args == ' ') args++;
    uint64_t size = 0;
    int digits = 0;
    while (*args >= '0' && *args <= '9' && digits < 12) { size = size * 10 + (uint64_t)(*args++ - '0'); digits++; }
    while (*args == ' ') args++;
    if (!digits || size == 0 || size > STAGE_MAX || get_hex(args, g_stage_sha_want, 32) != 0) {
        *len = emit(out, cap, "  usage: push <size> <sha256> < image (size 1..64 MB)\r\n", 0);
        return 2;
    }
    free_stage();
    UINTN pages = (UINTN)((size + 4095) / 4096);
    uint64_t addr = 0;
    if (gBS->AllocatePages(0 /* AnyPages */, EfiLoaderData, pages, &addr) != EFI_SUCCESS) {
        *len = emit(out, cap, "  push: no memory for the stage\r\n", 0);
        return 1;
    }
    g_stage = (uint8_t *)(UINTN)addr;
    g_stage_pages = pages;
    g_stage_want = size;
    g_stage_got = 0;
    ba_sha256_init(&g_stage_ctx);
    g_stage_state = STAGE_RECEIVING;
    return BA_SSH_EXEC_STDIN;
}

void ba_push_data(const uint8_t *d, size_t n) {
    if (g_stage_state != STAGE_RECEIVING) return;
    uint64_t room = g_stage_want - (g_stage_got < g_stage_want ? g_stage_got : g_stage_want);
    size_t k = n < room ? n : (size_t)room;
    for (size_t i = 0; i < k; i++) g_stage[g_stage_got + i] = d[i];
    ba_sha256_update(&g_stage_ctx, d, n);          /* all of it: extra bytes fail the hash too */
    g_stage_got += n;
}

int ba_push_end(char *out, size_t cap, size_t *len) {
    char num[24], num2[24], msg[200];
    if (g_stage_state != STAGE_RECEIVING) { *len = emit(out, cap, "  push: not receiving\r\n", 0); return 1; }
    ba_sha256_final(&g_stage_ctx, g_stage_sha);
    put_u64(num, g_stage_got);
    put_u64(num2, g_stage_want);
    if (g_stage_got != g_stage_want) {
        free_stage();
        int m = 0;
        for (const char *p = "  push: size mismatch: got "; *p; p++) msg[m++] = *p;
        for (const char *p = num; *p; p++) msg[m++] = *p;
        for (const char *p = ", want "; *p; p++) msg[m++] = *p;
        for (const char *p = num2; *p; p++) msg[m++] = *p;
        msg[m] = 0;
        *len = emit(out, cap, msg, " (nothing staged)\r\n");
        efi_print_ascii(msg);
        efi_print_ascii("\r\n");
        return 1;
    }
    int same = 1;
    for (int i = 0; i < 32; i++) same &= g_stage_sha[i] == g_stage_sha_want[i];
    if (!same) {
        free_stage();
        *len = emit(out, cap, "  push: sha256 mismatch (nothing staged)\r\n", 0);
        efi_print_ascii("  push: sha256 mismatch (nothing staged)\r\n");
        return 1;
    }
    g_stage_state = STAGE_OK;
    char hx[65];
    put_hex(hx, g_stage_sha, 32);
    int m = 0;
    for (const char *p = "  push: staged "; *p; p++) msg[m++] = *p;
    for (const char *p = num; *p; p++) msg[m++] = *p;
    for (const char *p = " bytes, sha256 "; *p; p++) msg[m++] = *p;
    for (const char *p = hx; *p; p++) msg[m++] = *p;
    msg[m] = 0;
    *len = emit(out, cap, msg, "\r\n");
    efi_print_ascii(msg);
    efi_print_ascii("\r\n");
    return 0;
}

/* ---- this image: its file, its hash ---- */

/* The volume root and path this image was started from (NULL if it came from a buffer) */
static EFI_FILE_PROTOCOL *image_file_root(CHAR16 *path, int cap) {
    loaded_image *li = 0;
    if (gBS->HandleProtocol(gImageHandle, &gEfiLoadedImageProtocolGuid, (void **)&li) != EFI_SUCCESS || !li) return 0;
    if (!li->FilePath || !li->DeviceHandle) return 0;
    int n = 0;
    const uint8_t *p = (const uint8_t *)li->FilePath;
    for (int nodes = 0; nodes < 16; nodes++) {
        const EFI_DEVICE_PATH_PROTOCOL *dp = (const EFI_DEVICE_PATH_PROTOCOL *)p;
        UINTN l = (UINTN)dp->Length[0] | (UINTN)dp->Length[1] << 8;
        if (dp->Type == 0x7f || l < 4) break;
        if (dp->Type == 4 && dp->SubType == 4) {                 /* MEDIA / FILEPATH */
            const CHAR16 *c = (const CHAR16 *)(p + 4);
            for (UINTN i = 0; i < (l - 4) / 2 && c[i] && n < cap - 1; i++) {
                if (n && path[n - 1] == '\\' && c[i] == '\\') continue;
                path[n++] = c[i];
            }
        }
        p += l;
    }
    path[n] = 0;
    if (!n) return 0;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = 0;
    if (gBS->HandleProtocol(li->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (void **)&sfs) != EFI_SUCCESS || !sfs) return 0;
    EFI_FILE_PROTOCOL *root = 0;
    if (sfs->OpenVolume(sfs, &root) != EFI_SUCCESS) return 0;
    return root;
}

static int hash_image_file(uint8_t sha[32]) {
    CHAR16 path[260];
    EFI_FILE_PROTOCOL *root = image_file_root(path, 260), *f = 0;
    if (!root) return -1;
    int rc = -1;
    if (root->Open(root, &f, path, EFI_FILE_MODE_READ, 0) == EFI_SUCCESS) {
        static uint8_t buf[65536];
        ba_sha256_ctx c;
        ba_sha256_init(&c);
        for (;;) {
            UINTN n = sizeof(buf);
            if (f->Read(f, &n, buf) != EFI_SUCCESS) break;
            if (n == 0) { ba_sha256_final(&c, sha); rc = 0; break; }
            ba_sha256_update(&c, buf, n);
        }
        f->Close(f);
    }
    root->Close(root);
    return rc;
}

static const uint8_t *image_sha(void) {
    if (!g_image_sha_known && hash_image_file(g_image_sha) == 0) g_image_sha_known = 1;
    return g_image_sha_known ? g_image_sha : 0;
}

/* ---- the new image's start ---- */

void ba_reload_boot(void) {
    UINTN sz = sizeof(g_from);
    uint32_t attr = 0;
    if (gST->RuntimeServices->GetVariable(g_handoff_name, &g_handoff_guid, &attr, &sz, &g_from) != EFI_SUCCESS ||
        sz != sizeof(g_from) || g_from.magic != HANDOFF_MAGIC) {
        g_from.magic = 0;
        return;
    }
    gST->RuntimeServices->SetVariable(g_handoff_name, &g_handoff_guid, 0, 0, 0);   /* once only */
    for (int i = 0; i < 32; i++) g_image_sha[i] = g_from.new_sha[i];
    g_image_sha_known = 1;
    g_watchdog_armed = 1;
    g_from.old_build[sizeof(g_from.old_build) - 1] = 0;
    char num[24];
    put_u64(num, g_from.reloads);
    if (g_from.old_sha_known) print_sha("  reloaded from ", g_from.old_sha, "");
    else efi_print_ascii("  reloaded from an image of unknown hash");
    efi_print_ascii(" (");
    efi_print_ascii(g_from.old_build);
    efi_print_ascii("), reload #");
    efi_print_ascii(num);
    efi_print_ascii("\r\n");
    print_sha("  image sha256 ", g_image_sha, "\r\n");
    if (!g_from.via_ssh) ba_reload_healthy();
}

void ba_reload_healthy(void) {
    if (!g_watchdog_armed) return;
    ((watchdog_fn)gBS->SetWatchdogTimer)(0, 0, 0, 0);
    g_watchdog_armed = 0;
    efi_print_ascii("  reload: healthy, watchdog off\r\n");
}

/* ---- reload ---- */

/* An x86-64 EFI application image (PE32+)? */
static const char *pe_check(const uint8_t *b, uint64_t n) {
    if (n < 0x200 || b[0] != 'M' || b[1] != 'Z') return "not a PE image (no MZ)";
    uint32_t pe = (uint32_t)b[0x3c] | (uint32_t)b[0x3d] << 8 | (uint32_t)b[0x3e] << 16 | (uint32_t)b[0x3f] << 24;
    if ((uint64_t)pe + 0x5c > n || b[pe] != 'P' || b[pe + 1] != 'E' || b[pe + 2] || b[pe + 3]) return "not a PE image";
    if ((b[pe + 4] | b[pe + 5] << 8) != 0x8664) return "not an x86-64 image";
    if ((b[pe + 24] | b[pe + 25] << 8) != 0x20b) return "not PE32+";
    if ((b[pe + 24 + 68] | b[pe + 24 + 69] << 8) != 10) return "not an EFI application";
    return 0;
}

static void say(const char *a, const char *b) {
    efi_print_ascii(a);
    if (b) efi_print_ascii(b);
    efi_print_ascii("\r\n");
}

int ba_reload_cmd(const char *args, int via_ssh) {
    while (*args == ' ') args++;
    if (args[0] == '-' && args[1] == '-' && args[2] == 'i') return ba_reload_install();
    UINTN wd = WATCHDOG_DEFAULT;
    if (args[0] == '-' && args[1] == '-' && args[2] == 'w') {            /* --watchdog S */
        const char *p = args;
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        UINTN v = 0;
        while (*p >= '0' && *p <= '9' && v < 100000) v = v * 10 + (UINTN)(*p++ - '0');
        if (v < 10 || v > 3600) { say("  usage: reload [--watchdog 10..3600] | reload --install", 0); return 2; }
        wd = v;
    } else if (*args) {
        say("  usage: reload [--watchdog 10..3600] | reload --install", 0);
        return 2;
    }
    if (g_stage_state != STAGE_OK) { say("  reload: nothing staged (push first); still running this image", 0); return 1; }
    const char *bad = pe_check(g_stage, g_stage_want);
    if (bad) { say("  reload: staged image is ", bad); say("  reload: still running this image", 0); return 1; }
    EFI_HANDLE h = 0;
    EFI_STATUS st = gBS->LoadImage(0, gImageHandle, 0, g_stage, (UINTN)g_stage_want, &h);
    if (st != EFI_SUCCESS || !h) {
        char hx[20];
        uint8_t sb[8];
        for (int i = 0; i < 8; i++) sb[i] = (uint8_t)((uint64_t)st >> (56 - 8 * i));
        put_hex(hx, sb, 8);
        say("  reload: LoadImage failed, status 0x", hx);
        say("  reload: still running this image", 0);
        return 1;
    }
    print_sha("  reload: loaded ", g_stage_sha, ", starting it");
    say(via_ssh ? " once this session's output is out" : "", 0);
    g_pending = h;
    g_pending_watchdog = wd;
    if (!via_ssh) ba_reload_now();
    return 0;
}

int ba_reload_pending(void) { return g_pending != 0; }

void ba_reload_now(void) {
    if (!g_pending) return;
    ba_handoff ho;
    uint8_t *z = (uint8_t *)&ho;
    for (UINTN i = 0; i < sizeof(ho); i++) z[i] = 0;
    ho.magic = HANDOFF_MAGIC;
    ho.reloads = (g_from.magic ? g_from.reloads : 0) + 1;
    ho.via_ssh = (uint32_t)ba_ssh_server_enabled();
    const uint8_t *mine = image_sha();
    if (mine) { for (int i = 0; i < 32; i++) ho.old_sha[i] = mine[i]; ho.old_sha_known = 1; }
    for (int i = 0; i < 32; i++) ho.new_sha[i] = g_stage_sha[i];
    ho.stage_addr = (uint64_t)(UINTN)g_stage;
    ho.stage_size = g_stage_want;
    const char *b = "built " __DATE__ " " __TIME__;
    for (UINTN i = 0; b[i] && i < sizeof(ho.old_build) - 1; i++) ho.old_build[i] = b[i];
    if (gST->RuntimeServices->SetVariable(g_handoff_name, &g_handoff_guid, EFI_VARIABLE_BOOTSERVICE_ACCESS,
                                          sizeof(ho), &ho) != EFI_SUCCESS)
        efi_print_ascii("  reload: no handoff variable (the new image won't log where it came from)\r\n");

    ba_release_model();
    ba_mdns_stop();
    rtl8111_shutdown();           /* no NIC DMA into this image's rings once the new one runs */
    e1000e_shutdown();
    if (((watchdog_fn)gBS->SetWatchdogTimer)(g_pending_watchdog, 0x10001, 0, 0) != EFI_SUCCESS)
        efi_print_ascii("  reload: could not arm the watchdog\r\n");
    efi_print_ascii("  reload: StartImage\r\n");
    efi_log_flush();
    EFI_HANDLE h = g_pending;
    g_pending = 0;
    EFI_STATUS st = gBS->StartImage(h, 0, 0);
    /* The new image exited: it may have reused memory this image still uses. Start clean. */
    char hx[20];
    uint8_t sb[8];
    for (int i = 0; i < 8; i++) sb[i] = (uint8_t)((uint64_t)st >> (56 - 8 * i));
    put_hex(hx, sb, 8);
    say("  reload: the new image returned, status 0x", hx);
    ((unload_fn)gBS->UnloadImage)(h);
    efi_reboot();
}

/* reload --install: the running (pushed) image over the file this boot started from */
int ba_reload_install(void) {
    if (!g_from.magic || !g_from.stage_addr || !g_from.stage_size) {
        say("  reload --install: this image was not hot-reloaded; nothing to install", 0);
        return 1;
    }
    const uint8_t *img = (const uint8_t *)(UINTN)g_from.stage_addr;
    uint8_t sha[32];
    ba_sha256(img, g_from.stage_size, sha);
    int same = 1;
    for (int i = 0; i < 32; i++) same &= sha[i] == g_from.new_sha[i];
    if (!same) { say("  reload --install: the kept image no longer matches its hash; not installing", 0); return 1; }
    /* this image came from a buffer, so it has no file of its own: the boot volume's
     * removable-media path (what a USB boot starts) */
    CHAR16 path[260];
    EFI_FILE_PROTOCOL *root = image_file_root(path, 260);
    if (!root) {
        root = efi_fs_root();
        const char *d = "\\EFI\\BOOT\\BOOTX64.EFI";
        int i = 0;
        for (; d[i]; i++) path[i] = (CHAR16)d[i];
        path[i] = 0;
        if (!root) { say("  reload --install: no boot volume (netboot: promote on the boot server)", 0); return 1; }
    }
    EFI_FILE_PROTOCOL *f = 0;
    if (root->Open(root, &f, path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0) == EFI_SUCCESS) f->Delete(f);
    EFI_STATUS st = root->Open(root, &f, path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    if (st == EFI_SUCCESS) {
        UINTN n = (UINTN)g_from.stage_size;
        st = f->Write(f, &n, (void *)img);
        if (st == EFI_SUCCESS && n != g_from.stage_size) st = EFI_DEVICE_ERROR;
        f->Flush(f);
        f->Close(f);
    }
    if (st != EFI_SUCCESS) { say("  reload --install: write failed", 0); return 1; }
    print_sha("  reload --install: installed ", g_from.new_sha, " as the boot image\r\n");
    return 0;
}

/* `version`: build, commit, image hash, reload chain */
void ba_reload_version(void) {
    efi_print_ascii("  BootAI, built " __DATE__ " " __TIME__ ", commit " BA_BUILD_COMMIT "\r\n");
    const uint8_t *sha = image_sha();
    if (sha) print_sha("  image sha256 ", sha, g_from.magic ? " (hot-reloaded)\r\n" : "\r\n");
    else efi_print_ascii("  image sha256 not known (its file can't be read)\r\n");
    if (g_from.magic) {
        char num[24];
        put_u64(num, g_from.reloads);
        efi_print_ascii("  reloads since boot: ");
        efi_print_ascii(num);
        efi_print_ascii("\r\n");
    }
}
