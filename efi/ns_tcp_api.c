/*
 * ns_tcp_api.c — TCP calls the application makes: listeners, the connection
 * pool, non-blocking and blocking I/O, close, connect, diagnostics
 *
 * Server flow: listen(port, backlog) → accept(port) → read/write → close
 * Client flow: connect (SYN→SYN+ACK→ACK) → send/recv (or a sink) → close
 */

#include "ns_tcp_internal.h"

/* ---- Pool ---- */

void tcp_free(ns_tcp_conn *c) {
    if (!c->in_pool) return;
    c->in_use = 0;
    c->state = NS_TCP_CLOSED;
    c->rto_at = 0;
}

void tcp_maybe_free(ns_tcp_conn *c) {
    if (!c->in_pool || !c->in_use) return;
    int done = c->state == NS_TCP_CLOSED || c->state == NS_TCP_TIME_WAIT;
    /* our FIN is ACKed (every byte delivered): the TIME_WAIT table answers
     * the peer's FIN, the slot goes back to the pool now */
    if (c->state == NS_TCP_FIN_WAIT_2 && c->app_closed) { tcp_tw_add(c); done = 1; }
    /* the app let go and the close finished, or a backlog conn died */
    if (done && (c->app_closed || !c->accepted)) tcp_free(c);
}

/* ---- Listeners ---- */

tcp_listener *tcp_find_listener(uint16_t port) {
    for (int i = 0; i < NS_TCP_LISTENERS; i++)
        if (g_tcp_listen[i].port == port) return &g_tcp_listen[i];
    return (void *)0;
}

int ns_tcp_listen(uint16_t port, int backlog) {
    if (!port) return -1;
    if (backlog < 1) backlog = 1;
    tcp_listener *l = tcp_find_listener(port);
    if (!l) l = tcp_find_listener(0);
    if (!l) return -1;
    l->port = port;
    l->backlog = backlog;
    return 0;
}

void ns_tcp_unlisten(uint16_t port) {
    tcp_listener *l = tcp_find_listener(port);
    if (!l) return;
    l->port = 0;
    for (int i = 0; i < NS_TCP_POOL; i++) {
        ns_tcp_conn *c = &g_tcp_pool[i];
        if (c->in_use && c->local_port == port && !c->accepted) {
            tcp_abort(c);
            tcp_free(c);
        }
    }
}

ns_tcp_conn *ns_tcp_accept(uint16_t port) {
    for (int i = 0; i < NS_TCP_POOL; i++) {
        ns_tcp_conn *c = &g_tcp_pool[i];
        if (c->in_use && !c->accepted && c->local_port == port &&
            (c->state == NS_TCP_ESTABLISHED || c->state == NS_TCP_CLOSE_WAIT)) {
            c->accepted = 1;
            return c;
        }
    }
    return (void *)0;
}

void ns_tcp_peer(const ns_tcp_conn *conn, uint8_t ip[4], uint16_t *port) {
    tcp_memcpy(ip, conn->remote_ip, 4);
    if (port) *port = conn->remote_port;
}

int ns_tcp_unsent(const ns_tcp_conn *conn) { return conn->tx_len; }

/* ---- Non-blocking I/O ---- */

/* After draining rx_buf: if the window we last advertised was under two
 * segments, tell the peer there is room again (else it waits on its
 * persist timer) */
static void tcp_window_update(ns_tcp_conn *conn, int len_before) {
    if ((conn->state == NS_TCP_ESTABLISHED || conn->state == NS_TCP_FIN_WAIT_1 ||
         conn->state == NS_TCP_FIN_WAIT_2) &&
        NS_TCP_RX_BUF_SIZE - len_before < 2 * TCP_MSS)
        tcp_send_segment(conn, TCP_ACK, (void *)0, 0);
}

int ns_tcp_read(ns_tcp_conn *conn, void *buf, int max_len) {
    if (conn->rx_len > 0) {
        int len_before = conn->rx_len;
        int n = conn->rx_len < max_len ? conn->rx_len : max_len;
        tcp_memcpy(buf, conn->rx_buf, n);
        for (int i = n; i < conn->rx_len; i++) conn->rx_buf[i - n] = conn->rx_buf[i];
        conn->rx_len -= n;
        tcp_window_update(conn, len_before);
        return n;
    }
    if (conn->reset) return NS_TCP_RESET;
    if (conn->rx_fin || conn->state == NS_TCP_CLOSED) return NS_TCP_EOF;
    return 0;
}

int ns_tcp_write(ns_tcp_conn *conn, const void *data, int len) {
    if (conn->reset) return NS_TCP_RESET;
    if ((conn->state != NS_TCP_ESTABLISHED && conn->state != NS_TCP_CLOSE_WAIT) ||
        conn->fin_queued)
        return NS_TCP_RESET;
    int room = NS_TCP_TX_BUF_SIZE - conn->tx_len;
    int n = len < room ? len : room;
    if (n <= 0) return 0;
    tcp_memcpy(conn->tx_buf + conn->tx_len, data, n);
    conn->tx_len += n;
    tcp_output(conn);
    return n;
}

/* ---- Blocking I/O (the old calls) ---- */

int ns_tcp_send(ns_tcp_conn *conn, const void *data, int len) {
    const uint8_t *p = (const uint8_t *)data;
    int sent = 0;
    uint64_t give_up = ns_now_ms() + 15000;
    while (sent < len) {
        int n = ns_tcp_write(conn, p + sent, len - sent);
        if (n < 0) return sent > 0 ? sent : -1;
        sent += n;
        if (sent == len) break;
        /* tx_buf full: let ACKs in */
        ns_poll();
        if (ns_now_ms() > give_up) return sent > 0 ? sent : -1;
        gBS->Stall(20);
    }
    return sent;
}

int ns_tcp_recv(ns_tcp_conn *conn, void *buf, int max_len, int timeout_ms) {
    uint64_t give_up = ns_now_ms() + (uint64_t)timeout_ms;
    for (;;) {
        int n = ns_tcp_read(conn, buf, max_len);
        if (n > 0) return n;
        if (n == NS_TCP_EOF) return 0;
        if (n == NS_TCP_RESET) return -1;
        ns_poll();
        n = ns_tcp_read(conn, buf, max_len);
        if (n != 0) return n > 0 ? n : (n == NS_TCP_EOF ? 0 : -1);
        if (ns_now_ms() >= give_up) return -1;
        gBS->Stall(20);
    }
}

void ns_tcp_close(ns_tcp_conn *conn) {
    if (conn->in_pool) {
        if (!conn->in_use || conn->app_closed) return;
        conn->app_closed = 1;
        conn->deadline = ns_now_ms() + TCP_LINGER_MS;
        conn->rx_len = 0;
        if (conn->state == NS_TCP_ESTABLISHED || conn->state == NS_TCP_CLOSE_WAIT) {
            conn->fin_queued = 1;
            tcp_output(conn);
        } else if (conn->state == NS_TCP_SYN_RCVD) {
            tcp_abort(conn);
        }
        tcp_maybe_free(conn);
        return;
    }

    /* connect()ed, caller storage: finish the close before it is reused */
    if (conn->state == NS_TCP_ESTABLISHED || conn->state == NS_TCP_CLOSE_WAIT) {
        conn->fin_queued = 1;
        tcp_output(conn);
        for (int t = 0; t < 1000; t++) {
            if (conn->state == NS_TCP_CLOSED || conn->state == NS_TCP_TIME_WAIT ||
                conn->state == NS_TCP_FIN_WAIT_2)
                break;
            ns_poll();
            gBS->Stall(1000);
        }
    }
    conn->state = NS_TCP_CLOSED;
    conn->rto_at = 0;
    if (g_tcp_out == conn) g_tcp_out = (void *)0;
}

/* ---- Client side ---- */

/* First ephemeral port from the TSC, so a reboot does not reuse a 4-tuple
 * the server still holds in TIME_WAIT */
static uint16_t tcp_next_port;

void ns_tcp_set_sink(ns_tcp_conn *conn, void *buf, uint64_t cap,
                     uint64_t len) {
    conn->sink = (uint8_t *)buf;
    conn->sink_cap = cap;
    conn->sink_len = len;
    if (conn->state == NS_TCP_ESTABLISHED)
        tcp_send_segment(conn, TCP_ACK, (void *)0, 0);   /* window update */
}

int ns_tcp_connect(const uint8_t *ip, uint16_t port, ns_tcp_conn *conn,
                   int timeout_ms) {
    if (!ns_is_ready()) return -1;
    if (!tcp_next_port) tcp_next_port = (uint16_t)(49152 + (ns_entropy32() >> 8) % 16000);
    tcp_memset(conn, 0, (int)sizeof(*conn));
    tcp_memcpy(conn->remote_ip, ip, 4);
    conn->remote_port = port;
    conn->local_port = tcp_next_port;
    tcp_next_port = tcp_next_port >= 65000 ? 49152 : (uint16_t)(tcp_next_port + 1);
    uint32_t isn = tcp_next_isn();
    conn->state = NS_TCP_SYN_SENT;
    conn->syn_unacked = 1;
    g_tcp_out = conn;

    /* SYN, resent every second until SYN+ACK or the timeout */
    for (int t = 0; t < timeout_ms; t++) {
        if (t % 1000 == 0) {
            conn->seq = isn;   /* a resent SYN reuses its seq */
            conn->snd_una = isn;
            int rc = tcp_send_segment(conn, TCP_SYN, (void *)0, 0);
            conn->seq = isn + 1;
            if (rc != 0 && t == 0) break;   /* ARP for the server failed */
        }
        ns_poll();
        if (conn->state == NS_TCP_ESTABLISHED) return 0;
        if (conn->state == NS_TCP_CLOSED) break;   /* RST: port closed */
        gBS->Stall(1000);
    }
    conn->state = NS_TCP_CLOSED;
    g_tcp_out = (void *)0;
    return -1;
}

/* ---- Diagnostics ---- */

static const char *tcp_state_name(int state) {
    switch (state) {
    case NS_TCP_CLOSED:      return "CLOSED";
    case NS_TCP_LISTEN:      return "LISTEN";
    case NS_TCP_SYN_RCVD:    return "SYN_RCVD";
    case NS_TCP_ESTABLISHED: return "ESTABLISHED";
    case NS_TCP_FIN_WAIT_1:  return "FIN_WAIT_1";
    case NS_TCP_FIN_WAIT_2:  return "FIN_WAIT_2";
    case NS_TCP_CLOSING:     return "CLOSING";
    case NS_TCP_TIME_WAIT:   return "TIME_WAIT";
    case NS_TCP_SYN_SENT:    return "SYN_SENT";
    case NS_TCP_CLOSE_WAIT:  return "CLOSE_WAIT";
    case NS_TCP_LAST_ACK:    return "LAST_ACK";
    default:                 return "UNKNOWN";
    }
}

static void tcp_print_dec(uint32_t val) {
    char buf[12];
    int i = 11;
    buf[i] = '\0';
    do { buf[--i] = (char)('0' + val % 10); val /= 10; } while (val > 0);
    efi_print_ascii(&buf[i]);
}

static void tcp_print_conn(const char *what, const ns_tcp_conn *c) {
    efi_print_ascii(what);
    for (int j = 0; j < 4; j++) {
        tcp_print_dec(c->remote_ip[j]);
        if (j < 3) efi_print_ascii(".");
    }
    efi_print_ascii(":");
    tcp_print_dec(c->remote_port);
    efi_print_ascii(" -> :");
    tcp_print_dec(c->local_port);
    efi_print_ascii(" ");
    efi_print_ascii(tcp_state_name(c->state));
    if (c->in_pool && !c->accepted) efi_print_ascii(" (backlog)");
    if (c->app_closed) efi_print_ascii(" (closed by app)");
    efi_print_ascii(" rx=");
    tcp_print_dec((uint32_t)c->rx_len);
    efi_print_ascii(" tx=");
    tcp_print_dec((uint32_t)c->tx_len);
    efi_print_ascii(" retries=");
    tcp_print_dec((uint32_t)c->retries);
    efi_print_ascii("\r\n");
}

void ns_tcp_diag(void) {
    efi_print_ascii("  TCP state:\r\n");
    int any = 0;
    for (int i = 0; i < NS_TCP_LISTENERS; i++) {
        if (!g_tcp_listen[i].port) continue;
        efi_print_ascii("    Listener: port ");
        tcp_print_dec(g_tcp_listen[i].port);
        efi_print_ascii(", backlog ");
        tcp_print_dec((uint32_t)g_tcp_listen[i].backlog);
        efi_print_ascii("\r\n");
        any = 1;
    }
    if (!any) efi_print_ascii("    Listener: none\r\n");
    int used = 0;
    for (int i = 0; i < NS_TCP_POOL; i++) {
        if (!g_tcp_pool[i].in_use) continue;
        tcp_print_conn("    Conn: ", &g_tcp_pool[i]);
        used++;
    }
    efi_print_ascii("    Pool: ");
    tcp_print_dec((uint32_t)used);
    efi_print_ascii(" of ");
    tcp_print_dec(NS_TCP_POOL);
    efi_print_ascii(" in use\r\n");
    if (g_tcp_out && g_tcp_out->state != NS_TCP_CLOSED) tcp_print_conn("    Out: ", g_tcp_out);
}
