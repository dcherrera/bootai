/*
 * test_ssh_fwd.c — host test: direct-tcpip channels (ssh -L / -W) and held commands in the SSH
 * core (ssh plan 4.7), against the in-process client.
 *
 *   fwd:    open to the allowed target, refused target, data over the granted window, the app's
 *           reply within the client's window, EOF/CLOSE both ways, slot reuse, too many channels
 *   hold:   a command waits while the app holds the session; forwarded data still flows;
 *           it runs once released
 *   shell:  several lines in one packet run in order, then EOF ends the shell
 *   stdin:  a command that reads the channel (push, plan 5.1): 3 MB across window adjusts reach
 *           the app in order, EOF ends it with the app's status; no stdin in a shell
 */

#include "test/host/ssh/ssh_test_client.h"
#include "ssh/ba_ssh_wire.h"
#include "efi/crypto/monocypher.h"
#include "efi/crypto/monocypher-ed25519.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

static uint64_t rng_state = 0x5eed5eed5eed5eedull;
static int test_random(void *ctx, uint8_t *out, size_t n) {
    (void)ctx;
    for (size_t i = 0; i < n; i++) {
        rng_state ^= rng_state << 13;
        rng_state ^= rng_state >> 7;
        rng_state ^= rng_state << 17;
        out[i] = (uint8_t)rng_state;
    }
    return 0;
}

static int n_exec;
static uint64_t in_bytes, in_sum;          /* stdin: bytes seen, position-weighted sum */
static int test_exec(void *ctx, const char *cmd, char *out, size_t cap, size_t *len) {
    (void)ctx;
    n_exec++;
    if (strcmp(cmd, "push") == 0) { in_bytes = in_sum = 0; *len = 0; return BA_SSH_EXEC_STDIN; }
    *len = (size_t)snprintf(out, cap, "[%s]", cmd);
    return 0;
}
static void test_stdin_data(void *ctx, const uint8_t *d, size_t n) {
    (void)ctx;
    for (size_t i = 0; i < n; i++) in_sum += (uint64_t)d[i] * ((in_bytes + i) % 251 + 1);
    in_bytes += n;
}
static int test_stdin_end(void *ctx, char *out, size_t cap, size_t *len) {
    (void)ctx;
    *len = (size_t)snprintf(out, cap, "got %llu", (unsigned long long)in_bytes);
    return in_bytes == 3000000 ? 0 : 5;
}

/* The fake app behind the forward: 127.0.0.1:8080 only, 4096-byte window, echoes on EOF */
#define FWD_WIN 4096
static struct { uint8_t in[FWD_WIN * 2]; size_t len; int eof, closed; } app[BA_SSH_MAX_FWD];
static size_t reply_size;                 /* 0 = echo; else this many bytes of 'r' */

static uint32_t fwd_open(ba_ssh *s, int ch, const char *host, uint32_t port) {
    (void)s;
    if (strcmp(host, "127.0.0.1") != 0 || port != 8080) return 0;
    memset(&app[ch], 0, sizeof(app[ch]));
    return FWD_WIN;
}
static void fwd_data(ba_ssh *s, int ch, const uint8_t *d, size_t n) {
    (void)s;
    if (app[ch].len + n <= sizeof(app[ch].in)) memcpy(app[ch].in + app[ch].len, d, n);
    app[ch].len += n;
}
static void fwd_end(ba_ssh *s, int ch, int eof) {
    (void)s;
    if (eof) app[ch].eof = 1;
    else app[ch].closed = 1;
}

static ba_ssh_config cfg;
static ba_ssh srv;
static tc cl;

static void fresh(void) {
    memset(&cfg, 0, sizeof(cfg));
    for (int i = 0; i < 32; i++) cfg.host_seed[i] = (uint8_t)(0xa0 + i);
    uint8_t seed[32], sk[64], pk[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(0x40 + i);
    crypto_ed25519_key_pair(sk, pk, seed);
    memcpy(cfg.auth_keys[0], pk, 32);
    cfg.n_auth_keys = 1;
    cfg.random = test_random;
    cfg.exec = test_exec;
    cfg.fwd_open = fwd_open;
    cfg.fwd_data = fwd_data;
    cfg.fwd_end = fwd_end;
    cfg.stdin_data = test_stdin_data;
    cfg.stdin_end = test_stdin_end;
    ba_ssh_init(&srv, &cfg);
    tc_init(&cl, &srv);
    n_exec = 0;
    reply_size = 0;
}

static int closed(void) { return srv.state == BA_SSH_CLOSED; }

/* CHANNEL_OPEN direct-tcpip as client channel `mine`; returns the reply type, *id its server id */
static int open_fwd(uint32_t mine, const char *host, uint32_t port, uint32_t window, uint32_t *id, uint32_t *code) {
    uint8_t m[256], p[256];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_OPEN);
    ba_wr_cstr(&w, "direct-tcpip");
    ba_wr_u32(&w, mine);
    ba_wr_u32(&w, window);
    ba_wr_u32(&w, 32768);
    ba_wr_cstr(&w, host);
    ba_wr_u32(&w, port);
    ba_wr_cstr(&w, "127.0.0.1");
    ba_wr_u32(&w, 50000);
    tc_send(&cl, m, w.len);
    int n = tc_recv(&cl, p, sizeof(p));
    if (n <= 0) return -1;
    ba_rd r;
    ba_rd_init(&r, p + 1, (size_t)n - 1);
    uint32_t peer = ba_rd_u32(&r), second = ba_rd_u32(&r);
    if (peer != mine) return -2;
    if (id) *id = second;
    if (code) *code = second;
    return p[0];
}

static void chan_msg(uint8_t type, uint32_t id) {
    uint8_t m[8];
    m[0] = type;
    ba_put_be32(m + 1, id);
    tc_send(&cl, m, 5);
}

static void chan_data(uint32_t id, const void *d, size_t n) {
    static uint8_t m[40000];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_DATA);
    ba_wr_u32(&w, id);
    ba_wr_str(&w, d, n);
    tc_send(&cl, m, w.len);
}

/* Read the server's packets for client channel `mine`: data appended to out, EOF / CLOSE flags */
static size_t collect(uint32_t mine, uint8_t *out, size_t cap, int *eof, int *cls) {
    static uint8_t p[BA_SSH_MAX_PACKET];
    size_t got = 0;
    tc_pull(&cl);
    for (;;) {
        int n = tc_recv(&cl, p, sizeof(p));
        if (n <= 0) return got;
        ba_rd r;
        ba_rd_init(&r, p, (size_t)n);
        uint8_t t = ba_rd_u8(&r);
        if (ba_rd_u32(&r) != mine) continue;
        if (t == SSH_MSG_CHANNEL_DATA) {
            uint32_t dn;
            const uint8_t *d = ba_rd_str(&r, &dn);
            if (got + dn <= cap) memcpy(out + got, d, dn);
            got += dn;
        } else if (t == SSH_MSG_CHANNEL_EOF && eof) {
            *eof = 1;
        } else if (t == SSH_MSG_CHANNEL_CLOSE && cls) {
            *cls = 1;
        }
    }
}

/* The app answers channel ch: echo (or reply_size bytes), then close */
static size_t app_reply(int ch) {
    static uint8_t buf[200000];
    size_t n;
    if (reply_size) { n = reply_size; memset(buf, 'r', n); }
    else { memcpy(buf, "echo:", 5); memcpy(buf + 5, app[ch].in, app[ch].len); n = 5 + app[ch].len; }
    size_t sent = ba_ssh_fwd_send(&srv, ch, buf, n);
    return sent;
}

static void test_fwd(void) {
    uint32_t id = 0, code = 0;
    uint8_t out[300000];
    int eof = 0, cls = 0;

    fresh();
    tc_connect(&cl);
    CHECK(open_fwd(5, "127.0.0.1", 8080, 100000, &id, 0) == SSH_MSG_CHANNEL_OPEN_CONFIRMATION &&
          id == BA_SSH_FWD_ID0, "fwd: direct-tcpip to 127.0.0.1:8080 opens (no session needed)");
    CHECK(srv.fwd[0].my_window == FWD_WIN, "fwd: the app's window is granted");
    chan_data(id, "GET /health", 11);
    chan_msg(SSH_MSG_CHANNEL_EOF, id);
    CHECK(app[0].len == 11 && memcmp(app[0].in, "GET /health", 11) == 0 && app[0].eof, "fwd: bytes and EOF reach the app");
    CHECK(app_reply(0) == 16, "fwd: the app's reply is taken");
    ba_ssh_fwd_close(&srv, 0);
    size_t n = collect(5, out, sizeof(out), &eof, &cls);
    CHECK(n == 16 && memcmp(out, "echo:GET /health", 16) == 0 && eof && cls, "fwd: reply, EOF, CLOSE reach the client");
    CHECK(srv.fwd[0].state == BA_FWD_CLOSING, "fwd: slot waits for the client's CLOSE");
    chan_msg(SSH_MSG_CHANNEL_CLOSE, id);
    CHECK(srv.fwd[0].state == BA_FWD_FREE && !app[0].closed, "fwd: client CLOSE frees it, no callback after the app's close");
    for (int i = 0; i < 6; i++) {
        uint32_t k;
        if (open_fwd(10 + (uint32_t)i, "127.0.0.1", 8080, 100000, &k, 0) != SSH_MSG_CHANNEL_OPEN_CONFIRMATION) { id = 999; break; }
        ba_ssh_fwd_close(&srv, (int)(k - BA_SSH_FWD_ID0));
        collect(10 + (uint32_t)i, out, sizeof(out), 0, 0);
        chan_msg(SSH_MSG_CHANNEL_CLOSE, k);
    }
    CHECK(id != 999 && !closed(), "fwd: six open/close rounds reuse the slots");

    fresh();
    tc_connect(&cl);
    CHECK(open_fwd(1, "10.0.0.1", 22, 1000, 0, &code) == SSH_MSG_CHANNEL_OPEN_FAILURE && code == 2 && !closed(),
          "fwd: another host is refused (connect failed), session stays");
    CHECK(open_fwd(1, "127.0.0.1", 8081, 1000, 0, &code) == SSH_MSG_CHANNEL_OPEN_FAILURE && code == 2,
          "fwd: another port is refused");
    int ok = 1;
    for (uint32_t i = 0; i < BA_SSH_MAX_FWD; i++)
        ok &= open_fwd(20 + i, "127.0.0.1", 8080, 1000, 0, 0) == SSH_MSG_CHANNEL_OPEN_CONFIRMATION;
    CHECK(ok && open_fwd(30, "127.0.0.1", 8080, 1000, 0, &code) == SSH_MSG_CHANNEL_OPEN_FAILURE && code == 4,
          "fwd: BA_SSH_MAX_FWD open at once, one more refused (resource shortage)");
    CHECK(tc_open(&cl) == 0, "fwd: a session channel opens beside them");
    tc_exec_req(&cl, "meminfo");
    tc_collect(&cl);
    CHECK(cl.data_len == 9 && memcmp(cl.data, "[meminfo]", 9) == 0 && cl.exit_status == 0, "fwd: exec on the session beside forwards");
    chan_msg(SSH_MSG_CHANNEL_CLOSE, BA_SSH_FWD_ID0 + 2);
    CHECK(app[2].closed && srv.fwd[2].state == BA_FWD_FREE, "fwd: client CLOSE tells the app (fwd_end eof=0)");

    fresh();
    tc_connect(&cl);
    open_fwd(3, "127.0.0.1", 8080, 100000, &id, 0);
    static uint8_t big[FWD_WIN + 1];
    memset(big, 'x', sizeof(big));
    chan_data(id, big, sizeof(big));
    CHECK(closed(), "fwd: data over the granted window disconnects");

    fresh();
    tc_connect(&cl);
    open_fwd(3, "127.0.0.1", 8080, 1000, &id, 0);
    reply_size = 150000;
    size_t sent = app_reply(0);
    eof = cls = 0;
    n = collect(3, out, sizeof(out), &eof, &cls);
    CHECK(sent == 1000 && n == 1000, "fwd: the app's send stops at the client's 1000-byte window");
    uint8_t m[16];
    m[0] = SSH_MSG_CHANNEL_WINDOW_ADJUST;
    ba_put_be32(m + 1, id);
    ba_put_be32(m + 5, 1u << 20);
    tc_send(&cl, m, 9);
    size_t more = 0;
    for (int round = 0; round < 100 && sent + more < reply_size; round++) {
        static uint8_t rest[200000];
        memset(rest, 'r', reply_size);
        size_t k = ba_ssh_fwd_send(&srv, 0, rest, reply_size - sent - more);
        more += k;
        n += collect(3, out + n, sizeof(out) - n, 0, 0);
        if (!k) break;
    }
    int all_r = 1;
    for (size_t i = 0; i < n && i < sizeof(out); i++) all_r &= out[i] == 'r';
    CHECK(sent + more == reply_size && n == reply_size && all_r, "fwd: the rest follows WINDOW_ADJUST, 150000 bytes intact");
}

static void test_hold(void) {
    uint32_t id = 0;
    fresh();
    tc_connect(&cl);
    tc_open(&cl);
    open_fwd(9, "127.0.0.1", 8080, 100000, &id, 0);
    srv.hold = 1;
    tc_exec_req(&cl, "meminfo");
    CHECK(n_exec == 0 && srv.cmd_pending, "hold: exec waits while the app holds the session");
    chan_data(id, "abc", 3);
    ba_ssh_poll(&srv);
    CHECK(app[0].len == 0, "hold: packets behind a pending command wait too");
    srv.hold = 0;
    ba_ssh_poll(&srv);
    tc_pull(&cl);
    tc_collect(&cl);
    CHECK(n_exec == 1 && cl.data_len == 9 && cl.exit_status == 0 && app[0].len == 3,
          "hold: released, the command runs and the packets behind it arrive");

    fresh();
    tc_connect(&cl);
    open_fwd(9, "127.0.0.1", 8080, 100000, &id, 0);
    srv.hold = 1;
    chan_data(id, "abc", 3);
    CHECK(app[0].len == 3, "hold: forwarded data flows while held (no command pending)");
}

static void test_shell(void) {
    fresh();
    tc_connect(&cl);
    tc_open(&cl);
    uint8_t m[64];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_REQUEST);
    ba_wr_u32(&w, 0);
    ba_wr_cstr(&w, "shell");
    ba_wr_u8(&w, 0);
    tc_send(&cl, m, w.len);
    const char *in = "one\ntwo\n  three\n\nfour";
    chan_data(0, in, strlen(in));
    chan_msg(SSH_MSG_CHANNEL_EOF, 0);
    int status = -1;
    for (int i = 0; i < 8; i++) {
        ba_ssh_poll(&srv);
        tc_pull(&cl);
        tc_collect(&cl);                   /* resets exit_status each call */
        if (cl.exit_status >= 0) status = cl.exit_status;
    }
    cl.data[cl.data_len] = 0;
    const char *a = strstr((char *)cl.data, "[one]"), *b = strstr((char *)cl.data, "[two]");
    const char *c = strstr((char *)cl.data, "[three]"), *d = strstr((char *)cl.data, "[four]");
    CHECK(n_exec == 4 && a && b && c && d && a < b && b < c && c < d, "shell: four lines in one packet run in order");
    CHECK(status == 0 && cl.got_close, "shell: EOF ends it once the last line ran");
}

static void shell_req(void) {
    uint8_t m[64];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_REQUEST);
    ba_wr_u32(&w, 0);
    ba_wr_cstr(&w, "shell");
    ba_wr_u8(&w, 0);
    tc_send(&cl, m, w.len);
}

static void test_stdin(void) {
    fresh();
    cl.window = 1u << 20;
    tc_connect(&cl);
    tc_open(&cl);
    tc_exec_req(&cl, "push");
    static uint8_t chunk[32768];
    uint64_t want_sum = 0;
    size_t sent = 0;
    while (sent < 3000000 && !closed()) {
        size_t k = 3000000 - sent < sizeof(chunk) ? 3000000 - sent : sizeof(chunk);
        for (size_t i = 0; i < k; i++) {
            chunk[i] = (uint8_t)((sent + i) * 7 + 3);
            want_sum += (uint64_t)chunk[i] * ((sent + i) % 251 + 1);
        }
        chan_data(0, chunk, k);             /* the core's WINDOW_ADJUSTs keep its 2 MB window open */
        sent += k;
    }
    CHECK(!closed() && in_bytes == 3000000 && in_sum == want_sum, "stdin: 3 MB in 32 KB packets reach the app in order");
    CHECK(srv.ch_stdin && !srv.ch_finish, "stdin: the command waits for EOF");
    chan_msg(SSH_MSG_CHANNEL_EOF, 0);
    ba_ssh_poll(&srv);
    tc_pull(&cl);
    tc_collect(&cl);
    CHECK(cl.exit_status == 0 && cl.data_len == 11 && memcmp(cl.data, "got 3000000", 11) == 0 && cl.got_close,
          "stdin: EOF ends it with the app's output and status");

    fresh();
    tc_connect(&cl);
    tc_open(&cl);
    tc_exec_req(&cl, "push");
    chan_data(0, "short", 5);
    chan_msg(SSH_MSG_CHANNEL_EOF, 0);
    ba_ssh_poll(&srv);
    tc_pull(&cl);
    tc_collect(&cl);
    CHECK(cl.exit_status == 5, "stdin: the app's failure status comes back");

    fresh();
    tc_connect(&cl);
    tc_open(&cl);
    shell_req();
    chan_data(0, "push\n", 5);
    int status = -1;
    chan_msg(SSH_MSG_CHANNEL_EOF, 0);
    for (int i = 0; i < 4; i++) {
        ba_ssh_poll(&srv);
        tc_pull(&cl);
        tc_collect(&cl);
        if (cl.exit_status >= 0) status = cl.exit_status;
    }
    CHECK(!srv.ch_stdin && status == 0 && in_bytes == 0, "stdin: not in a shell (the line runs, reads nothing)");
}

int main(void) {
    test_fwd();
    test_hold();
    test_shell();
    test_stdin();
    printf(fails ? "%d FAILED\n" : "all ok\n", fails);
    return fails ? 1 : 0;
}
