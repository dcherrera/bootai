/*
 * ba_ssh.h — BootAI's SSH-2 server core (RFC 4253/4252/4254), one algorithm per role except kex:
 *   kex mlkem768x25519-sha256 (post-quantum hybrid, OpenSSH 9.9+) or curve25519-sha256 (RFC 8731,
 *   for older clients), the client's pick, with strict KEX (kex-strict-s-v00@openssh.com, required),
 *   host key ssh-ed25519, cipher chacha20-poly1305@openssh.com, no compression,
 *   user auth publickey ssh-ed25519 only, one "session" channel (exec, shell) and up to
 *   BA_SSH_MAX_FWD "direct-tcpip" channels (ssh -L / -W) when the app supplies fwd_open.
 *
 * A byte-fed state machine with no I/O of its own: the caller feeds what arrived from TCP
 * (ba_ssh_feed), sends what is pending (ba_ssh_out / ba_ssh_sent), and closes the connection
 * when ba_ssh_done() says so. Fixed buffers; nothing is allocated. The same core runs in the
 * EFI app (efi/ssh_server.c) and in the host tests (test/host/ssh/).
 */

#ifndef BOOTAI_SSH_H
#define BOOTAI_SSH_H

#include <stddef.h>
#include <stdint.h>

#include "ssh/ba_chachapoly_ssh.h"

#define BA_SSH_MAX_PACKET   35000       /* largest packet_length accepted (RFC 4253 §6.1) */
#define BA_SSH_IN_CAP       (4 + BA_SSH_MAX_PACKET + BA_CPSSH_TAG_LEN)
#define BA_SSH_OUT_CAP      (128 * 1024)
#define BA_SSH_CHAN_OUT_CAP (256 * 1024)  /* command output waiting for the client's window */
#define BA_SSH_KEXINIT_CAP  4096
#define BA_SSH_MAX_KEYS     16
#define BA_SSH_MAX_AUTH     8           /* auth requests before disconnect */
#define BA_SSH_CMD_MAX      500         /* same limit as /api/cmd */
#define BA_SSH_WINDOW       (2 * 1024 * 1024)
#define BA_SSH_CHAN_MAXPKT  32768
#define BA_SSH_MAX_FWD      4           /* direct-tcpip channels open at once, per connection */

/* Exit statuses an exec callback may return (anything else is passed through). */
#define BA_SSH_EXEC_BLOCKED (-2)        /* interactive command, refused over SSH */
#define BA_SSH_EXEC_STDIN   (-3)        /* the command reads the channel's data (stdin_data) until EOF */

typedef struct ba_ssh ba_ssh;

typedef struct {
    /* Fill out[0..n) with random bytes. 0 = ok; anything else = no entropy (the session is
     * refused rather than run with weak randomness). */
    int (*random)(void *ctx, uint8_t *out, size_t n);
    /* Run one command. Writes its output into out[0..cap) and sets *out_len. Returns 0 ok,
     * BA_SSH_EXEC_BLOCKED, or another status (sent to the client as a non-zero exit). */
    int (*exec)(void *ctx, const char *cmd, char *out, size_t cap, size_t *out_len);
    /* After exec returned BA_SSH_EXEC_STDIN: the client's data for that command, then at EOF
     * stdin_end writes the rest of its output and returns its status (as exec does). */
    void (*stdin_data)(void *ctx, const uint8_t *d, size_t n);
    int  (*stdin_end)(void *ctx, char *out, size_t cap, size_t *out_len);
    /* One log line (no newline). May be NULL. */
    void (*log)(void *ctx, const char *line);
    /* direct-tcpip (RFC 4254 §7.2): open forwarded channel `ch` (0..BA_SSH_MAX_FWD-1) to
     * host:port (host NUL-terminated). Returns the window to grant the client (the bytes the app
     * can take before it calls ba_ssh_fwd_window), or 0 to refuse. NULL = forwarding off. */
    uint32_t (*fwd_open)(ba_ssh *s, int ch, const char *host, uint32_t port);
    /* Bytes from the client for channel ch (never more than the window granted). */
    void (*fwd_data)(ba_ssh *s, int ch, const uint8_t *d, size_t n);
    /* The client sent EOF (eof = 1) or CLOSE (eof = 0). After a close the channel is gone: the
     * app must not send on it again. When the whole connection ends the app cleans up itself. */
    void (*fwd_end)(ba_ssh *s, int ch, int eof);
    void *ctx;
    uint8_t host_seed[32];                       /* Ed25519 host key seed (secret) */
    uint8_t auth_keys[BA_SSH_MAX_KEYS][32];      /* authorized ssh-ed25519 public keys */
    int n_auth_keys;
} ba_ssh_config;

/* Session phases */
enum {
    BA_SSH_VERSION = 0,     /* waiting for the client's identification line */
    BA_SSH_KEXINIT,         /* waiting for the client's KEXINIT */
    BA_SSH_KEX_ECDH,        /* waiting for KEX_ECDH_INIT / KEX_HYBRID_INIT (both message 30) */
    BA_SSH_NEWKEYS,         /* waiting for the client's NEWKEYS */
    BA_SSH_SERVICE,         /* waiting for SERVICE_REQUEST ssh-userauth */
    BA_SSH_AUTH,            /* user auth */
    BA_SSH_CONNECTED,       /* authenticated: channels */
    BA_SSH_CLOSED
};

/* Key exchange algorithms */
enum { BA_SSH_KEX_CURVE25519 = 1, BA_SSH_KEX_MLKEM768X25519 };

/* Channel modes */
enum { BA_CH_NONE = 0, BA_CH_OPEN, BA_CH_EXEC, BA_CH_SHELL, BA_CH_CLOSED };

/* A direct-tcpip channel: wire id BA_SSH_FWD_ID0 + its index */
#define BA_SSH_FWD_ID0 1
enum { BA_FWD_FREE = 0, BA_FWD_OPEN, BA_FWD_CLOSING };   /* CLOSING: our CLOSE sent, waiting for theirs */

typedef struct {
    int state;
    int eof_sent;
    int close_wanted;              /* the app closed it; EOF + CLOSE go out when there is room */
    uint32_t peer_id, peer_window, peer_maxpkt;
    uint32_t my_window;
} ba_ssh_fwd;

struct ba_ssh {
    int state;
    int want_close;          /* close once the transport output is drained */
    const char *close_reason;
    const ba_ssh_config *cfg;

    /* host key */
    uint8_t host_sk[64];
    uint8_t host_pk[32];

    /* identification + kex transcript */
    char v_c[256];
    size_t v_c_len;
    uint8_t i_c[BA_SSH_KEXINIT_CAP];
    size_t i_c_len;
    uint8_t i_s[512];
    size_t i_s_len;
    uint8_t session_id[32];
    int kex;                       /* BA_SSH_KEX_*: the algorithm the client picked */

    /* packet layer */
    uint32_t seq_in, seq_out;
    int keys_in, keys_out;         /* 1 once NEWKEYS switched that direction */
    ba_cpssh cp_in, cp_out, cp_next_out;
    uint8_t  next_in_key[BA_CPSSH_KEY_LEN];
    uint32_t pkt_len;              /* decrypted length of the packet being read, 0 = not yet */
    uint8_t in[BA_SSH_IN_CAP];
    size_t in_len;
    uint8_t out[BA_SSH_OUT_CAP];
    size_t out_head, out_len;      /* pending bytes are out[out_head .. out_len) */

    /* auth */
    int auth_tries;
    int authed;
    char user[64];

    /* channel */
    int ch_mode;
    int ch_pty;
    int ch_last_cr;                /* pty input: LF right after CR is the same line end */
    uint32_t ch_peer_id;
    uint32_t ch_peer_window;
    uint32_t ch_peer_maxpkt;
    uint32_t ch_my_window;
    int ch_eof_in;
    int ch_stdin;                  /* exec reads the channel's data (BA_SSH_EXEC_STDIN) */
    int ch_finish;                 /* send exit-status + EOF + CLOSE once chan_out drains */
    int ch_exit_status;
    int ch_close_sent;
    char line[BA_SSH_CMD_MAX + 1];
    size_t line_len;
    uint8_t chan_out[BA_SSH_CHAN_OUT_CAP];
    size_t chan_head, chan_len;

    /* Commands run from the pump, not from inside a packet: while `hold` is set (the app is
     * inside a handler of its own) a command waits, and no further packet is read after it. */
    int hold;
    int cmd_pending;               /* s->line holds a command to run */
    uint8_t sh_rest[BA_SSH_CHAN_MAXPKT];   /* shell input after a pending command's line end */
    size_t sh_rest_len;

    ba_ssh_fwd fwd[BA_SSH_MAX_FWD];
    void *app;                     /* the app's own pointer for this session (fwd callbacks) */
};

/* Start a session: derives the host key and queues the server identification + KEXINIT.
 * Returns 0, or -1 if there is no entropy (the session is already closed). */
int ba_ssh_init(ba_ssh *s, const ba_ssh_config *cfg);

/* Feed bytes received from the client. Returns how many were taken (the caller keeps the rest
 * and feeds them again after sending pending output). */
size_t ba_ssh_feed(ba_ssh *s, const uint8_t *data, size_t n);

/* Pending output: returns its length and sets *p. ba_ssh_sent() drops n bytes of it. */
size_t ba_ssh_out(ba_ssh *s, const uint8_t **p);
void   ba_ssh_sent(ba_ssh *s, size_t n);

/* 1 when the session is over and its output is drained: close the TCP connection. */
int ba_ssh_done(const ba_ssh *s);

/* Wipe all key material. Call after the connection is closed. */
void ba_ssh_wipe(ba_ssh *s);

/* Read any complete packets still buffered and run a pending command (unless held). Call it
 * when nothing new arrived too: input behind a pending command waits in the session. */
void ba_ssh_poll(ba_ssh *s);

/* direct-tcpip: send up to n bytes on forwarded channel ch, within the client's window and the
 * output buffer. Returns the bytes taken (0 when full: send the output, poll, try again). */
size_t ba_ssh_fwd_send(ba_ssh *s, int ch, const uint8_t *d, size_t n);
/* Grant the client n more bytes of window on ch (after the app consumed what it had). */
void ba_ssh_fwd_window(ba_ssh *s, int ch, uint32_t n);
/* The app is done with ch: sends EOF + CLOSE. No callback follows for ch. */
void ba_ssh_fwd_close(ba_ssh *s, int ch);

/* "ssh-ed25519 AAAA…" for a host key seed (known_hosts / `ssh hostkey`). Returns the length or -1. */
int ba_ssh_host_key_line(const uint8_t seed[32], char *out, size_t cap);

/* ---- internal, shared by ba_ssh_transport.c / ba_ssh_auth.c / ba_ssh_channel.c ---- */

#define SSH_MSG_DISCONNECT               1
#define SSH_MSG_IGNORE                   2
#define SSH_MSG_UNIMPLEMENTED            3
#define SSH_MSG_DEBUG                    4
#define SSH_MSG_SERVICE_REQUEST          5
#define SSH_MSG_SERVICE_ACCEPT           6
#define SSH_MSG_KEXINIT                  20
#define SSH_MSG_NEWKEYS                  21
#define SSH_MSG_KEX_ECDH_INIT            30
#define SSH_MSG_KEX_ECDH_REPLY           31
#define SSH_MSG_USERAUTH_REQUEST         50
#define SSH_MSG_USERAUTH_FAILURE         51
#define SSH_MSG_USERAUTH_SUCCESS         52
#define SSH_MSG_USERAUTH_PK_OK           60
#define SSH_MSG_GLOBAL_REQUEST           80
#define SSH_MSG_REQUEST_FAILURE          82
#define SSH_MSG_CHANNEL_OPEN             90
#define SSH_MSG_CHANNEL_OPEN_CONFIRMATION 91
#define SSH_MSG_CHANNEL_OPEN_FAILURE     92
#define SSH_MSG_CHANNEL_WINDOW_ADJUST    93
#define SSH_MSG_CHANNEL_DATA             94
#define SSH_MSG_CHANNEL_EXTENDED_DATA    95
#define SSH_MSG_CHANNEL_EOF              96
#define SSH_MSG_CHANNEL_CLOSE            97
#define SSH_MSG_CHANNEL_REQUEST          98
#define SSH_MSG_CHANNEL_SUCCESS          99
#define SSH_MSG_CHANNEL_FAILURE          100

#define SSH_DISCONNECT_PROTOCOL_ERROR           2
#define SSH_DISCONNECT_KEY_EXCHANGE_FAILED      3
#define SSH_DISCONNECT_MAC_ERROR                5
#define SSH_DISCONNECT_SERVICE_NOT_AVAILABLE    7
#define SSH_DISCONNECT_BY_APPLICATION           11
#define SSH_DISCONNECT_NO_MORE_AUTH_METHODS     14

/* Queue one packet (payload p[0..n)); returns 0, or -1 if the output buffer is full. */
int  ba_ssh_send_packet(ba_ssh *s, const uint8_t *p, size_t n);
void ba_ssh_disconnect(ba_ssh *s, uint32_t reason, const char *why);
void ba_ssh_drop(ba_ssh *s, const char *why);       /* close without a message (MAC error) */
void ba_ssh_log(ba_ssh *s, const char *a, const char *b);
size_t ba_ssh_out_free(const ba_ssh *s);

void ba_ssh_auth_packet(ba_ssh *s, const uint8_t *p, size_t n);
void ba_ssh_channel_packet(ba_ssh *s, const uint8_t *p, size_t n);
void ba_ssh_channel_pump(ba_ssh *s);

#endif /* BOOTAI_SSH_H */
