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
#include "../model/ingot_decode.h"
#include "../model/st_to_btw.h"
#include "ba_ap.h"

void *memcpy(void *dest, const void *src, size_t n);

/* efi/ingot_libc.c: Ingot threads on the APs while on, idle(ctx) from boot-core waits */
void ba_ingot_threads_on(int on, void (*idle)(void *), void *ctx);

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

static int same_sha(const uint8_t *a, const uint8_t *b) {
    int same = 1;
    for (int i = 0; i < 32; i++) same &= a[i] == b[i];
    return same;
}

static uint64_t rdtsc64(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void print_rate(uint64_t bytes, uint64_t ms) {
    print_u64(bytes >> 20);
    efi_print_ascii(" MB in ");
    print_u64(ms);
    efi_print_ascii(" ms");
    if (ms) {
        efi_print_ascii(" (");
        print_u64((bytes * 1000 / ms) >> 20);
        efi_print_ascii(" MB/s)");
    }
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
    if (!same_sha(got, e->sha256)) {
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

/* ---- .ingot: decoded while it downloads ---- */

typedef struct {
    ba_http_stream st;
    uint64_t       pos;        /* .ingot bytes handed to the decoder */
    uint64_t       t0, per_ms, next_report;
    uint64_t       wait_ticks; /* time waiting on the network */
} ingot_feed;

/* Ingot's read callback: the next bytes of the download, waiting for them if needed */
static int feed_read(void *ctx, void *buf, size_t n, size_t *got) {
    ingot_feed *f = ctx;
    *got = 0;
    if (f->pos >= f->st.size) return 0;                      /* end of the .ingot */
    uint64_t want = f->pos + n < f->st.size ? f->pos + n : f->st.size;
    if (ba_http_stream_have(&f->st) < want) {
        uint64_t t = rdtsc64();
        ba_http_stream_pump(&f->st, want);
        f->wait_ticks += rdtsc64() - t;
    }
    uint64_t have = ba_http_stream_have(&f->st);
    if (have <= f->pos) return -9;                           /* -INGOT_ETRUNCATED: download died */
    uint64_t take = have - f->pos < n ? have - f->pos : n;
    memcpy(buf, f->st.buf + f->pos, (size_t)take);
    f->pos += take;
    *got = (size_t)take;
    return 0;
}

/* Ingot's progress callback: keep the download moving; a line every 128 MB */
static void feed_progress(void *ctx, uint64_t done, uint64_t total) {
    ingot_feed *f = ctx;
    if (ba_http_stream_have(&f->st) < f->st.size) ba_http_stream_pump(&f->st, 0);
    if (done >= f->next_report && done < total) {
        efi_print_ascii("  ingot: ");
        print_u64(done >> 20);
        efi_print_ascii(" / ");
        print_u64(total >> 20);
        efi_print_ascii(" MB decoded\r\n");
        f->next_report += 128ull << 20;
    }
}

/* Ingot's idle hook: a wait on the boot core (the output thread is behind) keeps the download
 * moving */
static void feed_idle(void *ctx) {
    ingot_feed *f = ctx;
    if (ba_http_stream_have(&f->st) < f->st.size) ba_http_stream_pump(&f->st, 0);
}

/*
 * Fetch model.safetensors.ingot and decode it while it arrives into the original
 * model.safetensors (Ingot checks every tensor and the file SHA-256; we check the rebuilt file
 * against the manifest, and the .ingot too when something failed), then lay it out as a bf16
 * .btw. On success the caller owns *btw (AllocatePages, *btw_size bytes).
 */
static int ingot_fetch_decode(const char *dir, const ba_manifest_entry *ei, const ba_manifest_entry *es,
                              const ba_manifest_entry *ec, void **btw, uint64_t *btw_size) {
    void *cbuf = 0;
    uint64_t csize = 0;
    if (!fetch_checked(dir, ec, &cbuf, &csize)) return 0;
    ba_hf_config cfg;
    int rc = ba_hf_config_parse((const char *)cbuf, (int)csize, &cfg);
    free_buf(cbuf, csize);
    if (rc != BA_ST_OK) {
        efi_print_ascii("  netload: ");
        efi_print_ascii(ba_st_strerror(rc));
        efi_print_ascii("\r\n");
        return 0;
    }

    /* The rebuilt safetensors file */
    UINTN spages = (UINTN)((es->size + 4095) / 4096);
    uint64_t saddr = 0;
    if (!spages || gBS->AllocatePages(0, EfiLoaderData, spages, &saddr) != EFI_SUCCESS) {
        efi_print_ascii("  netload: no RAM for model.safetensors\r\n");
        return 0;
    }
    uint8_t *sbuf = (uint8_t *)(UINTN)saddr;

    char url[URL_MAX];
    static ingot_feed f;
    if (url_join(url, dir, ei->name, 0) != 0) { gBS->FreePages(saddr, spages); return 0; }
    efi_print_ascii("  netload: ");
    efi_print_ascii(ei->name);
    efi_print_ascii(" (");
    print_u64(ei->size >> 20);
    efi_print_ascii(" MB) -> model.safetensors (");
    print_u64(es->size >> 20);
    efi_print_ascii(" MB), decoded while it downloads\r\n");
    rc = ba_http_stream_open(url, &f.st);
    if (rc != BA_FETCH_OK) {
        efi_print_ascii("  netload: ");
        efi_print_ascii(ei->name);
        efi_print_ascii(": ");
        efi_print_ascii(ba_http_strerror(rc));
        efi_print_ascii("\r\n");
        gBS->FreePages(saddr, spages);
        return 0;
    }
    f.pos = 0;
    f.wait_ticks = 0;
    f.per_ms = f.st.per_ms;
    f.next_report = 128ull << 20;
    f.t0 = rdtsc64();

    /* A second core takes Ingot's output thread: the rebuilt file's SHA-256 beside the decode */
    int threads = ba_ap_start() > 0 ? 2 : 1;
    if (threads > 1) {
        efi_print_ascii("  ingot: 2 cores (the file SHA-256 on the second)\r\n");
        ba_ingot_threads_on(1, feed_idle, &f);
    } else {
        efi_print_ascii("  ingot: 1 core (");
        efi_print_ascii(ba_ap_why());
        efi_print_ascii(")\r\n");
    }
    ba_ingot_result res;
    int drc = f.st.size == ei->size
            ? ba_ingot_decode(feed_read, &f, feed_progress, &f, threads, sbuf, es->size, &res)
            : 1;
    ba_ingot_threads_on(0, 0, 0);
    uint64_t dec_ms = (rdtsc64() - f.t0) / f.per_ms;
    void *ibuf = 0;
    uint64_t isize = 0;
    int frc = ba_http_stream_finish(&f.st, &ibuf, &isize);      /* prints the fetch rate */

    if (drc == 1 || frc != BA_FETCH_OK) {
        if (ibuf) free_buf(ibuf, isize);
        efi_print_ascii(drc == 1 ? "  model: size mismatch on " : "  netload: download failed: ");
        efi_print_ascii(ei->name);
        efi_print_ascii("\r\n");
        gBS->FreePages(saddr, spages);
        return 0;
    }
    /* On success the rebuilt file's SHA-256 = the manifest's original covers every byte, so the
     * .ingot is hashed only when something failed: a damaged download then reports as such and
     * not as a bad file */
    if (drc != 0 || res.size != es->size || !same_sha(res.sha256, es->sha256)) {
        uint8_t got[32];
        ba_sha256((const uint8_t *)ibuf, isize, got);
        free_buf(ibuf, isize);
        if (isize != ei->size || !same_sha(got, ei->sha256)) {
            efi_print_ascii("  model: sha256 MISMATCH on ");
            efi_print_ascii(ei->name);
            efi_print_ascii(": got ");
            print_hex(got, 32);
        } else if (drc != 0) {
            efi_print_ascii("  ingot: decode failed: ");
            efi_print_ascii(ba_ingot_strerror(drc));
        } else {
            efi_print_ascii("  model: sha256 MISMATCH on model.safetensors (rebuilt): got ");
            print_hex(res.sha256, 32);
        }
        efi_print_ascii("\r\n");
        gBS->FreePages(saddr, spages);
        return 0;
    }
    free_buf(ibuf, isize);
    efi_print_ascii("  ingot: decoded ");
    print_rate(res.size, dec_ms);
    efi_print_ascii(", held ");
    print_u64(res.held_peak >> 20);
    efi_print_ascii(" MB; of that: network wait ");
    print_u64(f.wait_ticks / f.per_ms);
    efi_print_ascii(" ms\r\n");
    efi_print_ascii("  model: sha256 ok (rebuilt model.safetensors = original)\r\n");

    /* bf16 .btw, then the safetensors buffer goes */
    uint64_t t1 = rdtsc64();
    uint64_t bsize = ba_btw_size(&cfg);
    UINTN bpages = (UINTN)((bsize + 4095) / 4096);
    uint64_t baddr = 0;
    if (gBS->AllocatePages(0, EfiLoaderData, bpages, &baddr) != EFI_SUCCESS) {
        efi_print_ascii("  netload: no RAM for the model layout\r\n");
        gBS->FreePages(saddr, spages);
        return 0;
    }
    const char *bad = "";
    rc = ba_st_to_btw(sbuf, es->size, &cfg, (void *)(UINTN)baddr, bsize, &bad);
    gBS->FreePages(saddr, spages);
    if (rc != BA_ST_OK) {
        efi_print_ascii("  netload: model.safetensors: ");
        efi_print_ascii(ba_st_strerror(rc));
        efi_print_ascii(" ");
        efi_print_ascii(bad);
        efi_print_ascii("\r\n");
        gBS->FreePages(baddr, bpages);
        return 0;
    }
    efi_print_ascii("  ingot: bf16 layout ");
    print_rate(bsize, (rdtsc64() - t1) / f.per_ms);
    efi_print_ascii("\r\n");
    *btw = (void *)(UINTN)baddr;
    *btw_size = bsize;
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
    /* model.btw (raw weights: the smoke test), or the .ingot the library holds */
    int iw = n > 0 ? ba_manifest_find(ents, n, "model.btw") : -1;
    int ii = n > 0 ? ba_manifest_find(ents, n, "model.safetensors.ingot") : -1;
    int is = n > 0 ? ba_manifest_find(ents, n, "model.safetensors") : -1;
    int ic = n > 0 ? ba_manifest_find(ents, n, "config.json") : -1;
    int iv = n > 0 ? ba_manifest_find(ents, n, "vocab.btv") : -1;
    int ingot = iw < 0 && ii >= 0 && is >= 0 && ic >= 0;
    if ((iw < 0 && !ingot) || iv < 0) {
        efi_print_ascii("  netload: manifest bad, or no model.btw / model.safetensors.ingot"
                        " (+ model.safetensors, config.json) / vocab.btv\r\n");
        return 0;
    }

    uint64_t t0 = rdtsc64();
    void *wbuf = 0, *vbuf = 0;
    uint64_t wsize = 0, vsize = 0;
    if (!fetch_checked(dir, &ents[iv], &vbuf, &vsize)) return 0;
    if (ingot ? !ingot_fetch_decode(dir, &ents[ii], &ents[is], &ents[ic], &wbuf, &wsize)
              : !fetch_checked(dir, &ents[iw], &wbuf, &wsize)) {
        free_buf(vbuf, vsize);
        return 0;
    }
    if (!ingot) efi_print_ascii("  model: sha256 ok\r\n");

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
    efi_print_ascii(" MB");
    if (ingot) {
        efi_print_ascii(" from .ingot in ");
        print_u64((rdtsc64() - t0) / ba_tsc_per_ms());
        efi_print_ascii(" ms");
    }
    efi_print_ascii("\r\n");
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
