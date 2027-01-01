/*
 * http_parse.c — URL and HTTP response-head parsing for ba_http_fetch.
 * Pure functions (no UEFI calls), so the host tests build them as is.
 */

#include "http_fetch.h"

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* Case-insensitive: does line[0..n) start with name (which ends in ':')? */
static int header_is(const char *line, int n, const char *name) {
    int i = 0;
    for (; name[i]; i++)
        if (i >= n || lower((unsigned char)line[i]) != name[i]) return 0;
    return i;
}

int ba_http_parse_url(const char *url, uint8_t ip[4], uint16_t *port,
                      char *path, int path_max) {
    const char *p = url;
    const char *scheme = "http://";
    for (int i = 0; scheme[i]; i++, p++)
        if (lower((unsigned char)*p) != scheme[i]) return -1;

    for (int o = 0; o < 4; o++) {
        int v = 0, digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 3) { v = v * 10 + (*p++ - '0'); digits++; }
        if (!digits || v > 255) return -1;
        ip[o] = (uint8_t)v;
        if (o < 3 && *p++ != '.') return -1;
    }

    uint32_t pt = 80;
    if (*p == ':') {
        p++;
        pt = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 6) { pt = pt * 10 + (uint32_t)(*p++ - '0'); digits++; }
        if (!digits || pt == 0 || pt > 65535) return -1;
    }
    *port = (uint16_t)pt;

    if (*p != '/' && *p != '\0') return -1;
    if (*p == '\0') p = "/";
    int n = 0;
    while (p[n]) {
        if (p[n] <= ' ' || p[n] == 0x7F) return -1;   /* no spaces/controls in a request line */
        n++;
    }
    if (n + 1 > path_max) return -1;
    for (int i = 0; i <= n; i++) path[i] = p[i];
    return 0;
}

int ba_http_parse_head(const char *buf, int len, int *status,
                       uint64_t *content_length, int *head_len) {
    /* Find the end of the head: an empty line */
    int end = -1;
    for (int i = 0; i < len; i++) {
        if (buf[i] != '\n') continue;
        if (i + 1 < len && buf[i + 1] == '\n') { end = i + 2; break; }
        if (i + 2 < len && buf[i + 1] == '\r' && buf[i + 2] == '\n') { end = i + 3; break; }
    }
    if (end < 0) return BA_HTTP_HEAD_MORE;

    /* Status line: HTTP/1.x NNN */
    if (end < 13 || header_is(buf, end, "http/1.") == 0 ||
        (buf[7] != '0' && buf[7] != '1') || buf[8] != ' ')
        return BA_HTTP_ERR_STATUS;
    int code = 0;
    for (int i = 9; i < 12; i++) {
        if (buf[i] < '0' || buf[i] > '9') return BA_HTTP_ERR_STATUS;
        code = code * 10 + (buf[i] - '0');
    }
    if (buf[12] != ' ' && buf[12] != '\r' && buf[12] != '\n') return BA_HTTP_ERR_STATUS;

    uint64_t cl = UINT64_MAX;
    int line = 0;
    while (line < end && buf[line] != '\n') line++;
    line++;
    while (line < end) {
        int eol = line;
        while (eol < end && buf[eol] != '\n') eol++;
        int n = eol - line;
        if (n > 0 && buf[line + n - 1] == '\r') n--;
        if (n == 0) break;   /* the blank line */

        int k;
        if ((k = header_is(buf + line, n, "transfer-encoding:")) > 0)
            return BA_HTTP_ERR_CHUNKED;
        if ((k = header_is(buf + line, n, "content-length:")) > 0) {
            const char *v = buf + line + k;
            const char *ve = buf + line + n;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            uint64_t x = 0;
            int digits = 0;
            while (v < ve && *v >= '0' && *v <= '9') {
                if (++digits > 15) return BA_HTTP_ERR_NOLENGTH;   /* > 1 PB: nonsense */
                x = x * 10 + (uint64_t)(*v++ - '0');
            }
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            if (!digits || v != ve) return BA_HTTP_ERR_NOLENGTH;
            if (cl != UINT64_MAX && cl != x) return BA_HTTP_ERR_NOLENGTH;   /* two that disagree */
            cl = x;
        }
        line = eol + 1;
    }

    if (code == 200 && cl == UINT64_MAX) return BA_HTTP_ERR_NOLENGTH;
    *status = code;
    *content_length = cl;
    *head_len = end;
    return BA_HTTP_HEAD_OK;
}

const char *ba_http_strerror(int rc) {
    switch (rc) {
    case BA_HTTP_ERR_STATUS:   return "bad status line";
    case BA_HTTP_ERR_CHUNKED:  return "chunked/encoded body refused";
    case BA_HTTP_ERR_NOLENGTH: return "no valid Content-Length";
    case BA_HTTP_ERR_TOOBIG:   return "response head too long";
    case BA_FETCH_ERR_URL:     return "URL must be http://a.b.c.d[:port]/path";
    case BA_FETCH_ERR_NET:     return "no own network stack up (ns_*)";
    case BA_FETCH_ERR_CONNECT: return "connect failed";
    case BA_FETCH_ERR_HEAD:    return "bad response head";
    case BA_FETCH_ERR_HTTP:    return "HTTP status not 200";
    case BA_FETCH_ERR_NOMEM:   return "does not fit in free RAM";
    case BA_FETCH_ERR_SHORT:   return "body ended or stalled early";
    default:                   return rc ? "error" : "ok";
    }
}
