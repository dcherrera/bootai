/*
 * model_fetch.c — ba_netload: a model's files over HTTP, size + SHA-256
 * checked against its manifest, then loaded from the fetched buffers (the
 * loader keeps them: one copy of the weights in RAM).
 */

#include "efi.h"
#include "http_fetch.h"
#include "model_fetch.h"
#include "ba_sha256.h"
#include "../model/model.h"

extern ba_model     *g_model;
extern ba_tokenizer *g_tok;
const char *efi_get_model_store(void);

#define URL_MAX 512

char g_model_id[64] = "bootai";

/* "bootai-" + the last path component of name (a URL's folder, or a name) */
void ba_set_model_id(const char *name) {
    const char *start = name, *end = name;
    for (const char *p = name; *p; p++) {
        if (*p == '/' && p[1]) start = p + 1;
        if (*p != '/') end = p + 1;
    }
    const char *pre = "bootai-";
    int n = 0;
    while (pre[n]) { g_model_id[n] = pre[n]; n++; }
    for (const char *p = start; p < end && n < (int)sizeof(g_model_id) - 1; p++) {
        char c = *p;
        g_model_id[n++] = (c == '"' || c == '\\' || c < ' ') ? '_' : c;
    }
    g_model_id[n] = 0;
}

static int url_join(char *dst, const char *base, const char *a, const char *b) {
    int n = 0;
    for (const char *parts[3] = { base, a, b }, **pp = parts; pp < parts + 3; pp++)
        for (const char *s = *pp; s && *s; s++) {
            if (n >= URL_MAX - 1) return -1;
            dst[n++] = *s;
        }
    dst[n] = 0;
    return 0;
}

static void print_hex(const uint8_t *b, int n) {
    char s[3] = { 0, 0, 0 };
    for (int i = 0; i < n; i++) {
        s[0] = "0123456789abcdef"[b[i] >> 4];
        s[1] = "0123456789abcdef"[b[i] & 15];
        efi_print_ascii(s);
    }
}

static void print_u64(uint64_t v) {
    char tmp[21], out[21];
    int n = 0, m = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) out[m++] = tmp[--n];
    out[m] = 0;
    efi_print_ascii(out);
}

/* ba_http_fetch allocates at least one page, even for an empty body */
static void free_buf(void *buf, uint64_t size) {
    UINTN pages = (UINTN)((size + 4095) / 4096);
    if (buf) gBS->FreePages((uint64_t)(UINTN)buf, pages ? pages : 1);
}

/* Fetch dir/name and check it against its manifest entry */
static int fetch_checked(const char *dir, const ba_manifest_entry *e, void **buf, uint64_t *size) {
    char url[URL_MAX];
    if (url_join(url, dir, e->name, 0) != 0) return 0;
    efi_print_ascii("  netload: ");
    efi_print_ascii(e->name);
    efi_print_ascii(" (");
    print_u64(e->size >> 20);
    efi_print_ascii(" MB)\r\n");
    int rc = ba_http_fetch(url, buf, size);
    if (rc != BA_FETCH_OK) {
        efi_print_ascii("  netload: ");
        efi_print_ascii(e->name);
        efi_print_ascii(": ");
        efi_print_ascii(ba_http_strerror(rc));
        efi_print_ascii("\r\n");
        return 0;
    }
    if (*size != e->size) {
        efi_print_ascii("  model: size mismatch on ");
        efi_print_ascii(e->name);
        efi_print_ascii("\r\n");
        free_buf(*buf, *size);
        *buf = 0;
        return 0;
    }
    uint8_t got[32];
    ba_sha256(*buf, *size, got);
    int same = 1;
    for (int i = 0; i < 32; i++) same &= got[i] == e->sha256[i];
    if (!same) {
        efi_print_ascii("  model: sha256 MISMATCH on ");
        efi_print_ascii(e->name);
        efi_print_ascii(": got ");
        print_hex(got, 32);
        efi_print_ascii("\r\n");
        free_buf(*buf, *size);
        *buf = 0;
        return 0;
    }
    return 1;
}

int ba_netload(const char *spec) {
    char dir[URL_MAX];
    const char *s = spec;
    while (*s == ' ') s++;
    if (s[0] == 'h' && s[1] == 't' && s[2] == 't' && s[3] == 'p' && s[4] == ':') {
        if (url_join(dir, s, 0, 0) != 0) return 0;
    } else {
        const char *store = efi_get_model_store();
        if (!store || !*store) {
            efi_print_ascii("  netload: no model_store= in the config (or give a URL)\r\n");
            return 0;
        }
        int sl = 0;
        while (store[sl]) sl++;
        if (url_join(dir, store, store[sl - 1] == '/' ? "" : "/", s) != 0) return 0;
    }
    int dl = 0;
    while (dir[dl]) dl++;
    if (dl && dir[dl - 1] != '/') {
        if (dl >= URL_MAX - 1) return 0;
        dir[dl++] = '/';
        dir[dl] = 0;
    }

    /* Manifest */
    char url[URL_MAX];
    if (url_join(url, dir, "manifest", 0) != 0) return 0;
    void *mbuf = 0;
    uint64_t msize = 0;
    int rc = ba_http_fetch(url, &mbuf, &msize);
    if (rc != BA_FETCH_OK) {
        efi_print_ascii("  netload: manifest: ");
        efi_print_ascii(ba_http_strerror(rc));
        efi_print_ascii("\r\n");
        return 0;
    }
    ba_manifest_entry ents[BA_MANIFEST_MAX];
    int n = msize > 8192 ? -1 : ba_manifest_parse((const char *)mbuf, (int)msize, ents, BA_MANIFEST_MAX);
    free_buf(mbuf, msize);
    int iw = n > 0 ? ba_manifest_find(ents, n, "model.btw") : -1;
    int iv = n > 0 ? ba_manifest_find(ents, n, "vocab.btv") : -1;
    if (iw < 0 || iv < 0) {
        efi_print_ascii("  netload: manifest bad or missing model.btw / vocab.btv\r\n");
        return 0;
    }

    void *wbuf = 0, *vbuf = 0;
    uint64_t wsize = 0, vsize = 0;
    if (!fetch_checked(dir, &ents[iw], &wbuf, &wsize)) return 0;
    if (!fetch_checked(dir, &ents[iv], &vbuf, &vsize)) { free_buf(wbuf, wsize); return 0; }
    efi_print_ascii("  model: sha256 ok\r\n");

    ba_model *m = ba_model_load_buffer(wbuf, wsize);          /* frees wbuf on failure */
    if (!m) { free_buf(vbuf, vsize); efi_print_ascii("  netload: model.btw did not load\r\n"); return 0; }
    ba_tokenizer *t = ba_tokenizer_load_buffer(vbuf, vsize);  /* frees vbuf on failure */
    if (!t) { ba_model_free(m); efi_print_ascii("  netload: vocab.btv did not load\r\n"); return 0; }
    /* The embedding may be padded past the tokenizer (Qwen: 151936 vs 151665) */
    if (ba_tokenizer_vocab_size(t) > m->config.vocab_size) {
        efi_print_ascii("  netload: vocab.btv has more tokens than the model\r\n");
        ba_tokenizer_free(t);
        ba_model_free(m);
        return 0;
    }

    if (g_tok) ba_tokenizer_free(g_tok);
    if (g_model) ba_model_free(g_model);
    g_model = m;
    g_tok = t;
    ba_set_model_id(s);
    efi_print_ascii("  netload: loaded ");
    print_u64((uint64_t)m->config.n_layers);
    efi_print_ascii(" layers, ");
    print_u64((uint64_t)m->config.vocab_size);
    efi_print_ascii(" vocab, ");
    print_u64(wsize >> 20);
    efi_print_ascii(" MB\r\n");
    return 1;
}

int ba_netget(const char *url) {
    void *buf = 0;
    uint64_t size = 0;
    int rc = ba_http_fetch(url, &buf, &size);
    if (rc != BA_FETCH_OK) {
        efi_print_ascii("  netget: ");
        efi_print_ascii(ba_http_strerror(rc));
        efi_print_ascii("\r\n");
        return 0;
    }
    uint8_t h[32];
    ba_sha256(buf, size, h);
    efi_print_ascii("  netget: ");
    print_u64(size);
    efi_print_ascii(" bytes sha256 ");
    print_hex(h, 32);
    efi_print_ascii("\r\n");
    free_buf(buf, size);
    return 1;
}
