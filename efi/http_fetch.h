/*
 * http_fetch.h — HTTP/1.0 GET over BootAI's own TCP (ns_tcp), streamed into
 * one AllocatePages buffer (model weights over the network).
 */

#ifndef BOOTAI_HTTP_FETCH_H
#define BOOTAI_HTTP_FETCH_H

#include <stdint.h>

/* ba_http_parse_head results */
#define BA_HTTP_HEAD_OK        0
#define BA_HTTP_HEAD_MORE      1    /* no blank line yet: read more */
#define BA_HTTP_ERR_STATUS    -1    /* not "HTTP/1.x NNN" */
#define BA_HTTP_ERR_CHUNKED   -2    /* Transfer-Encoding: refused */
#define BA_HTTP_ERR_NOLENGTH  -3    /* no (valid) Content-Length */
#define BA_HTTP_ERR_TOOBIG    -4    /* head longer than the caller's buffer */

/* ba_http_fetch results */
#define BA_FETCH_OK            0
#define BA_FETCH_ERR_URL      -10   /* not http://a.b.c.d[:port]/path */
#define BA_FETCH_ERR_NET      -11   /* no ns_* stack up */
#define BA_FETCH_ERR_CONNECT  -12
#define BA_FETCH_ERR_HEAD     -13   /* bad or unsupported response head */
#define BA_FETCH_ERR_HTTP     -14   /* status not 200 */
#define BA_FETCH_ERR_NOMEM    -15   /* body does not fit in free RAM */
#define BA_FETCH_ERR_SHORT    -16   /* connection ended or stalled early */

/*
 * Parse "http://a.b.c.d[:port][/path]". IPv4 literals only: the ns_* stack
 * has no DNS. Returns 0 on success; path gets at least "/".
 */
int ba_http_parse_url(const char *url, uint8_t ip[4], uint16_t *port,
                      char *path, int path_max);

/*
 * Parse a response head in buf[0..len). On BA_HTTP_HEAD_OK: *status is the
 * code, *content_length the body size, *head_len the bytes up to and
 * including the blank line (the body starts there). A non-200 response may
 * have no Content-Length: then *content_length is UINT64_MAX.
 */
int ba_http_parse_head(const char *buf, int len, int *status,
                       uint64_t *content_length, int *head_len);

/*
 * GET url into a fresh AllocatePages buffer (EfiLoaderData), sized from
 * Content-Length. On BA_FETCH_OK the caller owns *buf and frees it with
 * FreePages((size + 4095) / 4096). Prints progress every 64 MB.
 */
int ba_http_fetch(const char *url, void **buf, uint64_t *size);

/*
 * The same GET as a stream, so the body can be used while it arrives (ba_netload decodes an
 * .ingot during its download): open reads the head and allocates the body buffer; pump polls
 * the network until `want` bytes of the body are in (want 0: take what is waiting and return);
 * finish waits for the rest, closes and hands the buffer over as ba_http_fetch does (it frees
 * it itself when the body came up short). One stream at a time.
 */
typedef struct {
    uint8_t  *buf;          /* body buffer, filled from the start */
    uint64_t  size;         /* Content-Length */
    uint64_t  pages;
    int       failed;       /* connection ended or stalled before size */
    uint64_t  t0, per_ms, ms, next_report;
} ba_http_stream;

int ba_http_stream_open(const char *url, ba_http_stream *st);
uint64_t ba_http_stream_have(const ba_http_stream *st);
int ba_http_stream_pump(ba_http_stream *st, uint64_t want);
int ba_http_stream_finish(ba_http_stream *st, void **buf, uint64_t *size);

const char *ba_http_strerror(int rc);

/* TSC ticks per ms (measured once against a 10 ms Stall) */
uint64_t ba_tsc_per_ms(void);

#endif /* BOOTAI_HTTP_FETCH_H */
