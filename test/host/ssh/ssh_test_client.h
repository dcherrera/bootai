/*
 * ssh_test_client.h — a minimal SSH client, in process, that drives the server core byte by
 * byte. It lets the tests do what OpenSSH won't: flip a ciphertext bit, replay a packet, cut a
 * packet short, leave strict KEX out, forge a signature, send random packets after auth.
 */

#ifndef BOOTAI_SSH_TEST_CLIENT_H
#define BOOTAI_SSH_TEST_CLIENT_H

#include "ssh/ba_ssh.h"

typedef struct {
    ba_ssh *srv;
    uint8_t s2c[BA_SSH_OUT_CAP * 2];
    size_t s2c_len;
    int keys_in, keys_out;
    uint32_t seq_in, seq_out;
    ba_cpssh cp_in, cp_out;
    uint8_t sid[32];
    uint8_t host_pk[32];
    uint8_t i_s[1024];
    size_t i_s_len;
    char v_s[256];
    uint8_t last_wire[BA_SSH_IN_CAP];     /* the bytes of the last packet sent */
    size_t last_wire_len;
    int tamper_next;                       /* flip a bit in the next packet's body */
    /* kex options */
    const char *kex_list;
    const char *cipher_list;
    int kex_pq;                            /* out: 1 = mlkem768x25519-sha256 was used, 0 = curve25519 */
    int bad_mlkem_key;                     /* send an ML-KEM key that fails the modulus check */
    size_t hybrid_init_len;                /* nonzero: send a Q_C of this length instead */
    int tamper_reply;                      /* flip a bit of the server's Q_S before using it */
    uint32_t qc_flip;                      /* nonzero: flip bits of Q_C byte (qc_flip % len) */
    uint8_t user_seed[32];                 /* the client's Ed25519 key */
    uint8_t sign_seed[32];                 /* the key that signs (differs = forged signature) */
    /* channel results */
    uint8_t data[BA_SSH_CHAN_OUT_CAP + 1024];
    size_t data_len;
    int exit_status;
    int got_close;
    uint32_t window;                       /* the window we give the server */
} tc;

void tc_init(tc *c, ba_ssh *srv);
void tc_feed_raw(tc *c, const void *d, size_t n);       /* client -> server bytes */
void tc_pull(tc *c);                                    /* server output -> c->s2c */
void tc_send(tc *c, const uint8_t *payload, size_t n);  /* one packet, framed + sealed */
/* Next packet from the server into p (cap bytes); returns its length, 0 if none yet, -1 on a
 * framing or MAC error. */
int  tc_recv(tc *c, uint8_t *p, size_t cap);
int  tc_recv_type(tc *c, uint8_t type, uint8_t *p, size_t cap);   /* skips others; -1 if absent */

int  tc_version(tc *c);       /* identification lines both ways */
int  tc_kex(tc *c);           /* KEXINIT, ECDH, NEWKEYS; 0 ok */
int  tc_auth(tc *c);          /* service + publickey; 1 success, 0 failure, -1 error */
int  tc_connect(tc *c);       /* version + kex + auth; 0 when authenticated */
int  tc_open(tc *c);          /* session channel; 0 ok */
void tc_exec_req(tc *c, const char *cmd);
void tc_collect(tc *c);       /* read data / exit-status / close until nothing more */

#endif /* BOOTAI_SSH_TEST_CLIENT_H */
