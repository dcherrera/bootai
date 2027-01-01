/*
 * ns_tcp.c — Minimal TCP for custom network stack: segments, input, timers
 *
 * A fixed pool of connections (ns_tcp_api.c) plus one outbound connection.
 * The stack runs every handshake and close itself from ns_poll(), so the
 * application only accepts established connections. Data we send stays in
 * the connection's tx_buf until ACKed and is resent (go-back-N from snd_una)
 * when the retransmit timer fires. No window scaling, no OOO reassembly,
 * no congestion control beyond a fixed in-flight cap: LAN only.
 */

#include "ns_tcp_internal.h"

/* ---- Freestanding helpers ---- */

void tcp_memset(void *dst, int val, int n) {
    uint8_t *d = (uint8_t *)dst;
    while (n-- > 0) *d++ = (uint8_t)val;
}

void tcp_memcpy(void *dst, const void *src, int n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n-- > 0) *d++ = *s++;
}

static int tcp_ip_eq(const uint8_t *a, const uint8_t *b) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* ---- Internet checksum (RFC 1071) ---- */

/* TCP checksum with pseudo-header */
static uint16_t tcp_checksum(const uint8_t *src_ip, const uint8_t *dst_ip,
                             const uint8_t *tcp_seg, int tcp_len) {
    /* Pseudo-header: src_ip(4) + dst_ip(4) + zero(1) + proto(1) + tcp_len(2) = 12 */
    uint8_t pseudo[12];
    tcp_memcpy(pseudo, src_ip, 4);
    tcp_memcpy(pseudo + 4, dst_ip, 4);
    pseudo[8] = 0;
    pseudo[9] = 6;  /* TCP protocol */
    pseudo[10] = (uint8_t)(tcp_len >> 8);
    pseudo[11] = (uint8_t)(tcp_len);

    uint32_t sum = 0;
    for (int i = 0; i < 12; i += 2)
        sum += ((uint16_t)pseudo[i] << 8) | pseudo[i + 1];
    for (int i = 0; i < tcp_len - 1; i += 2)
        sum += ((uint16_t)tcp_seg[i] << 8) | tcp_seg[i + 1];
    if (tcp_len & 1)
        sum += (uint16_t)tcp_seg[tcp_len - 1] << 8;

    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)(~sum);
}

/* ---- Connections ---- */

ns_tcp_conn  g_tcp_pool[NS_TCP_POOL];
ns_tcp_conn *g_tcp_out;
tcp_listener g_tcp_listen[NS_TCP_LISTENERS];

/* Seeded from the TSC, so a reboot does not reuse a sequence space the peer
 * still holds in TIME_WAIT */
static uint32_t tcp_isn;

uint32_t tcp_next_isn(void) {
    if (!tcp_isn) tcp_isn = (ns_entropy32() & 0x7FFFFFFF) | 1;
    tcp_isn += 64000;
    return tcp_isn;
}

/* TIME_WAIT without a slot: enough to re-ACK a resent FIN instead of a RST */
#define TCP_TW_SLOTS 64
typedef struct {
    uint8_t  ip[4];
    uint16_t lport, rport;
    uint32_t seq, ack;
    uint64_t until;
} tcp_tw;
static tcp_tw g_tw[TCP_TW_SLOTS];
static int g_tw_next;

static tcp_tw *tw_find(const uint8_t *ip, uint16_t lport, uint16_t rport) {
    uint64_t now = ns_now_ms();
    for (int i = 0; i < TCP_TW_SLOTS; i++) {
        tcp_tw *t = &g_tw[i];
        if (t->until > now && t->lport == lport && t->rport == rport && tcp_ip_eq(t->ip, ip))
            return t;
    }
    return (void *)0;
}

void tcp_tw_add(const ns_tcp_conn *c) {
    tcp_tw *t = &g_tw[g_tw_next];
    g_tw_next = (g_tw_next + 1) % TCP_TW_SLOTS;
    tcp_memcpy(t->ip, c->remote_ip, 4);
    t->lport = c->local_port;
    t->rport = c->remote_port;
    t->seq = c->seq;
    t->ack = c->ack;
    t->until = ns_now_ms() + 30000;
}

/* ---- Build and send a TCP segment ---- */

/* Receive window: free space in the sink if one is set, else in rx_buf;
 * at most 65535 (no window scaling) */
static uint16_t tcp_window(const ns_tcp_conn *conn) {
    uint64_t free_ = conn->sink ? conn->sink_cap - conn->sink_len
                                : (uint64_t)(NS_TCP_RX_BUF_SIZE - conn->rx_len);
    return free_ > 65535 ? 65535 : (uint16_t)free_;
}

static int tcp_xmit(const uint8_t *dst_ip, uint16_t sport, uint16_t dport,
                    uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                    const uint8_t *data, int data_len) {
    ns_state *ns = ns_get_state();
    /* TCP header: 20 bytes (no options), or 24 with MSS in a SYN */
    int hdr_len = (flags & TCP_SYN) ? 24 : 20;
    uint8_t seg[20 + 4 + TCP_MSS];
    int seg_len = hdr_len + data_len;
    if (data_len < 0 || seg_len > (int)sizeof(seg)) return -1;

    tcp_memset(seg, 0, hdr_len);
    seg[0] = (uint8_t)(sport >> 8); seg[1] = (uint8_t)sport;
    seg[2] = (uint8_t)(dport >> 8); seg[3] = (uint8_t)dport;
    wr32(seg + 4, seq);
    wr32(seg + 8, ack);
    seg[12] = (uint8_t)((hdr_len / 4) << 4);
    seg[13] = flags;
    seg[14] = (uint8_t)(window >> 8);
    seg[15] = (uint8_t)window;
    if (flags & TCP_SYN) {
        seg[20] = 2;    /* Kind: MSS */
        seg[21] = 4;    /* Length */
        seg[22] = (uint8_t)(TCP_MSS >> 8);
        seg[23] = (uint8_t)TCP_MSS;
    }
    if (data_len > 0) tcp_memcpy(seg + hdr_len, data, data_len);
    uint16_t csum = tcp_checksum(ns->ip, dst_ip, seg, seg_len);
    seg[16] = (uint8_t)(csum >> 8);
    seg[17] = (uint8_t)csum;
    return ns_ip_send(dst_ip, 6, seg, seg_len);
}

/* Send at c->seq and advance it past what was sent (only on success) */
int tcp_send_segment(ns_tcp_conn *c, uint8_t flags, const uint8_t *data, int len) {
    if (tcp_xmit(c->remote_ip, c->local_port, c->remote_port, c->seq, c->ack,
                 flags, tcp_window(c), data, len) != 0)
        return -1;
    c->seq += (uint32_t)len;
    if (flags & TCP_SYN) c->seq++;
    if (flags & TCP_FIN) c->seq++;
    return 0;
}

void tcp_send_rst(const uint8_t *dst_ip, uint16_t src_port, uint16_t dst_port,
                  uint32_t seq, uint32_t ack) {
    tcp_xmit(dst_ip, src_port, dst_port, seq, ack, TCP_RST | TCP_ACK, 0, (void *)0, 0);
}

/* ---- Output: data from tx_buf as the window allows, then a queued FIN ---- */

/* Data bytes sent and not yet ACKed (the SYN and FIN take a number each) */
static int tcp_in_flight(const ns_tcp_conn *c) {
    int n = (int)(c->seq - c->snd_una);
    if (c->syn_unacked) n--;
    if (c->fin_sent && !c->fin_acked) n--;
    return n;
}

static void tcp_arm_rto(ns_tcp_conn *c) {
    if (c->seq == c->snd_una) { c->rto_at = 0; return; }
    if (!c->rto_at) {
        uint64_t rto = (uint64_t)TCP_RTO_MS << (c->retries < 4 ? c->retries : 4);
        if (rto > TCP_RTO_MAX_MS) rto = TCP_RTO_MAX_MS;
        c->rto_at = ns_now_ms() + rto;
    }
}

void tcp_output(ns_tcp_conn *c) {
    if (c->state != NS_TCP_ESTABLISHED && c->state != NS_TCP_CLOSE_WAIT) {
        if (c->state != NS_TCP_CLOSED && c->state != NS_TCP_SYN_SENT) tcp_arm_rto(c);
        return;   /* a FIN (or SYN) may still be in flight */
    }
    if (!c->fin_sent) {
        for (;;) {
            int off = tcp_in_flight(c);
            int avail = c->tx_len - off;
            if (avail <= 0) break;
            int wnd = (int)(c->snd_wnd < TCP_CWND ? c->snd_wnd : TCP_CWND);
            /* zero window: one byte at a time when the timer fires (a probe) */
            if (wnd == 0 && off == 0 && c->retries > 0) wnd = 1;
            int room = wnd - off;
            if (room <= 0) break;
            int chunk = avail < room ? avail : room;
            if (chunk > TCP_MSS) chunk = TCP_MSS;
            if (tcp_send_segment(c, TCP_ACK | TCP_PSH, c->tx_buf + off, chunk) != 0) break;
        }
        if (c->fin_queued && tcp_in_flight(c) == c->tx_len &&
            tcp_send_segment(c, TCP_FIN | TCP_ACK, (void *)0, 0) == 0) {
            c->fin_sent = 1;
            c->state = c->state == NS_TCP_CLOSE_WAIT ? NS_TCP_LAST_ACK : NS_TCP_FIN_WAIT_1;
        }
    }
    /* zero window with data waiting: the timer sends the probe */
    if (c->seq == c->snd_una && c->tx_len > 0 && !c->rto_at)
        c->rto_at = ns_now_ms() + TCP_RTO_MS;
    else
        tcp_arm_rto(c);
}

void tcp_abort(ns_tcp_conn *c) {
    if (c->state != NS_TCP_CLOSED && c->state != NS_TCP_TIME_WAIT)
        tcp_send_rst(c->remote_ip, c->local_port, c->remote_port, c->seq, c->ack);
    c->state = NS_TCP_CLOSED;
    c->reset = 1;
    c->rto_at = 0;
}

/* ---- Timers: retransmit, give up, free closed slots ---- */

static void tcp_retransmit(ns_tcp_conn *c) {
    int max = c->state == NS_TCP_SYN_RCVD ? TCP_SYN_RETRIES : TCP_MAX_RETRIES;
    if (++c->retries > max) { tcp_abort(c); tcp_maybe_free(c); return; }
    c->rto_at = 0;
    c->seq = c->snd_una;                       /* go back to the oldest unacked */
    if (c->fin_sent && !c->fin_acked) {
        c->fin_sent = 0;
        if (c->state == NS_TCP_FIN_WAIT_1) c->state = NS_TCP_ESTABLISHED;
        else if (c->state == NS_TCP_LAST_ACK) c->state = NS_TCP_CLOSE_WAIT;
        else if (c->state == NS_TCP_CLOSING) {
            /* both FINs crossed: ours is all that is left to resend */
            tcp_send_segment(c, TCP_FIN | TCP_ACK, (void *)0, 0);
            c->fin_sent = 1;
        }
    }
    if (c->state == NS_TCP_SYN_RCVD && c->syn_unacked)
        tcp_send_segment(c, TCP_SYN | TCP_ACK, (void *)0, 0);
    tcp_output(c);
    tcp_arm_rto(c);
}

static void tcp_tick_one(ns_tcp_conn *c, uint64_t now) {
    if (c->rto_at && now >= c->rto_at) tcp_retransmit(c);
    if (c->in_use && c->app_closed && now >= c->deadline) {
        tcp_abort(c);
        tcp_free(c);
        return;
    }
    if (c->in_use) tcp_maybe_free(c);
}

void ns_tcp_tick(void) {
    uint64_t now = ns_now_ms();
    for (int i = 0; i < NS_TCP_POOL; i++)
        if (g_tcp_pool[i].in_use) tcp_tick_one(&g_tcp_pool[i], now);
    ns_tcp_conn *o = g_tcp_out;
    if (o && o->rto_at && now >= o->rto_at && o->state != NS_TCP_SYN_SENT)
        tcp_retransmit(o);
}

/* ---- Input ---- */

static ns_tcp_conn *tcp_find(uint16_t lport, const uint8_t *ip, uint16_t rport) {
    for (int i = 0; i < NS_TCP_POOL; i++) {
        ns_tcp_conn *c = &g_tcp_pool[i];
        if (c->in_use && c->local_port == lport && c->remote_port == rport &&
            tcp_ip_eq(c->remote_ip, ip))
            return c;
    }
    ns_tcp_conn *o = g_tcp_out;
    if (o && o->state != NS_TCP_CLOSED && o->local_port == lport &&
        o->remote_port == rport && tcp_ip_eq(o->remote_ip, ip))
        return o;
    return (void *)0;
}

/* A SYN for a listening port: a new slot in SYN_RCVD, or dropped (no RST)
 * when the port's backlog or the pool is full, so the client resends it */
static void tcp_passive_open(const tcp_listener *l, const uint8_t *src_ip, uint16_t src_port,
                             uint16_t dst_port, uint32_t seq, uint16_t window) {
    int pending = 0, held = 0, listeners = 0;
    ns_tcp_conn *slot = (void *)0;
    for (int i = 0; i < NS_TCP_LISTENERS; i++)
        if (g_tcp_listen[i].port) listeners++;
    for (int i = 0; i < NS_TCP_POOL; i++) {
        ns_tcp_conn *c = &g_tcp_pool[i];
        if (!c->in_use) { if (!slot) slot = c; continue; }
        if (c->local_port != dst_port) continue;
        held++;
        if (!c->accepted && !c->reset) pending++;
    }
    if (!slot || pending >= l->backlog) return;
    if (listeners > 1 && held >= NS_TCP_POOL - TCP_RESERVE) return;

    ns_tcp_conn *c = slot;
    /* rx_buf and tx_buf are 96 KB: reset only the fields, not the buffers */
    c->rx_len = 0; c->rx_fin = 0;
    c->sink = (void *)0; c->sink_cap = 0; c->sink_len = 0;
    c->tx_len = 0;
    c->fin_queued = c->fin_sent = c->fin_acked = 0;
    c->reset = c->accepted = c->app_closed = 0;
    c->retries = 0; c->rto_at = 0; c->deadline = 0;
    tcp_memcpy(c->remote_ip, src_ip, 4);
    c->remote_port = src_port;
    c->local_port = dst_port;
    c->ack = seq + 1;
    c->seq = tcp_next_isn();
    c->snd_una = c->seq;
    c->snd_wnd = window;
    c->syn_unacked = 1;
    c->in_pool = 1;
    c->in_use = 1;
    c->state = NS_TCP_SYN_RCVD;
    ns_arp_resolve(src_ip, c->remote_mac);
    tcp_send_segment(c, TCP_SYN | TCP_ACK, (void *)0, 0);
    tcp_arm_rto(c);
}

/* The peer ACKed up to `ack`: drop those bytes from tx_buf, take its window */
static void tcp_process_ack(ns_tcp_conn *c, uint32_t ack, uint16_t window) {
    c->snd_wnd = window;
    if (!tcp_seq_lt(c->snd_una, ack) || tcp_seq_lt(c->seq, ack)) return;
    uint32_t n = ack - c->snd_una;
    if (c->syn_unacked) { c->syn_unacked = 0; n--; }
    if (c->fin_sent && ack == c->seq) { c->fin_acked = 1; n--; }
    int data = (int)n > c->tx_len ? c->tx_len : (int)n;
    if (data > 0) {
        for (int i = data; i < c->tx_len; i++) c->tx_buf[i - data] = c->tx_buf[i];
        c->tx_len -= data;
    }
    c->snd_una = ack;
    c->retries = 0;
    c->rto_at = 0;
}

/* In-order data into the sink or rx_buf (dropped if the app let go) */
static void tcp_take_data(ns_tcp_conn *c, const uint8_t *data, int len) {
    if (c->app_closed) { c->ack += (uint32_t)len; return; }
    if (c->sink) {
        uint64_t space = c->sink_cap - c->sink_len;
        int copy = (uint64_t)len > space ? (int)space : len;
        if (copy > 0) {
            tcp_memcpy(c->sink + c->sink_len, data, copy);
            c->sink_len += (uint64_t)copy;
        }
        c->ack += (uint32_t)copy;
        return;
    }
    int space = NS_TCP_RX_BUF_SIZE - c->rx_len;
    int copy = len > space ? space : len;
    if (copy > 0) {
        tcp_memcpy(c->rx_buf + c->rx_len, data, copy);
        c->rx_len += copy;
    }
    c->ack += (uint32_t)copy;
}

static void tcp_input(ns_tcp_conn *c, uint8_t flags, uint32_t seq, uint32_t ack,
                      uint16_t window, const uint8_t *data, int data_len) {
    if (flags & TCP_RST) {
        c->state = NS_TCP_CLOSED;
        c->reset = 1;
        c->rto_at = 0;
        tcp_maybe_free(c);
        return;
    }

    if (c->state == NS_TCP_SYN_SENT) {
        /* Expecting SYN+ACK that acknowledges our SYN */
        if ((flags & TCP_SYN) && (flags & TCP_ACK) && ack == c->seq) {
            c->ack = seq + 1;
            c->snd_una = ack;
            c->snd_wnd = window;
            c->syn_unacked = 0;
            c->state = NS_TCP_ESTABLISHED;
            tcp_send_segment(c, TCP_ACK, (void *)0, 0);
        }
        return;
    }

    if (flags & TCP_SYN) {
        /* Our SYN+ACK was lost: the peer resent its SYN */
        if (c->state == NS_TCP_SYN_RCVD && seq + 1 == c->ack) {
            c->seq = c->snd_una;
            tcp_send_segment(c, TCP_SYN | TCP_ACK, (void *)0, 0);
        }
        return;
    }

    if (!(flags & TCP_ACK)) return;
    tcp_process_ack(c, ack, window);

    if (c->state == NS_TCP_SYN_RCVD) {
        if (c->syn_unacked) return;
        c->state = NS_TCP_ESTABLISHED;   /* now ns_tcp_accept can hand it out */
    }

    int data_states = c->state == NS_TCP_ESTABLISHED || c->state == NS_TCP_FIN_WAIT_1 ||
                      c->state == NS_TCP_FIN_WAIT_2;
    int need_ack = 0;
    if (data_len > 0) {
        if (data_states && seq == c->ack) tcp_take_data(c, data, data_len);
        need_ack = 1;   /* in order or not: ACK what we have */
    }
    if (flags & TCP_FIN) {
        /* Only an in-order FIN (every byte before it received) closes; else
         * the peer resends the missing data first */
        if (c->ack == seq + (uint32_t)data_len && !c->rx_fin) {
            c->rx_fin = 1;
            c->ack += 1;
            if (c->state == NS_TCP_ESTABLISHED) c->state = NS_TCP_CLOSE_WAIT;
            else if (c->state == NS_TCP_FIN_WAIT_1)
                c->state = c->fin_acked ? NS_TCP_TIME_WAIT : NS_TCP_CLOSING;
            else if (c->state == NS_TCP_FIN_WAIT_2) c->state = NS_TCP_TIME_WAIT;
        }
        need_ack = 1;
    }

    if (c->fin_acked) {
        if (c->state == NS_TCP_FIN_WAIT_1) c->state = NS_TCP_FIN_WAIT_2;
        else if (c->state == NS_TCP_CLOSING) c->state = NS_TCP_TIME_WAIT;
        else if (c->state == NS_TCP_LAST_ACK) c->state = NS_TCP_CLOSED;
    }

    if (need_ack && c->state != NS_TCP_CLOSED)
        tcp_xmit(c->remote_ip, c->local_port, c->remote_port, c->seq, c->ack,
                 TCP_ACK, tcp_window(c), (void *)0, 0);
    tcp_output(c);
    if (c->state == NS_TCP_TIME_WAIT && c->in_pool) tcp_tw_add(c);
    tcp_maybe_free(c);
}

void ns_tcp_handle(const uint8_t *ip_payload, int len, const uint8_t *src_ip) {
    if (len < 20) return;
    uint16_t src_port = ((uint16_t)ip_payload[0] << 8) | ip_payload[1];
    uint16_t dst_port = ((uint16_t)ip_payload[2] << 8) | ip_payload[3];
    uint32_t seq = rd32(ip_payload + 4);
    uint32_t ack = rd32(ip_payload + 8);
    int hdr_len = ((ip_payload[12] >> 4) & 0x0F) * 4;
    uint8_t flags = ip_payload[13];
    uint16_t window = ((uint16_t)ip_payload[14] << 8) | ip_payload[15];
    if (hdr_len < 20 || hdr_len > len) return;
    const uint8_t *data = ip_payload + hdr_len;
    int data_len = len - hdr_len;

    ns_tcp_conn *c = tcp_find(dst_port, src_ip, src_port);
    /* A new SYN on a 4-tuple whose close we are still finishing: the peer
     * is done with it, start over */
    if (c && c->in_pool && (flags & TCP_SYN) && !(flags & TCP_ACK) &&
        c->app_closed && c->state != NS_TCP_SYN_RCVD) {
        tcp_free(c);
        c = (void *)0;
    }
    if (c) { tcp_input(c, flags, seq, ack, window, data, data_len); return; }

    if (flags & TCP_RST) return;
    const tcp_listener *l = tcp_find_listener(dst_port);
    tcp_tw *tw = tw_find(src_ip, dst_port, src_port);
    if ((flags & TCP_SYN) && !(flags & TCP_ACK) && l) {
        if (tw) tw->until = 0;
        tcp_passive_open(l, src_ip, src_port, dst_port, seq, window);
        return;
    }
    if (tw && data_len == 0) {
        /* the peer's FIN (after we let the slot go), or a resend of it */
        if (flags & TCP_FIN)
            tcp_xmit(src_ip, dst_port, src_port, tw->seq, seq + 1, TCP_ACK, 0, (void *)0, 0);
        return;
    }
    /* No matching connection — RST */
    uint32_t rst_ack = seq + (uint32_t)data_len;
    if (flags & TCP_SYN) rst_ack++;
    if (flags & TCP_FIN) rst_ack++;
    tcp_send_rst(src_ip, dst_port, src_port, (flags & TCP_ACK) ? ack : 0, rst_ack);
}
