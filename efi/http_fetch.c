/*
 * http_fetch.c — ba_http_fetch: HTTP/1.0 GET over ns_tcp, streamed into one
 * AllocatePages buffer. The fetch buffer is the caller's final buffer (the
 * model loader keeps it), so a model needs RAM for one copy only.
 */

#include "efi.h"
#include "ns_net.h"
#include "http_fetch.h"

/* Static: the connection carries a 64 KB rx buffer */
static ns_tcp_conn g_fetch_conn;

#define FETCH_IDLE_US   15000000   /* 15 s with no byte: give up */
#define FETCH_POLL_US   20
#define FETCH_REPORT    (64ull << 20)

static uint64_t rdtsc64(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* TSC ticks per ms, measured once against a 10 ms Stall */
static uint64_t tsc_per_ms(void) {
    static uint64_t per_ms;
    if (!per_ms) {
        uint64_t t0 = rdtsc64();
        gBS->Stall(10000);
        per_ms = (rdtsc64() - t0) / 10;
        if (!per_ms) per_ms = 1;
    }
    return per_ms;
}

static int put_str(char *dst, int at, int max, const char *s) {
    while (*s && at < max - 1) dst[at++] = *s++;
    dst[at] = 0;
    return at;
}

static int put_u64(char *dst, int at, int max, uint64_t v) {
    char tmp[21];
    int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n && at < max - 1) dst[at++] = tmp[--n];
    dst[at] = 0;
    return at;
}

static void print_u64(uint64_t v) {
    char b[24];
    put_u64(b, 0, sizeof(b), v);
    efi_print_ascii(b);
}

/* One frame if there is one; a short stall if not. Returns 1 on a frame. */
static int poll_once(void) {
    int before = ns_poll_rx_count();
    ns_poll();
    if (ns_poll_rx_count() != before) return 1;
    gBS->Stall(FETCH_POLL_US);
    return 0;
}

int ba_http_fetch(const char *url, void **out, uint64_t *out_size) {
    uint8_t ip[4];
    uint16_t port;
    char path[512];
    *out = 0;
    *out_size = 0;

    if (ba_http_parse_url(url, ip, &port, path, (int)sizeof(path)) != 0)
        return BA_FETCH_ERR_URL;
    if (!ns_is_ready()) return BA_FETCH_ERR_NET;

    ns_tcp_conn *c = &g_fetch_conn;
    if (ns_tcp_connect(ip, port, c, 5000) != 0) return BA_FETCH_ERR_CONNECT;

    char req[700];
    int n = put_str(req, 0, (int)sizeof(req), "GET ");
    n = put_str(req, n, (int)sizeof(req), path);
    n = put_str(req, n, (int)sizeof(req), " HTTP/1.0\r\nHost: ");
    for (int i = 0; i < 4; i++) {
        n = put_u64(req, n, (int)sizeof(req), ip[i]);
        n = put_str(req, n, (int)sizeof(req), i < 3 ? "." : ":");
    }
    n = put_u64(req, n, (int)sizeof(req), port);
    n = put_str(req, n, (int)sizeof(req), "\r\nUser-Agent: BootAI\r\n\r\n");
    if (ns_tcp_send(c, req, n) != n) { ns_tcp_close(c); return BA_FETCH_ERR_CONNECT; }

    /* Head: accumulate in rx_buf until the blank line */
    int status = 0, head_len = 0, rc;
    uint64_t cl = 0;
    uint64_t idle = 0;
    for (;;) {
        rc = ba_http_parse_head((const char *)c->rx_buf, c->rx_len, &status, &cl, &head_len);
        if (rc != BA_HTTP_HEAD_MORE) break;
        if (c->rx_len >= NS_TCP_RX_BUF_SIZE) { rc = BA_HTTP_ERR_TOOBIG; break; }
        if (c->rx_fin || c->state == NS_TCP_CLOSED) { rc = BA_HTTP_ERR_STATUS; break; }
        if (poll_once()) idle = 0;
        else if ((idle += FETCH_POLL_US) > FETCH_IDLE_US) { rc = BA_HTTP_ERR_STATUS; break; }
    }
    if (rc != BA_HTTP_HEAD_OK) {
        efi_print_ascii("  fetch: ");
        efi_print_ascii(ba_http_strerror(rc));
        efi_print_ascii("\r\n");
        ns_tcp_close(c);
        return BA_FETCH_ERR_HEAD;
    }
    if (status != 200) {
        efi_print_ascii("  fetch: HTTP ");
        print_u64((uint64_t)status);
        efi_print_ascii("\r\n");
        ns_tcp_close(c);
        return BA_FETCH_ERR_HTTP;
    }

    /* One allocation for the whole body (at least one page for a 0-byte file) */
    UINTN pages = (UINTN)((cl + 4095) / 4096);
    if (!pages) pages = 1;
    uint64_t addr = 0;
    if (gBS->AllocatePages(0 /* AllocateAnyPages */, EfiLoaderData, pages, &addr) != EFI_SUCCESS) {
        efi_print_ascii("  fetch: ");
        print_u64(cl >> 20);
        efi_print_ascii(" MB does not fit in free RAM\r\n");
        ns_tcp_close(c);
        return BA_FETCH_ERR_NOMEM;
    }
    uint8_t *buf = (uint8_t *)(UINTN)addr;

    /* Body bytes that came with the head, then the rest straight into buf */
    uint64_t have = (uint64_t)(c->rx_len - head_len);
    if (have > cl) have = cl;
    for (uint64_t i = 0; i < have; i++) buf[i] = c->rx_buf[head_len + i];
    c->rx_len = 0;
    ns_tcp_set_sink(c, buf, cl, have);

    uint64_t per_ms = tsc_per_ms();
    uint64_t t0 = rdtsc64();
    uint64_t next_report = FETCH_REPORT;
    idle = 0;
    while (c->sink_len < cl) {
        if (c->rx_fin || c->state == NS_TCP_CLOSED) break;
        if (poll_once()) idle = 0;
        else if ((idle += FETCH_POLL_US) > FETCH_IDLE_US) break;
        if (c->sink_len >= next_report) {
            efi_print_ascii("  fetch: ");
            print_u64(c->sink_len >> 20);
            efi_print_ascii(" / ");
            print_u64(cl >> 20);
            efi_print_ascii(" MB\r\n");
            next_report += FETCH_REPORT;
        }
    }
    uint64_t got = c->sink_len;
    uint64_t ms = (rdtsc64() - t0) / per_ms;
    c->sink = 0;
    ns_tcp_close(c);

    if (got != cl) {
        efi_print_ascii("  fetch: body ended at ");
        print_u64(got);
        efi_print_ascii(" of ");
        print_u64(cl);
        efi_print_ascii(" bytes\r\n");
        gBS->FreePages(addr, pages);
        return BA_FETCH_ERR_SHORT;
    }

    efi_print_ascii("  fetch: ");
    print_u64(cl);
    efi_print_ascii(" bytes in ");
    print_u64(ms);
    efi_print_ascii(" ms");
    if (ms > 0 && cl >= (1u << 20)) {
        efi_print_ascii(" (");
        print_u64((cl * 1000 / ms) >> 20);
        efi_print_ascii(" MB/s)");
    }
    efi_print_ascii("\r\n");

    *out = buf;
    *out_size = cl;
    return BA_FETCH_OK;
}
