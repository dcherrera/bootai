/*
 * test_ns_tcp.c — host test: efi/ns_tcp.c + efi/ns_tcp_api.c (the TCP pool)
 * against scripted peers, a fake IP layer (segments land in an outbox) and a
 * fake clock (Stall and advance() move it).
 *
 *   backlog:   8 SYNs before any accept all get SYN+ACK, none a RST
 *   pool:      a SYN past the pool is dropped (no RST); resent later, it gets in
 *   reserve:   with two listeners one port holds 6 slots, the other still gets in
 *   request:   read / write / close; every byte + FIN; the slot goes back;
 *              a resent FIN after that is ACKed from TIME_WAIT, not RST
 *   nb:        read = 0 with nothing in, EOF after FIN, RESET after RST
 *   retransmit: a lost data segment is resent after the RTO, bytes in order
 *   synack:    a lost SYN+ACK is resent (peer's SYN again, or the timer)
 *   txfull:    write takes what fits in tx_buf; the rest once ACKs free it
 *   zerowin:   nothing sent into a zero window; a 1-byte probe on the timer
 *   giveup:    a peer that never ACKs: RST after the retries; a closed slot is freed in 5 s
 *   handshake data: data on the handshake's ACK is kept
 *   connect:   the outbound connection still opens, sends, closes
 */

#include "efi/efi.h"
#include "efi/ns_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

/* ---- fakes: clock, boot services, the layers under TCP ---- */

EFI_BOOT_SERVICES *gBS;
static EFI_BOOT_SERVICES fake_bs;
static uint64_t now_us = 1000000;
static void (*on_poll)(void);

static EFI_STATUS EFIAPI f_stall(UINTN us) { now_us += us; return EFI_SUCCESS; }
uint64_t ns_now_ms(void) { return now_us / 1000; }
uint32_t ns_entropy32(void) { return 0x1234567; }

static ns_state g_st = { .ip = { 10, 0, 0, 1 }, .ip_ready = 1 };
ns_state *ns_get_state(void) { return &g_st; }
int ns_is_ready(void) { return 1; }
int ns_arp_resolve(const uint8_t *ip, uint8_t *mac) { (void)ip; memset(mac, 0x11, 6); return 0; }
void efi_print_ascii(const char *s) { (void)s; }
void ns_poll(void) { if (on_poll) on_poll(); ns_tcp_tick(); }

static const uint8_t PEER[4] = { 10, 0, 0, 2 };
#define TCP_LINGER_TEST_MS 5100   /* TCP_LINGER_MS + a tick */
#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

typedef struct {
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint8_t  flags;
    uint16_t win;
    int      len;
    uint8_t  data[1500];
} seg;

static seg out[20000];
static int nout;
static int drop_data;      /* lose the next N data segments we send */
static int drop_synack;    /* lose the next N SYN+ACKs */

int ns_ip_send(const uint8_t *dst, uint8_t proto, const uint8_t *p, int len) {
    (void)dst; (void)proto;
    seg s;
    s.sport = (uint16_t)(p[0] << 8 | p[1]);
    s.dport = (uint16_t)(p[2] << 8 | p[3]);
    s.seq = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    s.ack = (uint32_t)p[8] << 24 | (uint32_t)p[9] << 16 | (uint32_t)p[10] << 8 | p[11];
    int hl = (p[12] >> 4) * 4;
    s.flags = p[13];
    s.win = (uint16_t)(p[14] << 8 | p[15]);
    s.len = len - hl;
    memcpy(s.data, p + hl, (size_t)s.len);
    if (s.len > 0 && drop_data > 0) { drop_data--; return 0; }   /* lost on the wire */
    if ((s.flags & (F_SYN | F_ACK)) == (F_SYN | F_ACK) && drop_synack > 0) { drop_synack--; return 0; }
    if (nout < (int)(sizeof(out) / sizeof(out[0]))) out[nout++] = s;
    return 0;
}

static void advance(int ms) {
    for (int i = 0; i < ms; i++) { now_us += 1000; ns_poll(); }
}

/* ---- scripted peers ---- */

typedef struct {
    uint16_t port, lport;
    uint32_t seq, ack;     /* ours as the peer: next to send / next expected */
    uint16_t win;
    uint8_t  got[200000];
    int      got_len;
    int      got_fin;
    int      rst;
} cli;

static void peer_seg(cli *c, uint8_t flags, uint32_t seq, const void *d, int len) {
    uint8_t p[1600];
    memset(p, 0, 20);
    p[0] = (uint8_t)(c->port >> 8); p[1] = (uint8_t)c->port;
    p[2] = (uint8_t)(c->lport >> 8); p[3] = (uint8_t)c->lport;
    p[4] = (uint8_t)(seq >> 24); p[5] = (uint8_t)(seq >> 16); p[6] = (uint8_t)(seq >> 8); p[7] = (uint8_t)seq;
    p[8] = (uint8_t)(c->ack >> 24); p[9] = (uint8_t)(c->ack >> 16);
    p[10] = (uint8_t)(c->ack >> 8); p[11] = (uint8_t)c->ack;
    p[12] = 0x50;
    p[13] = flags;
    p[14] = (uint8_t)(c->win >> 8); p[15] = (uint8_t)c->win;
    if (len > 0) memcpy(p + 20, d, (size_t)len);
    ns_tcp_handle(p, 20 + len, PEER);
}

static void cli_init(cli *c, uint16_t port, uint16_t lport) {
    memset(c, 0, sizeof(*c));
    c->port = port;
    c->lport = lport;
    c->seq = 1000u * port;
    c->win = 65535;
}

/* Segments we sent to this peer since index `from` */
static int count_to(const cli *c, int from, uint8_t flags_all) {
    int n = 0;
    for (int i = from; i < nout; i++)
        if (out[i].dport == c->port && (out[i].flags & flags_all) == flags_all) n++;
    return n;
}

static const seg *last_to(const cli *c, uint8_t flags_all) {
    for (int i = nout - 1; i >= 0; i--)
        if (out[i].dport == c->port && (out[i].flags & flags_all) == flags_all) return &out[i];
    return 0;
}

static void cli_syn(cli *c) { peer_seg(c, F_SYN, c->seq, 0, 0); }

/* SYN -> SYN+ACK -> ACK; 0 = established from the peer's side */
static int cli_connect(cli *c) {
    int from = nout;
    cli_syn(c);
    if (count_to(c, from, F_SYN | F_ACK) == 0) return -1;
    const seg *sa = last_to(c, F_SYN | F_ACK);
    c->ack = sa->seq + 1;
    c->seq++;
    peer_seg(c, F_ACK, c->seq, 0, 0);
    return 0;
}

static void cli_send(cli *c, const char *d) {
    int n = (int)strlen(d);
    peer_seg(c, F_ACK | F_PSH, c->seq, d, n);
    c->seq += (uint32_t)n;
}

/* Take every in-order byte (and a FIN) we sent this peer, ACK it */
static void cli_collect(cli *c) {
    int moved = 1;
    while (moved) {
        moved = 0;
        for (int i = 0; i < nout; i++) {
            const seg *s = &out[i];
            if (s->dport != c->port) continue;
            if (s->flags & F_RST) c->rst = 1;
            if (s->seq != c->ack || (s->len == 0 && !(s->flags & F_FIN))) continue;
            if (s->len > 0) {
                memcpy(c->got + c->got_len, s->data, (size_t)s->len);
                c->got_len += s->len;
                c->ack += (uint32_t)s->len;
                moved = 1;
            }
            if ((s->flags & F_FIN) && !c->got_fin) { c->got_fin = 1; c->ack++; moved = 1; }
        }
    }
    peer_seg(c, F_ACK, c->seq, 0, 0);
}

static int pool_used(void) {
    /* every pool slot the stack holds shows in netstat; count via accept-free probe */
    extern ns_tcp_conn g_tcp_pool[NS_TCP_POOL];
    int n = 0;
    for (int i = 0; i < NS_TCP_POOL; i++) n += g_tcp_pool[i].in_use;
    return n;
}

static int rst_to_any(int from) {
    int n = 0;
    for (int i = from; i < nout; i++) n += (out[i].flags & F_RST) != 0;
    return n;
}

/* Close and finish every pool connection, empty the listeners */
static void reset_stack(void) {
    extern ns_tcp_conn g_tcp_pool[NS_TCP_POOL];
    for (int i = 0; i < NS_TCP_POOL; i++) g_tcp_pool[i].in_use = 0;
    ns_tcp_unlisten(8080);
    ns_tcp_unlisten(22);
    advance(40000);   /* TIME_WAIT entries age out */
    nout = 0;
    drop_data = drop_synack = 0;
}

/* ---- tests ---- */

static cli C[12];

static void test_backlog(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    int from = nout, ok = 0;
    for (int i = 0; i < 8; i++) { cli_init(&C[i], (uint16_t)(40000 + i), 8080); ok += cli_connect(&C[i]) == 0; }
    CHECK(ok == 8, "backlog: 8 SYNs with no accept pending all get SYN+ACK");
    CHECK(rst_to_any(from) == 0, "backlog: no RST to any of them");
    ns_tcp_conn *a[8];
    int got = 0;
    for (int i = 0; i < 8; i++) { a[i] = ns_tcp_accept(8080); got += a[i] != 0; }
    CHECK(got == 8 && a[0] != a[7], "backlog: accept hands out all 8, distinct");
    CHECK(ns_tcp_accept(8080) == 0, "backlog: a 9th accept is NULL (non-blocking)");

    cli_init(&C[8], 40008, 8080);
    from = nout;
    cli_syn(&C[8]);
    CHECK(count_to(&C[8], from, F_SYN | F_ACK) == 0 && rst_to_any(from) == 0,
          "pool: a SYN past the pool is dropped, no RST");
    /* one request finishes, its slot comes back, the resent SYN gets in */
    if (!a[0]) return;   /* nothing accepted: the checks above failed */
    ns_tcp_close(a[0]);
    cli_collect(&C[0]);
    peer_seg(&C[0], F_FIN | F_ACK, C[0].seq, 0, 0);
    C[0].seq++;
    advance(1);
    CHECK(pool_used() == 7, "pool: the closed slot is back");
    CHECK(cli_connect(&C[8]) == 0, "pool: the resent SYN gets a slot");
}

static void test_reserve(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    ns_tcp_listen(22, 2);
    int ok = 0;
    for (int i = 0; i < 8; i++) { cli_init(&C[i], (uint16_t)(41000 + i), 8080); ok += cli_connect(&C[i]) == 0; }
    CHECK(ok == NS_TCP_POOL - 2, "reserve: with 2 listeners, 8080 holds at most 6 slots");
    cli_init(&C[9], 41100, 22);
    CHECK(cli_connect(&C[9]) == 0, "reserve: port 22 still gets a slot");
    CHECK(ns_tcp_accept(22) != 0, "reserve: and accept(22) returns it");
}

static void test_request(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0];
    cli_init(c, 42000, 8080);
    cli_connect(c);
    ns_tcp_conn *k = ns_tcp_accept(8080);
    char buf[256];
    CHECK(k && ns_tcp_read(k, buf, sizeof buf) == 0, "nb: read with nothing in = 0");
    cli_send(c, "GET /health HTTP/1.0\r\n\r\n");
    int n = ns_tcp_read(k, buf, sizeof buf);
    CHECK(n == 24 && memcmp(buf, "GET /health", 11) == 0, "request: read returns the request");
    uint8_t body[3000];
    for (int i = 0; i < 3000; i++) body[i] = (uint8_t)(i * 7);
    CHECK(ns_tcp_write(k, body, 3000) == 3000, "request: write takes 3000 bytes");
    ns_tcp_close(k);
    cli_collect(c);
    CHECK(c->got_len == 3000 && memcmp(c->got, body, 3000) == 0 && c->got_fin,
          "request: peer gets every byte in order, then FIN");
    CHECK(pool_used() == 0, "request: slot freed once our FIN is ACKed");
    int from = nout;
    peer_seg(c, F_FIN | F_ACK, c->seq, 0, 0);
    peer_seg(c, F_FIN | F_ACK, c->seq, 0, 0);   /* our ACK "lost": FIN again */
    CHECK(count_to(c, from, F_ACK) == 2 && rst_to_any(from) == 0,
          "request: the peer's FIN (and its resend) is ACKed from TIME_WAIT, not RST");
    const seg *a = last_to(c, F_ACK);
    CHECK(a && a->ack == c->seq + 1, "request: that ACK covers the FIN");
}

static void test_nb_eof_reset(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0], *d = &C[1];
    cli_init(c, 43000, 8080);
    cli_init(d, 43001, 8080);
    cli_connect(c);
    cli_connect(d);
    ns_tcp_conn *kc = ns_tcp_accept(8080), *kd = ns_tcp_accept(8080);
    cli_send(c, "hi");
    peer_seg(c, F_FIN | F_ACK, c->seq, 0, 0);
    char buf[16];
    CHECK(ns_tcp_read(kc, buf, sizeof buf) == 2, "nb: data before the FIN is read first");
    CHECK(ns_tcp_read(kc, buf, sizeof buf) == NS_TCP_EOF, "nb: then EOF");
    peer_seg(d, F_RST | F_ACK, d->seq, 0, 0);
    CHECK(ns_tcp_read(kd, buf, sizeof buf) == NS_TCP_RESET, "nb: RST reads as NS_TCP_RESET");
    CHECK(ns_tcp_write(kd, "x", 1) == NS_TCP_RESET, "nb: and write too");
    ns_tcp_close(kd);
    uint8_t ip[4]; uint16_t port;
    ns_tcp_peer(kc, ip, &port);
    CHECK(memcmp(ip, PEER, 4) == 0 && port == 43000, "peer: remote IP and port");
}

static void test_retransmit(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0];
    cli_init(c, 44000, 8080);
    cli_connect(c);
    ns_tcp_conn *k = ns_tcp_accept(8080);
    uint8_t body[5000];
    for (int i = 0; i < 5000; i++) body[i] = (uint8_t)(i * 13 + 1);
    drop_data = 1;                     /* the first segment never arrives */
    ns_tcp_write(k, body, 5000);
    cli_collect(c);
    CHECK(c->got_len == 0, "retransmit: first segment lost, peer has nothing in order");
    advance(150);
    cli_collect(c);
    CHECK(c->got_len == 0, "retransmit: nothing resent before the RTO");
    advance(100);
    cli_collect(c);
    CHECK(c->got_len == 5000 && memcmp(c->got, body, 5000) == 0,
          "retransmit: resent after the RTO, all 5000 bytes in order");
    CHECK(ns_tcp_unsent(k) == 0, "retransmit: tx_buf empty once ACKed");
}

static void test_synack_lost(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0];
    cli_init(c, 45000, 8080);
    drop_synack = 1;
    CHECK(cli_connect(c) != 0, "synack: first SYN+ACK lost");
    int from = nout;
    cli_syn(c);   /* the peer resends its SYN */
    CHECK(count_to(c, from, F_SYN | F_ACK) == 1, "synack: a resent SYN gets the SYN+ACK again");
    cli *d = &C[1];
    cli_init(d, 45001, 8080);
    drop_synack = 1;
    cli_syn(d);
    from = nout;
    advance(250);
    CHECK(count_to(d, from, F_SYN | F_ACK) == 1, "synack: or the timer resends it");
}

static void test_txfull(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0];
    cli_init(c, 46000, 8080);
    cli_connect(c);
    ns_tcp_conn *k = ns_tcp_accept(8080);
    static uint8_t big[100000];
    for (int i = 0; i < (int)sizeof big; i++) big[i] = (uint8_t)(i ^ (i >> 8));
    int n = ns_tcp_write(k, big, (int)sizeof big);
    CHECK(n == NS_TCP_TX_BUF_SIZE, "txfull: write takes what fits in tx_buf");
    CHECK(ns_tcp_write(k, big + n, 10) == 0, "txfull: then 0 until ACKs come");
    int sent = n;
    for (int round = 0; round < 100 && sent < (int)sizeof big; round++) {
        cli_collect(c);
        int m = ns_tcp_write(k, big + sent, (int)sizeof big - sent);
        if (m > 0) sent += m;
    }
    for (int prev = -1; prev != c->got_len; ) { prev = c->got_len; cli_collect(c); }
    CHECK(sent == (int)sizeof big && c->got_len == (int)sizeof big &&
          memcmp(c->got, big, sizeof big) == 0, "txfull: 100 KB through a 32 KB tx_buf, in order");
}

static void test_zerowin(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0];
    cli_init(c, 47000, 8080);
    c->win = 0;
    cli_connect(c);
    ns_tcp_conn *k = ns_tcp_accept(8080);
    int from = nout;
    ns_tcp_write(k, "hello world", 11);
    int data = 0;
    for (int i = from; i < nout; i++) data += out[i].len;
    CHECK(data == 0, "zerowin: nothing sent into a zero window");
    advance(250);
    const seg *p = last_to(c, F_ACK);
    CHECK(p && p->len == 1, "zerowin: a 1-byte probe when the timer fires");
    c->win = 65535;
    cli_collect(c);
    advance(1);
    cli_collect(c);
    CHECK(c->got_len == 11 && memcmp(c->got, "hello world", 11) == 0,
          "zerowin: the window opens, the rest follows");
}

static void test_giveup(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0];
    cli_init(c, 48000, 8080);
    cli_connect(c);
    ns_tcp_conn *k = ns_tcp_accept(8080);
    ns_tcp_write(k, "data nobody acks", 16);
    advance(30000);
    char buf[8];
    CHECK(last_to(c, F_RST) != 0 && ns_tcp_read(k, buf, sizeof buf) == NS_TCP_RESET,
          "giveup: a peer that never ACKs gets a RST after the retries; read sees RESET");
    ns_tcp_close(k);
    CHECK(pool_used() == 0, "giveup: close frees the slot");

    /* closed by the app, peer gone: freed by the linger deadline */
    cli *d = &C[1];
    cli_init(d, 48001, 8080);
    cli_connect(d);
    k = ns_tcp_accept(8080);
    ns_tcp_write(k, "bye", 3);
    ns_tcp_close(k);
    advance(TCP_LINGER_TEST_MS);
    CHECK(pool_used() == 0, "linger: a closed slot whose peer went quiet is freed in 5 s");
}

static void test_handshake_data(void) {
    reset_stack();
    ns_tcp_listen(8080, NS_TCP_BACKLOG);
    cli *c = &C[0];
    cli_init(c, 49000, 8080);
    cli_syn(c);
    const seg *sa = last_to(c, F_SYN | F_ACK);
    c->ack = sa->seq + 1;
    c->seq++;
    cli_send(c, "GET / HTTP/1.0\r\n\r\n");   /* ACK of the SYN+ACK carries data */
    ns_tcp_conn *k = ns_tcp_accept(8080);
    char buf[64];
    CHECK(k && ns_tcp_read(k, buf, sizeof buf) == 18, "handshake data: data on the handshake ACK is kept");
}

/* the "server" answers our SYN from inside connect()'s poll loop */
static cli *srv;
static void srv_respond(void) {
    const seg *s = 0;
    for (int i = nout - 1; i >= 0; i--)
        if (out[i].dport == srv->port) { s = &out[i]; break; }
    if (!s) return;
    if (s->flags == F_SYN && srv->ack == 0) {
        srv->lport = s->sport;
        srv->ack = s->seq + 1;
        peer_seg(srv, F_SYN | F_ACK, srv->seq, 0, 0);
        srv->seq++;
    } else if ((s->flags & F_FIN) && !srv->got_fin) {
        srv->got_fin = 1;
        srv->ack = s->seq + 1;
        peer_seg(srv, F_FIN | F_ACK, srv->seq, 0, 0);
        srv->seq++;
    }
}

static void test_connect(void) {
    reset_stack();
    static cli s;
    cli_init(&s, 8123, 0);
    s.ack = 0;
    srv = &s;
    on_poll = srv_respond;
    ns_tcp_conn *k = malloc(sizeof(ns_tcp_conn));
    int rc = ns_tcp_connect(PEER, 8123, k, 3000);
    CHECK(rc == 0 && k->state == NS_TCP_ESTABLISHED, "connect: SYN -> SYN+ACK -> established");
    CHECK(ns_tcp_send(k, "GET /m HTTP/1.0\r\n\r\n", 19) == 19, "connect: send queues the request");
    const seg *g = last_to(&s, F_PSH);
    CHECK(g && g->len == 19, "connect: the request is on the wire");
    ns_tcp_close(k);
    CHECK(k->state == NS_TCP_CLOSED && s.got_fin, "connect: close sends FIN and finishes");
    on_poll = 0;
    free(k);
}

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);   /* every line out even if a broken stack crashes the test */
    fake_bs.Stall = f_stall;
    gBS = &fake_bs;
    test_backlog();
    test_reserve();
    test_request();
    test_nb_eof_reset();
    test_retransmit();
    test_synack_lost();
    test_txfull();
    test_zerowin();
    test_giveup();
    test_handshake_data();
    test_connect();
    printf(fails ? "FAIL (%d)\n" : "PASS\n", fails);
    return fails ? 1 : 0;
}
