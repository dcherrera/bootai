/*
 * ssh_test_client.c — the in-process SSH client for the server core's tests.
 */

#include "test/host/ssh/ssh_test_client.h"
#include "ssh/ba_ssh_wire.h"
#include "efi/ba_sha256.h"
#include "efi/crypto/monocypher.h"
#include "efi/crypto/monocypher-ed25519.h"
#include "efi/crypto/ba_mlkem.h"

#include <string.h>

#define CLIENT_ID "SSH-2.0-BootAITestClient"

void tc_init(tc *c, ba_ssh *srv) {
    memset(c, 0, sizeof(*c));
    c->srv = srv;
    c->kex_list = "mlkem768x25519-sha256,curve25519-sha256,ext-info-c,kex-strict-c-v00@openssh.com";
    c->cipher_list = "chacha20-poly1305@openssh.com";
    for (int i = 0; i < 32; i++) c->user_seed[i] = c->sign_seed[i] = (uint8_t)(0x40 + i);
    c->window = 1 << 20;
}

void tc_pull(tc *c) {
    const uint8_t *p;
    size_t n;
    while ((n = ba_ssh_out(c->srv, &p)) > 0) {
        if (n > sizeof(c->s2c) - c->s2c_len) n = sizeof(c->s2c) - c->s2c_len;
        if (n == 0) break;
        memcpy(c->s2c + c->s2c_len, p, n);
        c->s2c_len += n;
        ba_ssh_sent(c->srv, n);
    }
}

void tc_feed_raw(tc *c, const void *d, size_t n) {
    const uint8_t *p = (const uint8_t *)d;
    int stuck = 0;
    while (n > 0 && stuck < 4) {
        size_t used = ba_ssh_feed(c->srv, p, n);
        p += used;
        n -= used;
        stuck = used ? 0 : stuck + 1;
        tc_pull(c);
    }
    tc_pull(c);
}

void tc_send(tc *c, const uint8_t *payload, size_t n) {
    uint8_t *q = c->last_wire;
    size_t body = c->keys_out ? 1 + n : 5 + n;
    size_t pad = 8 - body % 8;
    if (pad < 4) pad += 8;
    size_t plen = 1 + n + pad;
    ba_put_be32(q, (uint32_t)plen);
    q[4] = (uint8_t)pad;
    memcpy(q + 5, payload, n);
    memset(q + 5 + n, 0, pad);
    size_t total = 4 + plen;
    if (c->keys_out) {
        ba_cpssh_seal(&c->cp_out, c->seq_out, q, 4 + plen, q + 4 + plen);
        total += 16;
    }
    if (c->tamper_next) { q[4 + plen - 1] ^= 0x10; c->tamper_next = 0; }   /* last padding byte */
    c->seq_out++;
    c->last_wire_len = total;
    tc_feed_raw(c, q, total);
}

int tc_recv(tc *c, uint8_t *p, size_t cap) {
    if (c->s2c_len < 4) return 0;
    uint32_t l = c->keys_in ? ba_cpssh_length(&c->cp_in, c->seq_in, c->s2c) : ba_be32(c->s2c);
    if (l < 8 || l > BA_SSH_MAX_PACKET) return -1;
    size_t need = 4 + l + (c->keys_in ? 16 : 0);
    if (c->s2c_len < need) return 0;
    if (c->keys_in && ba_cpssh_open(&c->cp_in, c->seq_in, c->s2c, 4 + l, c->s2c + 4 + l) != 0) return -1;
    uint32_t pad = c->s2c[4];
    if (pad + 2 > l) return -1;
    size_t n = l - 1 - pad;
    if (n > cap) return -1;
    memcpy(p, c->s2c + 5, n);
    memmove(c->s2c, c->s2c + need, c->s2c_len - need);
    c->s2c_len -= need;
    c->seq_in++;
    return (int)n;
}

int tc_recv_type(tc *c, uint8_t type, uint8_t *p, size_t cap) {
    for (;;) {
        int n = tc_recv(c, p, cap);
        if (n <= 0) return -1;
        if (p[0] == type) return n;
    }
}

int tc_version(tc *c) {
    tc_feed_raw(c, CLIENT_ID "\r\n", strlen(CLIENT_ID) + 2);
    uint8_t *nl = memchr(c->s2c, '\n', c->s2c_len);
    if (!nl) return -1;
    size_t l = (size_t)(nl - c->s2c);
    memcpy(c->v_s, c->s2c, l);
    c->v_s[l > 0 && c->v_s[l - 1] == '\r' ? l - 1 : l] = 0;
    memmove(c->s2c, nl + 1, c->s2c_len - l - 1);
    c->s2c_len -= l + 1;
    return 0;
}

static void h_str(ba_sha256_ctx *h, const void *d, size_t n) {
    uint8_t b[4];
    ba_put_be32(b, (uint32_t)n);
    ba_sha256_update(h, b, 4);
    ba_sha256_update(h, d, n);
}

static void derive(const uint8_t *kmp, size_t kl, const uint8_t *h, const uint8_t *sid, char x, uint8_t out[64]) {
    ba_sha256_ctx s;
    ba_sha256_init(&s);
    ba_sha256_update(&s, kmp, kl);
    ba_sha256_update(&s, h, 32);
    ba_sha256_update(&s, &x, 1);
    ba_sha256_update(&s, sid, 32);
    ba_sha256_final(&s, out);
    ba_sha256_init(&s);
    ba_sha256_update(&s, kmp, kl);
    ba_sha256_update(&s, h, 32);
    ba_sha256_update(&s, out, 32);
    ba_sha256_final(&s, out + 32);
}

int tc_kex(tc *c) {
    uint8_t p[4096];
    int n = tc_recv(c, p, sizeof(p));
    if (n <= 0 || p[0] != SSH_MSG_KEXINIT) return -1;
    memcpy(c->i_s, p, (size_t)n);
    c->i_s_len = (size_t)n;

    uint8_t ic[1024];
    ba_wr w;
    ba_wr_init(&w, ic, sizeof(ic));
    ba_wr_u8(&w, SSH_MSG_KEXINIT);
    for (int i = 0; i < 16; i++) ba_wr_u8(&w, (uint8_t)i);
    ba_wr_cstr(&w, c->kex_list);
    ba_wr_cstr(&w, "ssh-ed25519");
    ba_wr_cstr(&w, c->cipher_list);
    ba_wr_cstr(&w, c->cipher_list);
    ba_wr_cstr(&w, "hmac-sha2-256");
    ba_wr_cstr(&w, "hmac-sha2-256");
    ba_wr_cstr(&w, "none");
    ba_wr_cstr(&w, "none");
    ba_wr_cstr(&w, "");
    ba_wr_cstr(&w, "");
    ba_wr_u8(&w, 0);
    ba_wr_u32(&w, 0);
    size_t ic_len = w.len;
    tc_send(c, ic, ic_len);

    /* The first of our kex algorithms that the server lists (RFC 4253 §7.1). */
    ba_rd sr0;
    uint32_t skn;
    ba_rd_init(&sr0, c->i_s + 17, c->i_s_len - 17);
    const uint8_t *skex = ba_rd_str(&sr0, &skn);
    c->kex_pq = -1;
    size_t pos = 0, nl;
    const uint8_t *nm;
    while (c->kex_pq < 0 && skex && ba_namelist_next((const uint8_t *)c->kex_list, strlen(c->kex_list), &pos, &nm, &nl)) {
        char one[64];
        if (nl >= sizeof(one)) continue;
        memcpy(one, nm, nl);
        one[nl] = 0;
        if (!ba_namelist_has(skex, skn, one)) continue;
        if (strcmp(one, "mlkem768x25519-sha256") == 0) c->kex_pq = 1;
        else if (strcmp(one, "curve25519-sha256") == 0) c->kex_pq = 0;
    }
    if (c->kex_pq < 0) c->kex_pq = 0;           /* none in common: the server refuses anyway */

    /* Q_C = [ML-KEM-768 encapsulation key ||] X25519 key */
    static uint8_t qc[MLKEM768_PUBLICKEYBYTES + 32], dk[MLKEM768_SECRETKEYBYTES];
    size_t qcl = c->kex_pq ? MLKEM768_PUBLICKEYBYTES + 32 : 32;
    uint8_t eph[32];
    for (int i = 0; i < 32; i++) eph[i] = (uint8_t)(0x99 ^ i);
    if (c->kex_pq) {
        uint8_t coins[64];
        for (int i = 0; i < 64; i++) coins[i] = (uint8_t)(0x5a + 3 * i);
        if (ba_mlkem_keypair_derand(qc, dk, coins) != 0) return -1;
        if (c->bad_mlkem_key) { qc[0] = 0xff; qc[1] |= 0x0f; }   /* coefficient 4095 >= q = 3329 */
    }
    crypto_x25519_public_key(qc + qcl - 32, eph);
    if (c->qc_flip) qc[c->qc_flip % qcl] ^= (uint8_t)((c->qc_flip >> 16) | 1);
    static uint8_t m[MLKEM768_PUBLICKEYBYTES + 64];
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_KEX_ECDH_INIT);
    ba_wr_str(&w, qc, c->hybrid_init_len ? c->hybrid_init_len : qcl);
    tc_send(c, m, w.len);

    n = tc_recv(c, p, sizeof(p));
    if (n <= 0 || p[0] != SSH_MSG_KEX_ECDH_REPLY) return -1;
    ba_rd r;
    uint32_t ksn, qsn, sgn;
    ba_rd_init(&r, p, (size_t)n);
    ba_rd_u8(&r);
    const uint8_t *ks = ba_rd_str(&r, &ksn);
    const uint8_t *qs = ba_rd_str(&r, &qsn);
    const uint8_t *sg = ba_rd_str(&r, &sgn);
    size_t qsl = c->kex_pq ? MLKEM768_CIPHERTEXTBYTES + 32 : 32;
    if (!ba_rd_done(&r) || qsn != qsl) return -1;
    if (c->tamper_reply) ((uint8_t *)qs)[5] ^= 0x01;   /* a MITM flips a ciphertext bit */
    ba_rd kr;
    uint32_t an, pn;
    ba_rd_init(&kr, ks, ksn);
    ba_rd_str(&kr, &an);
    const uint8_t *hpk = ba_rd_str(&kr, &pn);
    if (!ba_rd_done(&kr) || pn != 32) return -1;
    memcpy(c->host_pk, hpk, 32);

    uint8_t k[32], kmp[40], h[32];
    crypto_x25519(k, eph, qs + qsl - 32);
    ba_wr_init(&w, kmp, sizeof(kmp));
    if (c->kex_pq) {
        uint8_t kpq[32], kh[32];
        if (ba_mlkem_dec(kpq, qs, dk) != 0) return -1;
        ba_sha256_ctx kc;
        ba_sha256_init(&kc);
        ba_sha256_update(&kc, kpq, 32);
        ba_sha256_update(&kc, k, 32);
        ba_sha256_final(&kc, kh);
        ba_wr_str(&w, kh, 32);
    } else {
        ba_wr_mpint(&w, k, 32);
    }
    size_t kl = w.len;
    ba_sha256_ctx hs;
    ba_sha256_init(&hs);
    h_str(&hs, CLIENT_ID, strlen(CLIENT_ID));
    h_str(&hs, c->v_s, strlen(c->v_s));
    h_str(&hs, ic, ic_len);
    h_str(&hs, c->i_s, c->i_s_len);
    h_str(&hs, ks, ksn);
    h_str(&hs, qc, qcl);
    h_str(&hs, qs, qsl);
    ba_sha256_update(&hs, kmp, kl);
    ba_sha256_final(&hs, h);

    ba_rd sr;
    uint32_t sa, sl;
    ba_rd_init(&sr, sg, sgn);
    ba_rd_str(&sr, &sa);
    const uint8_t *sig = ba_rd_str(&sr, &sl);
    if (!ba_rd_done(&sr) || sl != 64 || crypto_ed25519_check(sig, c->host_pk, h, 32) != 0) return -2;
    memcpy(c->sid, h, 32);

    uint8_t kc[64], kd[64];
    derive(kmp, kl, h, c->sid, 'C', kc);
    derive(kmp, kl, h, c->sid, 'D', kd);
    ba_cpssh_init(&c->cp_out, kc);
    ba_cpssh_init(&c->cp_in, kd);

    n = tc_recv(c, p, sizeof(p));
    if (n != 1 || p[0] != SSH_MSG_NEWKEYS) return -1;
    c->keys_in = 1;
    c->seq_in = 0;
    uint8_t nk = SSH_MSG_NEWKEYS;
    tc_send(c, &nk, 1);
    c->keys_out = 1;
    c->seq_out = 0;
    return 0;
}

int tc_auth(tc *c) {
    uint8_t p[1024], m[512];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_SERVICE_REQUEST);
    ba_wr_cstr(&w, "ssh-userauth");
    tc_send(c, m, w.len);
    if (tc_recv(c, p, sizeof(p)) <= 0 || p[0] != SSH_MSG_SERVICE_ACCEPT) return -1;

    uint8_t sk[64], pk[32], ssk[64], spk[32], seed[32];
    memcpy(seed, c->user_seed, 32);
    crypto_ed25519_key_pair(sk, pk, seed);
    memcpy(seed, c->sign_seed, 32);
    crypto_ed25519_key_pair(ssk, spk, seed);

    uint8_t blob[64];
    ba_wr bw;
    ba_wr_init(&bw, blob, sizeof(blob));
    ba_wr_cstr(&bw, "ssh-ed25519");
    ba_wr_str(&bw, pk, 32);

    uint8_t sd[512];
    ba_wr_init(&w, sd, sizeof(sd));
    ba_wr_str(&w, c->sid, 32);
    ba_wr_u8(&w, SSH_MSG_USERAUTH_REQUEST);
    ba_wr_cstr(&w, "bootai");
    ba_wr_cstr(&w, "ssh-connection");
    ba_wr_cstr(&w, "publickey");
    ba_wr_u8(&w, 1);
    ba_wr_cstr(&w, "ssh-ed25519");
    ba_wr_str(&w, blob, bw.len);
    uint8_t sig[64], sigblob[96];
    crypto_ed25519_sign(sig, ssk, sd, w.len);
    ba_wr sw;
    ba_wr_init(&sw, sigblob, sizeof(sigblob));
    ba_wr_cstr(&sw, "ssh-ed25519");
    ba_wr_str(&sw, sig, 64);

    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_USERAUTH_REQUEST);
    ba_wr_cstr(&w, "bootai");
    ba_wr_cstr(&w, "ssh-connection");
    ba_wr_cstr(&w, "publickey");
    ba_wr_u8(&w, 1);
    ba_wr_cstr(&w, "ssh-ed25519");
    ba_wr_str(&w, blob, bw.len);
    ba_wr_str(&w, sigblob, sw.len);
    tc_send(c, m, w.len);
    int n = tc_recv(c, p, sizeof(p));
    if (n <= 0) return -1;
    if (p[0] == SSH_MSG_USERAUTH_SUCCESS) return 1;
    if (p[0] == SSH_MSG_USERAUTH_FAILURE) return 0;
    return -1;
}

int tc_connect(tc *c) {
    if (tc_version(c) != 0 || tc_kex(c) != 0) return -1;
    return tc_auth(c) == 1 ? 0 : -1;
}

int tc_open(tc *c) {
    uint8_t m[64], p[256];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_OPEN);
    ba_wr_cstr(&w, "session");
    ba_wr_u32(&w, 7);
    ba_wr_u32(&w, c->window);
    ba_wr_u32(&w, 32768);
    tc_send(c, m, w.len);
    int n = tc_recv(c, p, sizeof(p));
    return n > 0 && p[0] == SSH_MSG_CHANNEL_OPEN_CONFIRMATION ? 0 : -1;
}

void tc_exec_req(tc *c, const char *cmd) {
    uint8_t m[700];
    ba_wr w;
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_REQUEST);
    ba_wr_u32(&w, 0);
    ba_wr_cstr(&w, "exec");
    ba_wr_u8(&w, 1);
    ba_wr_cstr(&w, cmd);
    tc_send(c, m, w.len);
}

void tc_collect(tc *c) {
    static uint8_t p[BA_SSH_MAX_PACKET];
    c->exit_status = -1;
    for (;;) {
        int n = tc_recv(c, p, sizeof(p));
        if (n <= 0) return;
        ba_rd r;
        ba_rd_init(&r, p, (size_t)n);
        uint8_t t = ba_rd_u8(&r);
        ba_rd_u32(&r);
        if (t == SSH_MSG_CHANNEL_DATA) {
            uint32_t dn;
            const uint8_t *d = ba_rd_str(&r, &dn);
            if (dn <= sizeof(c->data) - c->data_len) {
                memcpy(c->data + c->data_len, d, dn);
                c->data_len += dn;
            }
        } else if (t == SSH_MSG_CHANNEL_REQUEST) {
            uint32_t tn;
            const uint8_t *type = ba_rd_str(&r, &tn);
            ba_rd_u8(&r);
            if (ba_str_is(type, tn, "exit-status")) c->exit_status = (int)ba_rd_u32(&r);
        } else if (t == SSH_MSG_CHANNEL_CLOSE) {
            c->got_close = 1;
        }
    }
}
