/*
 * http_server.c — Minimal HTTP/1.0 server for BootAI
 *
 * Listens on a TCP port; on the custom stack serves several connections at once,
 * parses HTTP requests, routes to API handlers, and sends responses.
 * Uses pre-allocated static buffers (no per-request allocation).
 *
 * HTTP/1.0 with Connection: close — one request per connection.
 */

#include "efi.h"
#include "ns_net.h"
#include "efi/ssh_server.h"
#include "efi/http_vslot.h"
#include "model/model.h"

/* Printf (provided by uefi_libc.c) */
int uefi_printf(const char *fmt, ...);

/* ---- Pre-allocated buffers ---- */

#define HTTP_REQ_BUF_SIZE   8192
#define HTTP_RESP_BUF_SIZE  65536

static char g_req_buf[HTTP_REQ_BUF_SIZE];
static char g_resp_buf[HTTP_RESP_BUF_SIZE];
static char g_resp_buf_nested[HTTP_RESP_BUF_SIZE];  /* a request served inside a running one */
static int  g_busy;         /* handlers running: 2 = one nested in another */
static int  g_cmd_running;  /* an /api/cmd handler is running */

/* ---- Freestanding helpers ---- */

static int http_strlen(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static int http_strncmp(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (a[i] == '\0') return 0;
    }
    return 0;
}

static int http_atoi(const char *s) {
    int val = 0;
    while (*s >= '0' && *s <= '9') {
        val = val * 10 + (*s - '0');
        s++;
    }
    return val;
}

static void http_memcpy(void *dst, const void *src, int n) {
    char *d = (char *)dst;
    const char *s = (const char *)src;
    for (int i = 0; i < n; i++) d[i] = s[i];
}

/* ---- Parsed HTTP request ---- */

typedef struct {
    const char *method;     /* "GET", "POST", "OPTIONS" — points into req_buf */
    int method_len;
    const char *path;       /* "/v1/chat/completions" — points into req_buf */
    int path_len;
    const char *body;       /* POST body — points into req_buf */
    int body_len;
    int content_length;     /* Content-Length header value, or -1 */
    const char *auth_header;  /* "Bearer xyz..." or NULL */
    int auth_header_len;
    const char *query;      /* "offset=12345" or NULL */
    int query_len;
} http_request;

/* ---- HTTP response builder ---- */

typedef struct {
    char *buf;
    int len;
    int cap;
} http_response;

void resp_init(http_response *r) {
    r->buf = g_busy > 1 ? g_resp_buf_nested : g_resp_buf;
    r->len = 0;
    r->cap = HTTP_RESP_BUF_SIZE;
}

void resp_append(http_response *r, const char *s, int n) {
    if (n < 0) n = http_strlen(s);
    if (r->len + n > r->cap - 1) n = r->cap - 1 - r->len;
    http_memcpy(r->buf + r->len, s, n);
    r->len += n;
}

void resp_append_str(http_response *r, const char *s) {
    resp_append(r, s, http_strlen(s));
}

void resp_append_int(http_response *r, int val) {
    char tmp[12];
    int neg = 0, ti = 0;
    if (val < 0) { neg = 1; val = -val; }
    if (val == 0) { tmp[ti++] = '0'; }
    else { while (val > 0) { tmp[ti++] = '0' + val % 10; val /= 10; } }
    char out[13];
    int oi = 0;
    if (neg) out[oi++] = '-';
    while (ti > 0) out[oi++] = tmp[--ti];
    out[oi] = '\0';
    resp_append(r, out, oi);
}

/* ---- HTTP request parsing ---- */

static int http_parse_request(const char *buf, int buf_len, http_request *req) {
    /* Defaults */
    req->method = buf;
    req->method_len = 0;
    req->path = "";
    req->path_len = 0;
    req->body = "";
    req->body_len = 0;
    req->content_length = -1;
    req->auth_header = 0;
    req->auth_header_len = 0;
    req->query = 0;
    req->query_len = 0;

    if (buf_len < 4) return 0;

    /* Parse method (up to first space) */
    int pos = 0;
    while (pos < buf_len && buf[pos] != ' ') pos++;
    req->method_len = pos;

    if (pos >= buf_len) return 0;
    pos++; /* skip space */

    /* Parse path (up to next space or '?') */
    req->path = buf + pos;
    int path_start = pos;
    while (pos < buf_len && buf[pos] != ' ' && buf[pos] != '?') pos++;
    req->path_len = pos - path_start;

    /* Capture query string if '?' is present */
    if (pos < buf_len && buf[pos] == '?') {
        pos++; /* skip '?' */
        req->query = buf + pos;
        int query_start = pos;
        while (pos < buf_len && buf[pos] != ' ') pos++;
        req->query_len = pos - query_start;
    }

    /* Skip to end of request line */
    while (pos < buf_len && buf[pos] != '\n') pos++;
    if (pos < buf_len) pos++; /* skip \n */

    /* Parse headers */
    while (pos < buf_len) {
        /* Check for end of headers (\r\n or \n) */
        if (buf[pos] == '\r' && pos + 1 < buf_len && buf[pos + 1] == '\n') {
            pos += 2;
            break;
        }
        if (buf[pos] == '\n') {
            pos++;
            break;
        }

        /* Check for Content-Length header (case-insensitive first char) */
        if ((buf[pos] == 'C' || buf[pos] == 'c') && pos + 16 <= buf_len) {
            if (http_strncmp(buf + pos, "Content-Length: ", 16) == 0 ||
                http_strncmp(buf + pos, "content-length: ", 16) == 0) {
                req->content_length = http_atoi(buf + pos + 16);
            }
        }

        /* Check for Authorization header */
        if ((buf[pos] == 'A' || buf[pos] == 'a') && pos + 15 <= buf_len) {
            if (http_strncmp(buf + pos, "Authorization: ", 15) == 0 ||
                http_strncmp(buf + pos, "authorization: ", 15) == 0) {
                req->auth_header = buf + pos + 15;
                /* Find end of header value */
                int hend = pos + 15;
                while (hend < buf_len && buf[hend] != '\r' && buf[hend] != '\n') hend++;
                req->auth_header_len = hend - (pos + 15);
            }
        }

        /* Skip to next line */
        while (pos < buf_len && buf[pos] != '\n') pos++;
        if (pos < buf_len) pos++;
    }

    /* Body is everything after headers */
    if (pos < buf_len) {
        req->body = buf + pos;
        req->body_len = buf_len - pos;
    }

    return 1;
}

/* ---- Format HTTP response with headers ---- */

void http_format_response(http_response *resp, int status_code,
                                  const char *status_text,
                                  const char *content_type,
                                  const char *body, int body_len) {
    resp_init(resp);

    /* Status line */
    resp_append_str(resp, "HTTP/1.0 ");
    resp_append_int(resp, status_code);
    resp_append_str(resp, " ");
    resp_append_str(resp, status_text);
    resp_append_str(resp, "\r\n");

    /* Headers */
    resp_append_str(resp, "Content-Type: ");
    resp_append_str(resp, content_type);
    resp_append_str(resp, "\r\n");

    resp_append_str(resp, "Content-Length: ");
    resp_append_int(resp, body_len);
    resp_append_str(resp, "\r\n");

    resp_append_str(resp, "Connection: close\r\n");
    resp_append_str(resp, "Access-Control-Allow-Origin: *\r\n");
    resp_append_str(resp, "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n");
    resp_append_str(resp, "Access-Control-Allow-Headers: Content-Type, Authorization\r\n");
    resp_append_str(resp, "\r\n");

    /* Body */
    resp_append(resp, body, body_len);
}

/* ---- API handler declarations (implemented in api.c) ---- */

void api_health(http_response *resp);
void api_models(http_response *resp);
void api_chat_completions(const char *body, int body_len, http_response *resp);
void api_chat_completions_stream(const char *body, int body_len, tcp4_conn_t *client);
int  api_has_stream_true(const char *body, int body_len);

/* Management API (implemented in mgmt_api.c) */
void mgmt_route(http_request *req, http_response *resp);

/* ---- HTTP router ---- */

static void http_route(http_request *req, http_response *resp) {
    /* OPTIONS preflight for CORS */
    if (req->method_len == 7 && http_strncmp(req->method, "OPTIONS", 7) == 0) {
        http_format_response(resp, 204, "No Content", "text/plain", "", 0);
        return;
    }

    /* Management API: /api/... */
    if (req->path_len >= 4 && http_strncmp(req->path, "/api/", 5) == 0) {
        mgmt_route(req, resp);
        return;
    }

    /* GET /health */
    if (req->method_len == 3 && http_strncmp(req->method, "GET", 3) == 0 &&
        req->path_len == 7 && http_strncmp(req->path, "/health", 7) == 0) {
        api_health(resp);
        return;
    }

    /* GET /v1/models */
    if (req->method_len == 3 && http_strncmp(req->method, "GET", 3) == 0 &&
        req->path_len == 10 && http_strncmp(req->path, "/v1/models", 10) == 0) {
        api_models(resp);
        return;
    }

    /* POST /v1/chat/completions */
    if (req->method_len == 4 && http_strncmp(req->method, "POST", 4) == 0 &&
        req->path_len == 20 && http_strncmp(req->path, "/v1/chat/completions", 20) == 0) {
        api_chat_completions(req->body, req->body_len, resp);
        return;
    }

    /* 404 Not Found */
    const char *body = "{\"error\":\"not found\"}";
    http_format_response(resp, 404, "Not Found", "application/json",
                         body, http_strlen(body));
}

/* ---- One request, start to finish ---- */

/* Headers in, and the body too unless the route streams it itself
 * (/api/update reads its own body). 1 = ready, 0 = need more. */
static int http_request_ready(const char *buf, int len) {
    int hdr_end = -1;
    for (int i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i+1] == '\n' && buf[i+2] == '\r' && buf[i+3] == '\n') {
            hdr_end = i;
            break;
        }
    }
    if (hdr_end < 0) return len >= HTTP_REQ_BUF_SIZE - 1;
    http_request req;
    if (!http_parse_request(buf, len, &req)) return 1;
    if (req.path_len == 11 && http_strncmp(req.path, "/api/update", 11) == 0) return 1;
    if (req.content_length <= 0) return 1;
    return len - (hdr_end + 4) >= req.content_length || len >= HTTP_REQ_BUF_SIZE - 1;
}

static void http_handle(tcp4_conn_t *client, char *buf, int len) {
    buf[len] = '\0';
    http_request req;
    http_response resp;
    int parsed = http_parse_request(buf, len, &req);
    int is_cmd = parsed && req.path_len == 8 && http_strncmp(req.path, "/api/cmd", 8) == 0;
    if (is_cmd) g_cmd_running = 1;
    /* No line per request: on a real console the print held the first byte
     * ~43 ms, and in the log buffer a soak fills its 128 KB (then /api/cmd,
     * which reads its output back from there, answers empty) */

    if (parsed && req.path_len == 11 && http_strncmp(req.path, "/api/update", 11) == 0) {
        mgmt_handle_update(client, req.auth_header, req.auth_header_len,
                           req.body, req.body_len, req.content_length);
    } else if (parsed && req.method_len == 4 && http_strncmp(req.method, "POST", 4) == 0 &&
               req.path_len == 20 && http_strncmp(req.path, "/v1/chat/completions", 20) == 0 &&
               req.body_len > 0 && api_has_stream_true(req.body, req.body_len)) {
        api_chat_completions_stream(req.body, req.body_len, client);
    } else {
        if (parsed) {
            http_route(&req, &resp);
        } else {
            const char *body = "{\"error\":\"bad request\"}";
            http_format_response(&resp, 400, "Bad Request", "application/json",
                                 body, http_strlen(body));
        }
        tcp4_send(client, resp.buf, (UINTN)resp.len);
    }
    tcp4_close(client);
    if (is_cmd) g_cmd_running = 0;

    /* Pending reboot (from API "reboot" command) */
    if (g_reboot_pending) efi_reboot();
}

/* ---- Custom stack: many connections, one request each ---- */

/* Pool slots the server takes; the rest stay free for other listeners (SSH) */
#define HTTP_SLOTS     (NS_TCP_POOL - 2)
#define HTTP_READ_MS   10000   /* a request must arrive within this */

typedef struct {
    tcp4_conn_t conn;
    int         used;
    int         len;
    int         ready;      /* whole request in, waiting for its turn */
    int         running;    /* its handler is running (a forwarded slot stays matched to it) */
    int         v_eof;      /* forwarded: the client sent EOF */
    uint64_t    t0;
    char        buf[HTTP_REQ_BUF_SIZE];
} http_slot;

static http_slot g_slots[HTTP_SLOTS];
static uint16_t  g_serve_port;   /* 0 = not serving on the custom stack */
static int       g_in_pump;

/* While a /v1 request runs (it calls ba_http_pump between tokens), only
 * requests that leave the model and the busy handler's buffers alone */
static int http_nested_ok(const char *buf, int len) {
    http_request req;
    if (!http_parse_request(buf, len, &req)) return 1;   /* a 400 is safe */
    /* /api/cmd and /api/log share one output buffer: none while an /api/cmd runs */
    if (g_cmd_running && req.path_len >= 5 && http_strncmp(req.path, "/api/", 5) == 0) return 0;
    if (req.method_len == 3 && http_strncmp(req.method, "GET", 3) == 0) return 1;
    if (req.method_len == 7 && http_strncmp(req.method, "OPTIONS", 7) == 0) return 1;
    if (req.method_len == 4 && http_strncmp(req.method, "POST", 4) == 0 &&
        req.path_len == 8 && http_strncmp(req.path, "/api/cmd", 8) == 0)
        return mgmt_cmd_ok_nested(req.body, req.body_len);
    return 0;
}

/* Accept into free slots, read what has come in, run ready requests.
 * nested: called from inside a handler; requests it must not run wait. */
static int http_pump(int nested) {
    int did = 0;
    for (int i = 0; i < HTTP_SLOTS; i++) {
        http_slot *s = &g_slots[i];
        if (s->used) continue;
        ns_tcp_conn *c = ns_tcp_accept(g_serve_port);
        if (!c) break;
        s->conn.tcp4 = 0;
        s->conn.child_handle = 0;
        s->conn.ns_port = 0;
        s->conn.ns_conn = c;
        s->conn.vconn = 0;
        s->used = 1;
        s->len = 0;
        s->ready = 0;
        s->running = 0;
        s->v_eof = 0;
        s->t0 = ns_now_ms();
        did = 1;
    }

    for (int i = 0; i < HTTP_SLOTS; i++) {
        http_slot *s = &g_slots[i];
        if (!s->used || s->running) continue;
        if (!s->ready && s->conn.vconn) {
            /* forwarded over SSH: ba_http_vslot_data filled buf */
            if (s->len > 0) s->ready = http_request_ready(s->buf, s->len) || s->v_eof;
            if (!s->ready && (s->v_eof || ns_now_ms() - s->t0 > HTTP_READ_MS)) {
                tcp4_close(&s->conn); s->used = 0; did = 1; continue;
            }
        } else if (!s->ready) {
            int n = ns_tcp_read(s->conn.ns_conn, s->buf + s->len, HTTP_REQ_BUF_SIZE - 1 - s->len);
            if (n > 0) { s->len += n; did = 1; }
            if (n > 0 || s->len > 0) s->ready = http_request_ready(s->buf, s->len);
            if (!s->ready && (n < 0 || ns_now_ms() - s->t0 > HTTP_READ_MS)) {
                /* peer gone or too slow: answer what came in, else just close */
                if (s->len > 0 && n == NS_TCP_EOF) s->ready = 1;
                else { tcp4_close(&s->conn); s->used = 0; did = 1; continue; }
            }
        }
        if (!s->ready) continue;
        if (nested && !http_nested_ok(s->buf, s->len)) continue;
        /* the slot is out of the loop while it runs, so a nested pump skips it */
        http_slot *run = s;
        tcp4_conn_t conn = run->conn;
        run->running = 1;
        g_busy++;
        http_handle(&conn, run->buf, run->len);
        g_busy--;
        run->running = 0;
        run->used = 0;
        did = 1;
    }
    return did;
}

/* ---- Requests forwarded over SSH (direct-tcpip, efi/http_vslot.h) ---- */

int ba_http_vslot_open(uint16_t port, void *vconn) {
    if (!g_serve_port || port != g_serve_port) return -1;
    for (int i = 0; i < HTTP_SLOTS; i++) {
        http_slot *s = &g_slots[i];
        if (s->used) continue;
        s->conn.tcp4 = 0;
        s->conn.child_handle = 0;
        s->conn.ns_port = 0;
        s->conn.ns_conn = 0;
        s->conn.vconn = vconn;
        s->used = 1;
        s->len = 0;
        s->ready = 0;
        s->running = 0;
        s->v_eof = 0;
        s->t0 = ns_now_ms();
        return i;
    }
    return -1;
}

void ba_http_vslot_data(int slot, const uint8_t *d, size_t n) {
    if (slot < 0 || slot >= HTTP_SLOTS) return;
    http_slot *s = &g_slots[slot];
    if (!s->used || !s->conn.vconn || s->running || s->ready) return;
    size_t room = (size_t)(HTTP_REQ_BUF_SIZE - 1 - s->len);
    if (n > room) n = room;
    for (size_t i = 0; i < n; i++) s->buf[s->len + i] = (char)d[i];
    s->len += (int)n;
}

void ba_http_vslot_end(int slot, int eof) {
    if (slot < 0 || slot >= HTTP_SLOTS) return;
    http_slot *s = &g_slots[slot];
    if (!s->used || !s->conn.vconn) return;
    if (eof) { s->v_eof = 1; return; }
    if (s->running) return;                 /* its sends fail; the handler closes it */
    tcp4_close(&s->conn);
    s->used = 0;
}

void ba_http_pump(void) {
    if (!g_serve_port || !g_busy || g_in_pump) return;
    g_in_pump = 1;
    ns_poll();
    http_pump(1);
    g_in_pump = 0;
}

static void http_serve_ns(uint16_t port) {
    if (ns_tcp_listen(port, NS_TCP_BACKLOG) != 0) {
        efi_print_ascii("  ERROR: failed to start listener\r\n");
        return;
    }
    for (int i = 0; i < HTTP_SLOTS; i++) g_slots[i].used = g_slots[i].running = 0;
    g_serve_port = port;
    ba_model_yield = ba_http_pump;   /* /api and /health between layers of a generation */
    efi_print_ascii("  HTTP server listening. Press any key to stop.\r\n");

    uint64_t next_key = 0;
    for (;;) {
        uint64_t now = ns_now_ms();
        if (now >= next_key) {
            next_key = now + 50;
            EFI_INPUT_KEY key;
            if (efi_read_key(&key) == EFI_SUCCESS) {
                efi_print_ascii("\r\n  Stopping server...\r\n");
                break;
            }
            ba_mdns_poll();
        }
        ns_poll();
        ba_ssh_server_poll();
        if (!http_pump(0)) gBS->Stall(20);
    }

    for (int i = 0; i < HTTP_SLOTS; i++)
        if (g_slots[i].used && !g_slots[i].running) tcp4_close(&g_slots[i].conn);
    ns_tcp_unlisten(port);
    g_serve_port = 0;
    ba_model_yield = 0;
    efi_print_ascii("  Server stopped.\r\n");
}

/* ---- Firmware TCP4 (UEFI IP stack): one connection at a time ---- */

static void http_serve_uefi(uint16_t port) {
    tcp4_conn_t listener;
    EFI_STATUS status = tcp4_listen(port, &listener);
    if (status != EFI_SUCCESS) {
        efi_print_ascii("  ERROR: failed to start listener\r\n");
        return;
    }

    efi_print_ascii("  HTTP server listening. Press any key to stop.\r\n");

    for (;;) {
        EFI_INPUT_KEY key;
        if (efi_read_key(&key) == EFI_SUCCESS) {
            efi_print_ascii("\r\n  Stopping server...\r\n");
            break;
        }

        /* Poll mDNS responder (non-blocking) */
        ba_mdns_poll();

        /* Try to accept a connection (500ms timeout) */
        tcp4_conn_t client;
        status = tcp4_accept(&listener, &client);
        if (status == EFI_TIMEOUT) continue;
        if (status != EFI_SUCCESS) {
            efi_print_ascii("  Accept error, retrying...\r\n");
            gBS->Stall(500000);
            continue;
        }

        int total_read = 0;
        while (total_read < HTTP_REQ_BUF_SIZE - 1) {
            INTN got = tcp4_recv(&client, g_req_buf + total_read,
                                 (UINTN)(HTTP_REQ_BUF_SIZE - 1 - total_read));
            if (got <= 0) break;
            total_read += (int)got;
            if (http_request_ready(g_req_buf, total_read)) break;
        }
        http_handle(&client, g_req_buf, total_read);
    }

    tcp4_close(&listener);
    efi_print_ascii("  Server stopped.\r\n");
}

void ba_http_serve(uint16_t port) {
    efi_print_ascii("  Starting HTTP server on port ");
    char port_str[8];
    int pi = 0, pv = port;
    if (pv >= 10000) port_str[pi++] = '0' + pv / 10000;
    if (pv >= 1000) port_str[pi++] = '0' + (pv / 1000) % 10;
    if (pv >= 100) port_str[pi++] = '0' + (pv / 100) % 10;
    if (pv >= 10) port_str[pi++] = '0' + (pv / 10) % 10;
    port_str[pi++] = '0' + pv % 10;
    port_str[pi] = '\0';
    efi_print_ascii(port_str);
    efi_print_ascii("...\r\n");

    if (ns_is_ready()) http_serve_ns(port);
    else http_serve_uefi(port);
}
