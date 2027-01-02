/*
 * ba_ssh_transport.c — SSH transport (RFC 4253): identification, binary packets,
 * mlkem768x25519-sha256 or curve25519-sha256 key exchange with strict KEX, NEWKEYS and key derivation.
 */

#include "ssh/ba_ssh.h"
#include "ssh/ba_ssh_wire.h"
#include "efi/ba_sha256.h"
#include "efi/crypto/monocypher.h"
#include "efi/crypto/monocypher-ed25519.h"
#include "efi/crypto/ba_mlkem.h"

#define SERVER_ID "SSH-2.0-BootAI_SSH_1"

#define KEX_MLKEM   "mlkem768x25519-sha256"   /* ML-KEM-768 + X25519, SHA-256 (OpenSSH 9.9+ default) */
#define KEX_C25519  "curve25519-sha256"       /* RFC 8731, for clients without the hybrid */
#define MLKEM_PK    MLKEM768_PUBLICKEYBYTES   /* 1184 */
#define MLKEM_CT    MLKEM768_CIPHERTEXTBYTES  /* 1088 */
#define KEX_STRICT_S "kex-strict-s-v00@openssh.com"
#define KEX_STRICT_C "kex-strict-c-v00@openssh.com"
#define HOSTKEY_ALG "ssh-ed25519"
#define CIPHER_ALG  "chacha20-poly1305@openssh.com"

static void mem_move(uint8_t *dst, const uint8_t *src, size_t n) {
    if (dst < src) for (size_t i = 0; i < n; i++) dst[i] = src[i];
    else for (size_t i = n; i > 0; i--) dst[i - 1] = src[i - 1];
}

static size_t c_len(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

void ba_ssh_log(ba_ssh *s, const char *a, const char *b) {
    if (!s->cfg || !s->cfg->log) return;
    char line[200];
    size_t n = 0;
    for (const char *p = a; p && *p && n < sizeof(line) - 1; p++) line[n++] = *p;
    for (const char *p = b; p && *p && n < sizeof(line) - 1; p++)
        line[n++] = (*p >= 0x20 && *p < 0x7f) ? *p : '?';
    line[n] = 0;
    s->cfg->log(s->cfg->ctx, line);
}

/* ---- output ---- */

size_t ba_ssh_out_free(const ba_ssh *s) { return BA_SSH_OUT_CAP - (s->out_len - s->out_head); }

static int out_reserve(ba_ssh *s, size_t n) {
    if (ba_ssh_out_free(s) < n) return -1;
    if (BA_SSH_OUT_CAP - s->out_len < n) {
        mem_move(s->out, s->out + s->out_head, s->out_len - s->out_head);
        s->out_len -= s->out_head;
        s->out_head = 0;
    }
    return 0;
}

static void out_raw(ba_ssh *s, const void *d, size_t n) {
    if (out_reserve(s, n) != 0) return;
    const uint8_t *p = (const uint8_t *)d;
    for (size_t i = 0; i < n; i++) s->out[s->out_len + i] = p[i];
    s->out_len += n;
}

int ba_ssh_send_packet(ba_ssh *s, const uint8_t *p, size_t n) {
    if (s->state == BA_SSH_CLOSED && !s->want_close) return -1;
    size_t body = s->keys_out ? 1 + n : 4 + 1 + n;
    size_t pad = 8 - (body % 8);
    if (pad < 4) pad += 8;
    size_t plen = 1 + n + pad;
    size_t total = 4 + plen + (s->keys_out ? BA_CPSSH_TAG_LEN : 0);
    if (plen > BA_SSH_MAX_PACKET || out_reserve(s, total) != 0) return -1;

    uint8_t *q = s->out + s->out_len;
    ba_put_be32(q, (uint32_t)plen);
    q[4] = (uint8_t)pad;
    for (size_t i = 0; i < n; i++) q[5 + i] = p[i];
    for (size_t i = 0; i < pad; i++) q[5 + n + i] = 0;
    if (s->keys_out) ba_cpssh_seal(&s->cp_out, s->seq_out, q, 4 + plen, q + 4 + plen);
    s->seq_out++;
    s->out_len += total;
    return 0;
}

void ba_ssh_disconnect(ba_ssh *s, uint32_t reason, const char *why) {
    if (s->state == BA_SSH_CLOSED) return;
    uint8_t b[256];
    ba_wr w;
    ba_wr_init(&w, b, sizeof(b));
    ba_wr_u8(&w, SSH_MSG_DISCONNECT);
    ba_wr_u32(&w, reason);
    ba_wr_cstr(&w, why);
    ba_wr_cstr(&w, "");
    s->want_close = 1;
    if (s->state != BA_SSH_VERSION && !w.bad) ba_ssh_send_packet(s, b, w.len);
    s->state = BA_SSH_CLOSED;
    s->close_reason = why;
    ba_ssh_log(s, "ssh: disconnect: ", why);
}

void ba_ssh_drop(ba_ssh *s, const char *why) {
    if (s->state == BA_SSH_CLOSED) return;
    s->state = BA_SSH_CLOSED;
    s->close_reason = why;
    s->out_head = s->out_len = 0;
    ba_ssh_log(s, "ssh: dropped: ", why);
}

size_t ba_ssh_out(ba_ssh *s, const uint8_t **p) {
    *p = s->out + s->out_head;
    return s->out_len - s->out_head;
}

void ba_ssh_sent(ba_ssh *s, size_t n) {
    size_t pending = s->out_len - s->out_head;
    if (n > pending) n = pending;
    s->out_head += n;
    if (s->out_head == s->out_len) s->out_head = s->out_len = 0;
    if (s->state == BA_SSH_CONNECTED) ba_ssh_channel_pump(s);
}

int ba_ssh_done(const ba_ssh *s) { return s->state == BA_SSH_CLOSED && s->out_len == s->out_head; }

void ba_ssh_wipe(ba_ssh *s) { crypto_wipe(s, sizeof(*s)); }

/* ---- key exchange ---- */

static int build_kexinit(ba_ssh *s) {
    ba_wr w;
    uint8_t cookie[16];
    if (s->cfg->random(s->cfg->ctx, cookie, sizeof(cookie)) != 0) return -1;
    ba_wr_init(&w, s->i_s, sizeof(s->i_s));
    ba_wr_u8(&w, SSH_MSG_KEXINIT);
    ba_wr_raw(&w, cookie, 16);
    ba_wr_cstr(&w, KEX_MLKEM "," KEX_C25519 "," KEX_STRICT_S);
    ba_wr_cstr(&w, HOSTKEY_ALG);
    ba_wr_cstr(&w, CIPHER_ALG);
    ba_wr_cstr(&w, CIPHER_ALG);
    ba_wr_cstr(&w, "");              /* MACs: none, the cipher is an AEAD */
    ba_wr_cstr(&w, "");
    ba_wr_cstr(&w, "none");
    ba_wr_cstr(&w, "none");
    ba_wr_cstr(&w, "");
    ba_wr_cstr(&w, "");
    ba_wr_u8(&w, 0);                 /* first_kex_packet_follows */
    ba_wr_u32(&w, 0);
    if (w.bad) return -1;
    s->i_s_len = w.len;
    return ba_ssh_send_packet(s, s->i_s, s->i_s_len);
}

static void on_kexinit(ba_ssh *s, const uint8_t *p, size_t n, uint32_t seq) {
    if (seq != 0) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "strict KEX: KEXINIT not first"); return; }
    if (n > sizeof(s->i_c)) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "KEXINIT too large"); return; }
    ba_rd r;
    ba_rd_init(&r, p, n);
    ba_rd_u8(&r);
    for (int i = 0; i < 16; i++) ba_rd_u8(&r);
    const uint8_t *l[10];
    uint32_t ln[10];
    for (int i = 0; i < 10; i++) l[i] = ba_rd_str(&r, &ln[i]);
    uint8_t follows = ba_rd_u8(&r);
    ba_rd_u32(&r);
    if (!ba_rd_done(&r)) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad KEXINIT"); return; }

    /* RFC 4253 §7.1: the first algorithm on the client's list that the server also supports. */
    int kex = 0;
    size_t pos = 0, nl;
    const uint8_t *nm;
    while (!kex && ba_namelist_next(l[0], ln[0], &pos, &nm, &nl)) {
        if (ba_str_is(nm, nl, KEX_MLKEM)) kex = BA_SSH_KEX_MLKEM768X25519;
        else if (ba_str_is(nm, nl, KEX_C25519)) kex = BA_SSH_KEX_CURVE25519;
    }

    const char *fail = 0;
    if (!kex) fail = "no common kex (mlkem768x25519-sha256, curve25519-sha256)";
    else if (!ba_namelist_has(l[0], ln[0], KEX_STRICT_C)) fail = "client lacks strict KEX (kex-strict-c-v00)";
    else if (!ba_namelist_has(l[1], ln[1], HOSTKEY_ALG)) fail = "no common host key (ssh-ed25519)";
    else if (!ba_namelist_has(l[2], ln[2], CIPHER_ALG) || !ba_namelist_has(l[3], ln[3], CIPHER_ALG))
        fail = "no common cipher (chacha20-poly1305@openssh.com)";
    else if (!ba_namelist_has(l[6], ln[6], "none") || !ba_namelist_has(l[7], ln[7], "none"))
        fail = "no common compression (none)";
    else if (follows) fail = "guessed kex packets not supported";
    if (fail) { ba_ssh_disconnect(s, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, fail); return; }

    for (size_t i = 0; i < n; i++) s->i_c[i] = p[i];
    s->i_c_len = n;
    s->kex = kex;
    s->state = BA_SSH_KEX_ECDH;
}

static void h_str(ba_sha256_ctx *h, const void *d, size_t n) {
    uint8_t b[4];
    ba_put_be32(b, (uint32_t)n);
    ba_sha256_update(h, b, 4);
    ba_sha256_update(h, d, n);
}

static void derive(const uint8_t *kmp, size_t kmp_len, const uint8_t hash[32],
                   const uint8_t sid[32], char letter, uint8_t out[64]) {
    ba_sha256_ctx h;
    ba_sha256_init(&h);
    ba_sha256_update(&h, kmp, kmp_len);
    ba_sha256_update(&h, hash, 32);
    ba_sha256_update(&h, &letter, 1);
    ba_sha256_update(&h, sid, 32);
    ba_sha256_final(&h, out);
    ba_sha256_init(&h);
    ba_sha256_update(&h, kmp, kmp_len);
    ba_sha256_update(&h, hash, 32);
    ba_sha256_update(&h, out, 32);
    ba_sha256_final(&h, out + 32);
    crypto_wipe(&h, sizeof(h));
}

/*
 * KEX_ECDH_INIT (curve25519-sha256) or KEX_HYBRID_INIT (mlkem768x25519-sha256), both message 30:
 *   curve25519:  Q_C = X25519 key (32);  Q_S = X25519 key;  K = mpint(X25519 secret)   (RFC 8731)
 *   mlkem768x25519 (draft-ietf-sshm-mlkem-hybrid-kex, OpenSSH kexmlkem768x25519.c):
 *                Q_C = ML-KEM-768 encapsulation key (1184) || X25519 key (32)
 *                Q_S = ML-KEM ciphertext (1088) || X25519 key (32)
 *                K   = string(SHA-256(ML-KEM secret || X25519 secret))
 * The exchange hash and key derivation then take K's encoding as is.
 */
static void on_ecdh_init(ba_ssh *s, const uint8_t *p, size_t n) {
    int pq = s->kex == BA_SSH_KEX_MLKEM768X25519;
    size_t qc_want = pq ? MLKEM_PK + 32 : 32;
    size_t qs_len = pq ? MLKEM_CT + 32 : 32;
    ba_rd r;
    uint32_t qn;
    ba_rd_init(&r, p, n);
    ba_rd_u8(&r);
    const uint8_t *q_c = ba_rd_str(&r, &qn);
    if (!ba_rd_done(&r) || qn != qc_want) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, pq ? "bad KEX_HYBRID_INIT" : "bad ECDH_INIT");
        return;
    }
    const uint8_t *x_c = q_c + (pq ? MLKEM_PK : 0);     /* the client's X25519 key */

    uint8_t eph[32], coins[32], k[32], k_pq[32], hash[32], sig[64];
    uint8_t q_s[MLKEM_CT + 32];
    if (s->cfg->random(s->cfg->ctx, eph, 32) != 0 || (pq && s->cfg->random(s->cfg->ctx, coins, 32) != 0)) {
        crypto_wipe(eph, sizeof(eph));
        ba_ssh_drop(s, "no entropy");
        return;
    }
    crypto_x25519_public_key(q_s + qs_len - 32, eph);
    crypto_x25519(k, eph, x_c);
    crypto_wipe(eph, sizeof(eph));
    static const uint8_t zero[32];
    if (crypto_verify32(k, zero) == 0) {
        crypto_wipe(coins, sizeof(coins));
        ba_ssh_disconnect(s, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, "bad client key");
        return;
    }
    if (pq) {
        /* Encapsulate to the client's key; mlkem-native refuses a key that fails the FIPS 203
         * §7.2 modulus check. */
        int rc = ba_mlkem_enc_derand(q_s, k_pq, q_c, coins);
        crypto_wipe(coins, sizeof(coins));
        if (rc != 0) {
            crypto_wipe(k, sizeof(k));
            crypto_wipe(k_pq, sizeof(k_pq));
            ba_ssh_disconnect(s, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, "bad client ML-KEM key");
            return;
        }
    }

    uint8_t ks[64];
    ba_wr w;
    ba_wr_init(&w, ks, sizeof(ks));
    ba_wr_cstr(&w, HOSTKEY_ALG);
    ba_wr_str(&w, s->host_pk, 32);
    size_t ks_len = w.len;

    uint8_t kmp[40];
    ba_wr_init(&w, kmp, sizeof(kmp));
    if (pq) {
        uint8_t kh[32];
        ba_sha256_ctx kc;
        ba_sha256_init(&kc);
        ba_sha256_update(&kc, k_pq, 32);
        ba_sha256_update(&kc, k, 32);
        ba_sha256_final(&kc, kh);
        ba_wr_str(&w, kh, 32);
        crypto_wipe(&kc, sizeof(kc));
        crypto_wipe(kh, sizeof(kh));
        crypto_wipe(k_pq, sizeof(k_pq));
    } else {
        ba_wr_mpint(&w, k, 32);
    }
    size_t kmp_len = w.len;
    crypto_wipe(k, sizeof(k));

    ba_sha256_ctx h;
    ba_sha256_init(&h);
    h_str(&h, s->v_c, s->v_c_len);
    h_str(&h, SERVER_ID, c_len(SERVER_ID));
    h_str(&h, s->i_c, s->i_c_len);
    h_str(&h, s->i_s, s->i_s_len);
    h_str(&h, ks, ks_len);
    h_str(&h, q_c, qn);
    h_str(&h, q_s, qs_len);
    ba_sha256_update(&h, kmp, kmp_len);
    ba_sha256_final(&h, hash);
    for (int i = 0; i < 32; i++) s->session_id[i] = hash[i];   /* first (only) kex */

    crypto_ed25519_sign(sig, s->host_sk, hash, 32);

    uint8_t reply[MLKEM_CT + 256], sigblob[96];
    ba_wr sw;
    ba_wr_init(&sw, sigblob, sizeof(sigblob));
    ba_wr_cstr(&sw, HOSTKEY_ALG);
    ba_wr_str(&sw, sig, 64);
    ba_wr_init(&w, reply, sizeof(reply));
    ba_wr_u8(&w, SSH_MSG_KEX_ECDH_REPLY);
    ba_wr_str(&w, ks, ks_len);
    ba_wr_str(&w, q_s, qs_len);
    ba_wr_str(&w, sigblob, sw.len);

    uint8_t key_out[64];
    derive(kmp, kmp_len, hash, s->session_id, 'C', s->next_in_key);
    derive(kmp, kmp_len, hash, s->session_id, 'D', key_out);
    ba_cpssh_init(&s->cp_next_out, key_out);
    crypto_wipe(key_out, sizeof(key_out));
    crypto_wipe(kmp, sizeof(kmp));

    static const uint8_t newkeys = SSH_MSG_NEWKEYS;
    if (w.bad || ba_ssh_send_packet(s, reply, w.len) != 0 || ba_ssh_send_packet(s, &newkeys, 1) != 0) {
        ba_ssh_drop(s, "output full during kex");
        return;
    }
    s->cp_out = s->cp_next_out;
    ba_cpssh_wipe(&s->cp_next_out);
    s->keys_out = 1;
    s->seq_out = 0;                  /* strict KEX */
    s->state = BA_SSH_NEWKEYS;
}

static void on_newkeys(ba_ssh *s) {
    ba_cpssh_init(&s->cp_in, s->next_in_key);
    crypto_wipe(s->next_in_key, sizeof(s->next_in_key));
    s->keys_in = 1;
    s->seq_in = 0;                   /* strict KEX */
    s->state = BA_SSH_SERVICE;
    ba_ssh_log(s, s->kex == BA_SSH_KEX_MLKEM768X25519 ? "ssh: keys set (" KEX_MLKEM ", chacha20-poly1305)"
                                                      : "ssh: keys set (" KEX_C25519 ", chacha20-poly1305)", "");
}

static void on_service(ba_ssh *s, const uint8_t *p, size_t n) {
    ba_rd r;
    uint32_t sn;
    ba_rd_init(&r, p, n);
    ba_rd_u8(&r);
    const uint8_t *svc = ba_rd_str(&r, &sn);
    if (!ba_rd_done(&r) || !ba_str_is(svc, sn, "ssh-userauth")) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_SERVICE_NOT_AVAILABLE, "service not available");
        return;
    }
    uint8_t b[32];
    ba_wr w;
    ba_wr_init(&w, b, sizeof(b));
    ba_wr_u8(&w, SSH_MSG_SERVICE_ACCEPT);
    ba_wr_cstr(&w, "ssh-userauth");
    ba_ssh_send_packet(s, b, w.len);
    s->state = BA_SSH_AUTH;
}

/* ---- packet dispatch ---- */

static void dispatch(ba_ssh *s, const uint8_t *p, size_t n, uint32_t seq) {
    uint8_t t = p[0];

    /* Strict KEX: during the first key exchange only its own messages, in order. */
    if (s->state == BA_SSH_KEXINIT) {
        if (t != SSH_MSG_KEXINIT) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "strict KEX: expected KEXINIT"); return; }
        on_kexinit(s, p, n, seq);
        return;
    }
    if (s->state == BA_SSH_KEX_ECDH) {
        if (t != SSH_MSG_KEX_ECDH_INIT) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "strict KEX: expected ECDH_INIT"); return; }
        on_ecdh_init(s, p, n);
        return;
    }
    if (s->state == BA_SSH_NEWKEYS) {
        if (t != SSH_MSG_NEWKEYS || n != 1) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "strict KEX: expected NEWKEYS"); return; }
        on_newkeys(s);
        return;
    }

    switch (t) {
    case SSH_MSG_IGNORE:
    case SSH_MSG_DEBUG:
    case SSH_MSG_UNIMPLEMENTED:
        return;
    case SSH_MSG_DISCONNECT:
        s->state = BA_SSH_CLOSED;
        s->close_reason = "client disconnected";
        ba_ssh_log(s, "ssh: client disconnected", "");
        return;
    case SSH_MSG_KEXINIT:
        ba_ssh_disconnect(s, SSH_DISCONNECT_KEY_EXCHANGE_FAILED, "re-key not supported");
        return;
    }

    if (s->state == BA_SSH_SERVICE) {
        if (t == SSH_MSG_SERVICE_REQUEST) on_service(s, p, n);
        else ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "expected SERVICE_REQUEST");
        return;
    }
    if (s->state == BA_SSH_AUTH) {
        if (t == SSH_MSG_USERAUTH_REQUEST) ba_ssh_auth_packet(s, p, n);
        else ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "expected USERAUTH_REQUEST");
        return;
    }
    if (s->state == BA_SSH_CONNECTED) {
        if (t == SSH_MSG_USERAUTH_REQUEST) return;        /* late auth requests: ignored (RFC 4252 §5.1) */
        if ((t >= SSH_MSG_GLOBAL_REQUEST && t <= SSH_MSG_CHANNEL_FAILURE)) {
            ba_ssh_channel_packet(s, p, n);
            return;
        }
        uint8_t b[8];
        b[0] = SSH_MSG_UNIMPLEMENTED;
        ba_put_be32(b + 1, seq);
        ba_ssh_send_packet(s, b, 5);
    }
}

/* One complete packet at the head of s->in, if there is one. Returns 1 if one was handled. */
static int read_packet(ba_ssh *s) {
    if (s->in_len < 4) return 0;
    if (s->pkt_len == 0) {
        uint32_t l = s->keys_in ? ba_cpssh_length(&s->cp_in, s->seq_in, s->in) : ba_be32(s->in);
        int misaligned = s->keys_in ? (l % 8 != 0) : ((l + 4) % 8 != 0);
        if (l < 8 || l > BA_SSH_MAX_PACKET || misaligned) {
            if (s->keys_in) ba_ssh_drop(s, "bad packet length (corrupt, tampered or replayed packet)");
            else ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad packet length");
            return 0;
        }
        s->pkt_len = l;
    }
    size_t need = 4 + (size_t)s->pkt_len + (s->keys_in ? BA_CPSSH_TAG_LEN : 0);
    if (s->in_len < need) return 0;
    if (s->keys_in && ba_cpssh_open(&s->cp_in, s->seq_in, s->in, 4 + s->pkt_len, s->in + 4 + s->pkt_len) != 0) {
        ba_ssh_drop(s, "MAC error (corrupt, tampered or replayed packet)");
        return 0;
    }
    uint32_t pad = s->in[4];
    if (pad < 4 || pad + 2 > s->pkt_len) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad padding");
        return 0;
    }
    uint32_t seq = s->seq_in++;
    dispatch(s, s->in + 5, s->pkt_len - 1 - pad, seq);
    mem_move(s->in, s->in + need, s->in_len - need);
    s->in_len -= need;
    s->pkt_len = 0;
    return 1;
}

static size_t feed_version(ba_ssh *s, const uint8_t *d, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = d[i++];
        if (c == '\n') {
            size_t l = s->v_c_len;
            if (l > 0 && s->v_c[l - 1] == '\r') l--;
            s->v_c_len = l;
            s->v_c[l] = 0;
            if (l < 8 || !ba_str_is((const uint8_t *)s->v_c, 8, "SSH-2.0-")) {
                ba_ssh_drop(s, "not an SSH-2.0 client");
                return n;
            }
            ba_ssh_log(s, "ssh: client ", s->v_c);
            s->state = BA_SSH_KEXINIT;
            return i;
        }
        if (s->v_c_len >= sizeof(s->v_c) - 1 || c == 0) {
            ba_ssh_drop(s, "bad identification line");
            return n;
        }
        s->v_c[s->v_c_len++] = (char)c;
    }
    return i;
}

size_t ba_ssh_feed(ba_ssh *s, const uint8_t *d, size_t n) {
    size_t used = 0;
    if (s->state == BA_SSH_CLOSED) return n;
    if (s->state == BA_SSH_VERSION) used = feed_version(s, d, n);
    if (s->state == BA_SSH_VERSION || s->state == BA_SSH_CLOSED) return s->state == BA_SSH_CLOSED ? n : used;

    size_t room = sizeof(s->in) - s->in_len;
    size_t take = n - used < room ? n - used : room;
    for (size_t i = 0; i < take; i++) s->in[s->in_len + i] = d[used + i];
    s->in_len += take;
    used += take;

    ba_ssh_poll(s);
    return s->state == BA_SSH_CLOSED ? n : used;
}

void ba_ssh_poll(ba_ssh *s) {
    if (s->state == BA_SSH_VERSION || s->state == BA_SSH_CLOSED) return;
    for (int round = 0; round < 16; round++) {
        int progress = 0;
        while (s->state != BA_SSH_CLOSED && ba_ssh_out_free(s) >= 4096 && !s->cmd_pending && read_packet(s))
            progress = 1;
        if (s->state != BA_SSH_CONNECTED) return;
        int pending = s->cmd_pending;
        ba_ssh_channel_pump(s);
        if (pending && !s->cmd_pending) progress = 1;
        if (!progress) return;
    }
}

int ba_ssh_init(ba_ssh *s, const ba_ssh_config *cfg) {
    uint8_t *z = (uint8_t *)s;
    for (size_t i = 0; i < sizeof(*s); i++) z[i] = 0;
    s->cfg = cfg;
    uint8_t seed[32];
    for (int i = 0; i < 32; i++) seed[i] = cfg->host_seed[i];
    crypto_ed25519_key_pair(s->host_sk, s->host_pk, seed);   /* wipes seed */
    s->state = BA_SSH_VERSION;
    out_raw(s, SERVER_ID "\r\n", c_len(SERVER_ID) + 2);
    if (build_kexinit(s) != 0) {
        ba_ssh_drop(s, "no entropy: SSH refused");
        return -1;
    }
    return 0;
}

int ba_ssh_host_key_line(const uint8_t seed[32], char *out, size_t cap) {
    uint8_t s[32], sk[64], pk[32], blob[64];
    for (int i = 0; i < 32; i++) s[i] = seed[i];
    crypto_ed25519_key_pair(sk, pk, s);
    crypto_wipe(sk, sizeof(sk));
    ba_wr w;
    ba_wr_init(&w, blob, sizeof(blob));
    ba_wr_cstr(&w, HOSTKEY_ALG);
    ba_wr_str(&w, pk, 32);
    size_t n = c_len(HOSTKEY_ALG);
    if (cap < n + 2) return -1;
    for (size_t i = 0; i < n; i++) out[i] = HOSTKEY_ALG[i];
    out[n] = ' ';
    int b = ba_b64_encode(blob, w.len, out + n + 1, cap - n - 1, 1);
    return b < 0 ? -1 : (int)n + 1 + b;
}
