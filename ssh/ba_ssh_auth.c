/*
 * ba_ssh_auth.c — user authentication (RFC 4252): "publickey" with ssh-ed25519 against the
 * configured keys, and nothing else. No password or keyboard-interactive method is offered.
 * After BA_SSH_MAX_AUTH requests without success the connection is closed.
 */

#include "ssh/ba_ssh.h"
#include "ssh/ba_ssh_wire.h"
#include "efi/ba_sha256.h"
#include "efi/crypto/monocypher.h"
#include "efi/crypto/monocypher-ed25519.h"

static void send_failure(ba_ssh *s) {
    uint8_t b[32];
    ba_wr w;
    ba_wr_init(&w, b, sizeof(b));
    ba_wr_u8(&w, SSH_MSG_USERAUTH_FAILURE);
    ba_wr_cstr(&w, "publickey");
    ba_wr_u8(&w, 0);
    ba_ssh_send_packet(s, b, w.len);
}

/* The key blob must be exactly string "ssh-ed25519" + string pk[32]. */
static const uint8_t *ed25519_blob_key(const uint8_t *blob, uint32_t n) {
    ba_rd r;
    uint32_t an, kn;
    ba_rd_init(&r, blob, n);
    const uint8_t *alg = ba_rd_str(&r, &an);
    const uint8_t *pk = ba_rd_str(&r, &kn);
    if (!ba_rd_done(&r) || kn != 32 || !ba_str_is(alg, an, "ssh-ed25519")) return 0;
    return pk;
}

static int key_allowed(const ba_ssh *s, const uint8_t *pk) {
    for (int i = 0; i < s->cfg->n_auth_keys; i++) {
        int same = 1;
        for (int j = 0; j < 32; j++) same &= s->cfg->auth_keys[i][j] == pk[j];
        if (same) return 1;
    }
    return 0;
}

static void log_key(ba_ssh *s, const char *what, const uint8_t *blob, uint32_t n) {
    uint8_t d[32];
    char fp[64] = "SHA256:";
    ba_sha256(blob, n, d);
    ba_b64_encode(d, 32, fp + 7, sizeof(fp) - 7, 0);
    ba_ssh_log(s, what, fp);
}

void ba_ssh_auth_packet(ba_ssh *s, const uint8_t *p, size_t n) {
    if (++s->auth_tries > BA_SSH_MAX_AUTH) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_NO_MORE_AUTH_METHODS, "too many authentication failures");
        return;
    }
    ba_rd r;
    uint32_t un, sn, mn;
    ba_rd_init(&r, p, n);
    ba_rd_u8(&r);
    const uint8_t *user = ba_rd_str(&r, &un);
    const uint8_t *svc = ba_rd_str(&r, &sn);
    const uint8_t *method = ba_rd_str(&r, &mn);
    if (r.bad || !ba_str_is(svc, sn, "ssh-connection")) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_SERVICE_NOT_AVAILABLE, "bad userauth request");
        return;
    }
    if (!ba_str_is(method, mn, "publickey")) {   /* "none" and everything else */
        send_failure(s);
        return;
    }

    uint8_t has_sig = ba_rd_u8(&r);
    uint32_t an, bn, gn = 0;
    const uint8_t *alg = ba_rd_str(&r, &an);
    const uint8_t *blob = ba_rd_str(&r, &bn);
    const uint8_t *sig = has_sig ? ba_rd_str(&r, &gn) : 0;
    if (!ba_rd_done(&r)) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad publickey request");
        return;
    }
    const uint8_t *pk = ed25519_blob_key(blob, bn);
    if (!ba_str_is(alg, an, "ssh-ed25519") || !pk || !key_allowed(s, pk)) {
        if (pk) log_key(s, "ssh: key not authorized ", blob, bn);
        send_failure(s);
        return;
    }

    uint8_t b[128];
    ba_wr w;
    if (!has_sig) {                          /* query: would this key be accepted? */
        ba_wr_init(&w, b, sizeof(b));
        ba_wr_u8(&w, SSH_MSG_USERAUTH_PK_OK);
        ba_wr_str(&w, alg, an);
        ba_wr_str(&w, blob, bn);
        ba_ssh_send_packet(s, b, w.len);
        return;
    }

    /* signature blob: string "ssh-ed25519" + string sig[64] */
    ba_rd sr;
    uint32_t sa, sl;
    ba_rd_init(&sr, sig, gn);
    const uint8_t *salg = ba_rd_str(&sr, &sa);
    const uint8_t *sbytes = ba_rd_str(&sr, &sl);
    if (!ba_rd_done(&sr) || sl != 64 || !ba_str_is(salg, sa, "ssh-ed25519")) {
        send_failure(s);
        return;
    }

    /* signed data (RFC 4252 §7): session id, then the request up to the signature */
    uint8_t m[32 + 4 + 1 + 64 + 4 + 16 + 4 + 16 + 1 + 4 + 16 + 4 + 64];
    if (un > 64) { send_failure(s); return; }
    ba_wr_init(&w, m, sizeof(m));
    ba_wr_str(&w, s->session_id, 32);
    ba_wr_u8(&w, SSH_MSG_USERAUTH_REQUEST);
    ba_wr_str(&w, user, un);
    ba_wr_cstr(&w, "ssh-connection");
    ba_wr_cstr(&w, "publickey");
    ba_wr_u8(&w, 1);
    ba_wr_str(&w, alg, an);
    ba_wr_str(&w, blob, bn);
    if (w.bad || crypto_ed25519_check(sbytes, pk, m, w.len) != 0) {
        log_key(s, "ssh: bad signature for ", blob, bn);
        send_failure(s);
        return;
    }

    size_t k = 0;
    for (; k < un && k < sizeof(s->user) - 1; k++) s->user[k] = (char)user[k];
    s->user[k] = 0;
    s->authed = 1;
    s->state = BA_SSH_CONNECTED;
    log_key(s, "ssh: auth ok, key ", blob, bn);
    b[0] = SSH_MSG_USERAUTH_SUCCESS;
    ba_ssh_send_packet(s, b, 1);
}
