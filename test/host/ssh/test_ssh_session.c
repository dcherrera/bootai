/*
 * test_ssh_session.c — host test: the SSH server core against an in-process client
 * (ssh plan 2.4 / 3.4). Each case runs a fresh session.
 *
 *   exec:       handshake, host signature, auth, exec output + exit status, blocked command
 *   auth:       unknown key, a forged signature for an authorized key, too many tries
 *   integrity:  a flipped ciphertext bit, a replayed packet, a bad length: connection dropped
 *   kex:        no strict KEX, a message before KEXINIT (Terrapin), other ciphers: refused
 *   pq:         mlkem768x25519-sha256 negotiated (client order), curve25519 fallback, bad ML-KEM
 *               key / wrong init length refused, a tampered reply fails the host signature
 *   order:      a channel before auth, a service other than ssh-userauth: refused
 *   framing:    a packet cut short waits, then completes; a huge length is refused
 *   window:     output never exceeds the client's window and resumes on WINDOW_ADJUST
 *   entropy:    no random source = no session
 *   fuzz:       garbage after the identification, mutated KEX packets, random encrypted
 *               packets after auth: no crash, no hang, session ends or carries on
 */

#include "test/host/ssh/ssh_test_client.h"
#include "ssh/ba_ssh_wire.h"
#include "ssh/ba_ssh_keys.h"
#include "efi/crypto/monocypher.h"
#include "efi/crypto/monocypher-ed25519.h"
#include "efi/crypto/ba_mlkem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

static uint64_t rng_state = 0x1234567890abcdefull;
static uint64_t xs(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}
static int test_random(void *ctx, uint8_t *out, size_t n) {
    (void)ctx;
    for (size_t i = 0; i < n; i++) out[i] = (uint8_t)xs();
    return 0;
}
static int no_random(void *ctx, uint8_t *out, size_t n) { (void)ctx; (void)out; (void)n; return -1; }

static int test_exec(void *ctx, const char *cmd, char *out, size_t cap, size_t *len) {
    (void)ctx;
    *len = 0;
    if (strcmp(cmd, "chat") == 0) return BA_SSH_EXEC_BLOCKED;
    if (strncmp(cmd, "big ", 4) == 0) {
        size_t n = (size_t)atol(cmd + 4);
        if (n > cap) n = cap;
        for (size_t i = 0; i < n; i++) out[i] = (char)('A' + i % 26);
        *len = n;
        return 0;
    }
    if (strcmp(cmd, "meminfo") == 0) {
        *len = (size_t)snprintf(out, cap, "  Memory: 8192 MB\r\n");
        return 0;
    }
    *len = (size_t)snprintf(out, cap, "  %s\r\n", cmd);
    return 0;
}

static ba_ssh_config cfg;
static ba_ssh srv;
static tc cl;

static void fresh(void) {
    memset(&cfg, 0, sizeof(cfg));
    for (int i = 0; i < 32; i++) cfg.host_seed[i] = (uint8_t)(0xa0 + i);
    uint8_t seed[32], sk[64], pk[32];
    for (int i = 0; i < 32; i++) seed[i] = (uint8_t)(0x40 + i);    /* the client's default key */
    crypto_ed25519_key_pair(sk, pk, seed);
    memcpy(cfg.auth_keys[0], pk, 32);
    cfg.n_auth_keys = 1;
    cfg.random = test_random;
    cfg.exec = test_exec;
    ba_ssh_init(&srv, &cfg);
    tc_init(&cl, &srv);
}

static int closed(void) { return srv.state == BA_SSH_CLOSED; }

static void test_exec_path(void) {
    fresh();
    CHECK(tc_version(&cl) == 0 && strncmp(cl.v_s, "SSH-2.0-", 8) == 0, "exec: identification exchanged");
    int k = tc_kex(&cl);
    CHECK(k == 0, "exec: kex done, host signature over H verifies");
    uint8_t seed[32], sk[64], hpk[32];
    memcpy(seed, cfg.host_seed, 32);
    crypto_ed25519_key_pair(sk, hpk, seed);
    CHECK(memcmp(hpk, cl.host_pk, 32) == 0, "exec: host key is the configured seed's");
    CHECK(tc_auth(&cl) == 1 && srv.authed, "exec: publickey auth succeeds");
    CHECK(tc_open(&cl) == 0, "exec: session channel opens");
    tc_exec_req(&cl, "meminfo");
    tc_collect(&cl);
    CHECK(cl.data_len == 19 && memcmp(cl.data, "  Memory: 8192 MB\r\n", 19) == 0, "exec: output returned");
    CHECK(cl.exit_status == 0 && cl.got_close, "exec: exit-status 0, then CLOSE");

    fresh();
    tc_connect(&cl);
    tc_open(&cl);
    tc_exec_req(&cl, "chat");
    tc_collect(&cl);
    CHECK(cl.exit_status == 126 && strstr((char *)cl.data, "blocked") != 0, "exec: interactive command refused, exit 126");
}

static void test_auth(void) {
    fresh();
    for (int i = 0; i < 32; i++) cl.user_seed[i] = cl.sign_seed[i] = (uint8_t)(0x77 + i);
    CHECK(tc_version(&cl) == 0 && tc_kex(&cl) == 0 && tc_auth(&cl) == 0 && !srv.authed, "auth: unknown key refused");

    fresh();
    for (int i = 0; i < 32; i++) cl.sign_seed[i] = (uint8_t)(0x11 + i);   /* authorized key, wrong signer */
    CHECK(tc_version(&cl) == 0 && tc_kex(&cl) == 0 && tc_auth(&cl) == 0 && !srv.authed,
          "auth: forged signature for an authorized key refused");

    fresh();
    for (int i = 0; i < 32; i++) cl.user_seed[i] = cl.sign_seed[i] = (uint8_t)(0x77 + i);
    tc_version(&cl);
    tc_kex(&cl);
    int r = 0, tries = 0;
    while (!closed() && tries < 20) { r = tc_auth(&cl); tries++; }
    CHECK(closed() && tries <= BA_SSH_MAX_AUTH + 1 && r != 1, "auth: too many tries disconnects");

    fresh();
    tc_version(&cl);
    tc_kex(&cl);
    uint8_t m[128], p[256];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_SERVICE_REQUEST);
    ba_wr_cstr(&w, "ssh-userauth");
    tc_send(&cl, m, w.len);
    tc_recv(&cl, p, sizeof(p));
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_USERAUTH_REQUEST);
    ba_wr_cstr(&w, "bootai");
    ba_wr_cstr(&w, "ssh-connection");
    ba_wr_cstr(&w, "password");
    ba_wr_u8(&w, 0);
    ba_wr_cstr(&w, "hunter2");
    tc_send(&cl, m, w.len);
    int n = tc_recv(&cl, p, sizeof(p));
    CHECK(n > 0 && p[0] == SSH_MSG_USERAUTH_FAILURE && !srv.authed, "auth: password method refused");
}

static void test_integrity(void) {
    fresh();
    tc_connect(&cl);
    cl.tamper_next = 1;
    CHECK(tc_open(&cl) != 0 && closed() && strstr(srv.close_reason, "MAC"), "integrity: flipped ciphertext bit (in the padding) fails the MAC");
    size_t out_before;
    const uint8_t *o;
    out_before = ba_ssh_out(&srv, &o);
    CHECK(out_before == 0 && ba_ssh_done(&srv), "integrity: nothing sent after the bad packet");

    fresh();
    tc_connect(&cl);
    CHECK(tc_open(&cl) == 0, "integrity: channel opens");
    uint8_t replay[BA_SSH_IN_CAP];
    size_t rl = cl.last_wire_len;
    memcpy(replay, cl.last_wire, rl);
    tc_feed_raw(&cl, replay, rl);
    CHECK(closed() && srv.close_reason && strstr(srv.close_reason, "replayed") && ba_ssh_done(&srv), "integrity: replayed packet drops the connection");

    fresh();
    tc_connect(&cl);
    uint8_t junk[64];
    for (int i = 0; i < 64; i++) junk[i] = (uint8_t)(0x55 ^ i);
    tc_feed_raw(&cl, junk, sizeof(junk));
    CHECK(closed(), "integrity: random bytes in place of a packet drop the connection");
}

static void test_kex_rules(void) {
    fresh();
    cl.kex_list = "curve25519-sha256,ext-info-c";
    tc_version(&cl);
    CHECK(tc_kex(&cl) != 0 && closed() && strstr(srv.close_reason, "strict"), "kex: client without strict KEX refused");

    fresh();
    cl.cipher_list = "aes256-gcm@openssh.com,aes128-ctr";
    tc_version(&cl);
    CHECK(tc_kex(&cl) != 0 && closed() && strstr(srv.close_reason, "cipher"), "kex: no chacha20-poly1305 refused");

    fresh();
    cl.kex_list = "ecdh-sha2-nistp256,kex-strict-c-v00@openssh.com";
    tc_version(&cl);
    CHECK(tc_kex(&cl) != 0 && closed() && strstr(srv.close_reason, "no common kex"),
          "kex: neither mlkem768x25519-sha256 nor curve25519-sha256 refused");

    fresh();
    tc_version(&cl);
    uint8_t ign[8] = { SSH_MSG_IGNORE, 0, 0, 0, 0 };
    tc_send(&cl, ign, 5);                       /* Terrapin-style: a message before KEXINIT */
    CHECK(closed() && strstr(srv.close_reason, "strict"), "kex: IGNORE before KEXINIT refused (strict KEX)");
}

/* One session with the given client kex list; 0 if it ends authenticated with exec output. */
static int pq_session(const char *kex_list) {
    fresh();
    if (kex_list) cl.kex_list = kex_list;
    if (tc_connect(&cl) != 0 || tc_open(&cl) != 0) return -1;
    tc_exec_req(&cl, "meminfo");
    tc_collect(&cl);
    return cl.exit_status == 0 && cl.data_len == 19 ? 0 : -1;
}

static void test_pq_kex(void) {
    fresh();
    tc_version(&cl);
    uint8_t p[4096];
    int n = tc_recv(&cl, p, sizeof(p));
    const char *want = "mlkem768x25519-sha256,curve25519-sha256,kex-strict-s-v00@openssh.com";
    CHECK(n > 21 && ba_be32(p + 17) == strlen(want) && memcmp(p + 21, want, strlen(want)) == 0,
          "pq: server offers mlkem768x25519-sha256 first, curve25519-sha256 as fallback");

    CHECK(pq_session(0) == 0 && cl.kex_pq == 1 && srv.kex == BA_SSH_KEX_MLKEM768X25519,
          "pq: an OpenSSH-order client gets mlkem768x25519-sha256, auth + exec work");
    CHECK(pq_session("mlkem768x25519-sha256,kex-strict-c-v00@openssh.com") == 0 && srv.kex == BA_SSH_KEX_MLKEM768X25519,
          "pq: a hybrid-only client works");
    CHECK(pq_session("curve25519-sha256,ext-info-c,kex-strict-c-v00@openssh.com") == 0 && cl.kex_pq == 0 &&
          srv.kex == BA_SSH_KEX_CURVE25519, "pq: an older client (curve25519-sha256 only) still works");
    CHECK(pq_session("sntrup761x25519-sha512,curve25519-sha256,mlkem768x25519-sha256,kex-strict-c-v00@openssh.com") == 0 &&
          srv.kex == BA_SSH_KEX_CURVE25519, "pq: the client's order decides (curve25519 listed first wins)");

    fresh();
    cl.bad_mlkem_key = 1;
    tc_version(&cl);
    CHECK(tc_kex(&cl) != 0 && closed() && strstr(srv.close_reason, "ML-KEM key"),
          "pq: an encapsulation key failing the FIPS 203 modulus check is refused");

    fresh();
    cl.hybrid_init_len = 32;
    tc_version(&cl);
    CHECK(tc_kex(&cl) != 0 && closed() && strstr(srv.close_reason, "KEX_HYBRID_INIT"),
          "pq: a curve25519-sized init under the hybrid is refused");
    fresh();
    cl.hybrid_init_len = MLKEM768_PUBLICKEYBYTES + 31;
    tc_version(&cl);
    CHECK(tc_kex(&cl) != 0 && closed() && strstr(srv.close_reason, "KEX_HYBRID_INIT"),
          "pq: a hybrid init one byte short is refused");

    fresh();
    cl.tamper_reply = 1;
    tc_version(&cl);
    CHECK(tc_kex(&cl) == -2, "pq: a flipped ciphertext bit in the server's reply fails the host signature");

    fresh();
    cl.qc_flip = 100 | (0x40u << 16);           /* the client's key, changed after it was made */
    CHECK(tc_connect(&cl) != 0 && !srv.authed, "pq: a changed encapsulation key gives no shared keys, no session");
}

static void test_order(void) {
    fresh();
    tc_version(&cl);
    tc_kex(&cl);
    uint8_t m[64];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_OPEN);
    ba_wr_cstr(&w, "session");
    ba_wr_u32(&w, 1);
    ba_wr_u32(&w, 1000);
    ba_wr_u32(&w, 1000);
    tc_send(&cl, m, w.len);
    CHECK(closed() && !srv.authed, "order: channel before auth refused");

    fresh();
    tc_version(&cl);
    tc_kex(&cl);
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_SERVICE_REQUEST);
    ba_wr_cstr(&w, "ssh-connection");
    tc_send(&cl, m, w.len);
    CHECK(closed(), "order: service other than ssh-userauth refused");

    fresh();
    tc_connect(&cl);
    tc_open(&cl);
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_OPEN);
    ba_wr_cstr(&w, "direct-tcpip");
    ba_wr_u32(&w, 2);
    ba_wr_u32(&w, 1000);
    ba_wr_u32(&w, 1000);
    tc_send(&cl, m, w.len);
    uint8_t p[256];
    int n = tc_recv(&cl, p, sizeof(p));
    CHECK(n > 0 && p[0] == SSH_MSG_CHANNEL_OPEN_FAILURE && !closed(), "order: port forwarding refused, session stays");
}

static void test_framing(void) {
    fresh();
    tc_version(&cl);
    uint8_t p[4096];
    tc_recv(&cl, p, sizeof(p));                 /* server KEXINIT */
    /* a valid client KEXINIT, fed in two halves */
    uint8_t ic[512];
    ba_wr w;
    ba_wr_init(&w, ic, sizeof(ic));
    ba_wr_u8(&w, SSH_MSG_KEXINIT);
    for (int i = 0; i < 16; i++) ba_wr_u8(&w, 0);
    ba_wr_cstr(&w, "curve25519-sha256,kex-strict-c-v00@openssh.com");
    ba_wr_cstr(&w, "ssh-ed25519");
    ba_wr_cstr(&w, "chacha20-poly1305@openssh.com");
    ba_wr_cstr(&w, "chacha20-poly1305@openssh.com");
    ba_wr_cstr(&w, "");
    ba_wr_cstr(&w, "");
    ba_wr_cstr(&w, "none");
    ba_wr_cstr(&w, "none");
    ba_wr_cstr(&w, "");
    ba_wr_cstr(&w, "");
    ba_wr_u8(&w, 0);
    ba_wr_u32(&w, 0);
    uint8_t wire[600];
    size_t body = 5 + w.len, pad = 8 - body % 8;
    if (pad < 4) pad += 8;
    size_t plen = 1 + w.len + pad;
    ba_put_be32(wire, (uint32_t)plen);
    wire[4] = (uint8_t)pad;
    memcpy(wire + 5, ic, w.len);
    memset(wire + 5 + w.len, 0, pad);
    size_t total = 4 + plen;
    tc_feed_raw(&cl, wire, total / 2);
    CHECK(!closed() && srv.state == BA_SSH_KEXINIT, "framing: half a packet waits");
    tc_feed_raw(&cl, wire + total / 2, total - total / 2);
    CHECK(!closed() && srv.state == BA_SSH_KEX_ECDH, "framing: the rest completes it");

    fresh();
    tc_version(&cl);
    uint8_t huge[8] = { 0x7f, 0xff, 0xff, 0xfc, 4, 0, 0, 0 };
    tc_feed_raw(&cl, huge, sizeof(huge));
    CHECK(closed(), "framing: a 2 GB packet length is refused");

    fresh();
    tc_feed_raw(&cl, "HTTP/1.1 GET /\r\n", 16);
    CHECK(closed(), "framing: a non-SSH client is dropped");
}

static void test_window(void) {
    fresh();
    cl.window = 1000;
    tc_connect(&cl);
    tc_open(&cl);
    tc_exec_req(&cl, "big 5000");
    tc_collect(&cl);
    CHECK(cl.data_len == 1000 && !cl.got_close, "window: only 1000 bytes sent into a 1000-byte window");
    uint8_t m[16];
    m[0] = SSH_MSG_CHANNEL_WINDOW_ADJUST;
    ba_put_be32(m + 1, 0);
    ba_put_be32(m + 5, 100000);
    tc_send(&cl, m, 9);
    tc_collect(&cl);
    int all_ok = cl.data_len == 5000;
    for (size_t i = 0; i < cl.data_len && all_ok; i++) all_ok = cl.data[i] == 'A' + i % 26;
    CHECK(all_ok && cl.got_close && cl.exit_status == 0, "window: the rest follows WINDOW_ADJUST, intact");

    fresh();
    tc_connect(&cl);
    tc_open(&cl);
    tc_exec_req(&cl, "big 200000");
    tc_collect(&cl);
    CHECK(cl.data_len == 200000 && cl.exit_status == 0, "window: 200000 bytes in 16 KB packets");
}

static void test_entropy(void) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.random = no_random;
    cfg.exec = test_exec;
    int r = ba_ssh_init(&srv, &cfg);
    CHECK(r == -1 && ba_ssh_done(&srv), "entropy: no random source, no session");
}

static void test_keys(void) {
    uint8_t pk[32], blob[64], keys[4][32];
    for (int i = 0; i < 32; i++) pk[i] = (uint8_t)(i * 7);
    ba_wr w;
    ba_wr_init(&w, blob, sizeof(blob));
    ba_wr_cstr(&w, "ssh-ed25519");
    ba_wr_str(&w, pk, 32);
    char b64[96], text[512];
    ba_b64_encode(blob, w.len, b64, sizeof(b64), 1);
    snprintf(text, sizeof(text), "# comment\n\nssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQ== rsa@host\r\n"
             "ssh-ed25519 %s david@mac\r\n", b64);
    int n = ba_ssh_parse_authorized_keys(text, strlen(text), keys, 4);
    CHECK(n == 1 && memcmp(keys[0], pk, 32) == 0, "keys: ed25519 line parsed, rsa / comments / blank / CRLF skipped");
    snprintf(text, sizeof(text), "from=\"10.0.0.1\" ssh-ed25519 %s x\n", b64);
    CHECK(ba_ssh_parse_authorized_keys(text, strlen(text), keys, 4) == -1, "keys: an options field is refused");
    b64[20] = 0;
    snprintf(text, sizeof(text), "ssh-ed25519 %s x\n", b64);
    CHECK(ba_ssh_parse_authorized_keys(text, strlen(text), keys, 4) == -1, "keys: a cut-short key is refused");

    const uint8_t net[4] = { 10, 10, 0, 13 }, m24[4] = { 255, 255, 255, 0 }, m0[4] = { 0, 0, 0, 0 };
    const uint8_t g5[4] = { 10, 10, 0, 1 }, other[4] = { 10, 10, 1, 5 }, pub[4] = { 8, 8, 8, 8 };
    const uint8_t home[4] = { 192, 168, 1, 20 }, c172[4] = { 172, 20, 3, 4 }, c172no[4] = { 172, 32, 0, 1 };
    CHECK(ba_ssh_source_ok(g5, net, m24), "source: same /24 allowed");
    CHECK(!ba_ssh_source_ok(other, net, m24), "source: other subnet refused");
    CHECK(!ba_ssh_source_ok(pub, net, m24) && !ba_ssh_source_ok(pub, net, m0), "source: public address refused");
    CHECK(ba_ssh_source_ok(home, net, m0) && ba_ssh_source_ok(c172, net, m0) && !ba_ssh_source_ok(c172no, net, m0),
          "source: RFC 1918 ranges exactly (no mask)");
}

static void test_fuzz(void) {
    int crashes_would_abort = 0;
    for (int it = 0; it < 3000; it++) {            /* garbage after the identification */
        fresh();
        tc_version(&cl);
        uint8_t g[512];
        size_t n = xs() % sizeof(g);
        for (size_t i = 0; i < n; i++) g[i] = (uint8_t)xs();
        if (it % 3 == 0 && n >= 4) { g[0] = 0; g[1] = 0; g[2] = (uint8_t)(xs() % 2); g[3] = (uint8_t)(xs() & 0xfc); }
        tc_feed_raw(&cl, g, n);
    }
    for (int it = 0; it < 2000; it++) {            /* mutated client KEXINIT / ECDH */
        fresh();
        tc_version(&cl);
        uint8_t p[4096];
        tc_recv(&cl, p, sizeof(p));
        uint8_t ic[300];
        size_t n = 20 + xs() % 250;
        ic[0] = (uint8_t)(it % 2 ? SSH_MSG_KEXINIT : xs());
        for (size_t i = 1; i < n; i++) ic[i] = (uint8_t)xs();
        if (it % 4 == 0) for (size_t i = 17; i + 4 <= n; i += 4) ba_put_be32(ic + i, (uint32_t)(xs() % 64));
        tc_send(&cl, ic, n);
    }
    for (int it = 0; it < 300; it++) {             /* mutated hybrid inits: length, bytes, bad key */
        fresh();
        tc_version(&cl);
        if (it % 3 == 0) cl.hybrid_init_len = (size_t)(xs() % 1400);
        if (it % 3 == 1) cl.qc_flip = (uint32_t)xs() | 1;
        if (it % 5 == 0) cl.bad_mlkem_key = 1;
        if (it % 7 == 0) cl.tamper_reply = 1;
        tc_kex(&cl);
        tc_auth(&cl);
    }
    for (int it = 0; it < 2000; it++) {            /* random sealed packets after auth */
        fresh();
        tc_connect(&cl);
        if (it % 2) tc_open(&cl);
        for (int k = 0; k < 8 && !closed(); k++) {
            uint8_t m[600];
            size_t n = 1 + xs() % 500;
            m[0] = (uint8_t)(80 + xs() % 21);
            for (size_t i = 1; i < n; i++) m[i] = (uint8_t)xs();
            if (xs() % 2 && n >= 5) ba_put_be32(m + 1, 0);       /* our channel id */
            if (xs() % 2 && n >= 9) ba_put_be32(m + 5, (uint32_t)(xs() % 40));
            tc_send(&cl, m, n);
            tc_collect(&cl);
        }
    }
    CHECK(!crashes_would_abort, "fuzz: 7300 sessions of garbage, mutated kex, mutated hybrid inits and random packets, no crash");
}

int main(void) {
    test_exec_path();
    test_auth();
    test_integrity();
    test_kex_rules();
    test_pq_kex();
    test_order();
    test_framing();
    test_window();
    test_entropy();
    test_keys();
    test_fuzz();
    if (fails) {
        printf("%d FAILED\n", fails);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
