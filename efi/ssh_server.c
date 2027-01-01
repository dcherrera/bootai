/*
 * ssh_server.c — BootAI's SSH server in the EFI app: the ssh/ core on an ns_tcp listener.
 *
 * Config (wifi.conf / the netboot conf slot), all optional except ssh=1:
 *   ssh=1                      start the server (default off)
 *   ssh_port=22                listening port
 *   ssh_host_seed=<64 hex>     the Ed25519 host key seed (netboot: kept per node on the boot
 *                              server, so the host key survives reboots; DUET has no lasting NVRAM)
 *   ssh_key=ssh-ed25519 AAAA…  an authorized key (repeat, up to 16); other key types are ignored
 *   mgmt_api=1                 keep the plaintext /api/cmd, /api/update, /api/log (off when ssh=1)
 * Without ssh_host_seed the seed comes from the NV variable BootAISshHostKey, made on first boot
 * (real UEFI boards); if the firmware can't keep it, the key is new each boot and the log says so.
 *
 * Rules (ssh spec §8, netboot spec §6.2): keys only; sources outside RFC 1918 or outside our own
 * subnet are refused; a source that fails auth waits 2^n s (max 300 s) before it may try again;
 * SSH_SESSIONS connections at once (so a held `ssh -L` doesn't lock out commands); 30 s to
 * authenticate, 10 min idle. Driven by ba_ssh_server_poll() from the serve loop and the REPL's
 * key wait; it never blocks.
 *
 * direct-tcpip (ssh -L / -W, spec §13): a forward to 127.0.0.1 / localhost / our own address
 * on the port being served becomes an HTTP request slot (ba_http_vslot_*) fed from the channel;
 * the handler's tcp4_send / tcp4_close land in ba_ssh_vconn_send / _close here. While a
 * handler sends, the session is flushed with commands held (they run at the next poll).
 */

#include "efi.h"
#include "efi/ns_net.h"
#include "efi/ba_entropy.h"
#include "efi/ssh_server.h"
#include "efi/http_vslot.h"
#include "efi/ba_reload.h"
#include "ssh/ba_ssh.h"
#include "ssh/ba_ssh_keys.h"

extern int ba_exec_cmd(const char *line);
extern int g_api_context;
extern int g_reboot_pending;
extern int g_shutdown_pending;
void efi_reboot(void);
void efi_shutdown(void);

static EFI_GUID g_bootai_guid = { 0x6b6f6f42, 0x4941, 0x5353, { 0x48, 0x68, 0x6f, 0x73, 0x74, 0x4b, 0x65, 0x79 } };

#define KEYS_TEXT_MAX 2048
#define BACKOFF_SLOTS 8

static int      g_enabled;
static int      g_mgmt_api;        /* mgmt_api=1: keep /api/cmd, /api/update, /api/log with ssh=1 */
static uint16_t g_port = 22;
static int      g_have_conf_seed;
static uint8_t  g_conf_seed[32];
static char     g_keys_text[KEYS_TEXT_MAX];
static UINTN    g_keys_len;
static int      g_listening;
static int      g_in_poll;

#define SSH_SESSIONS 2             /* the two pool slots HTTP leaves free (HTTP_SLOTS) */
#define SEND_STALL_MS 30000        /* a forwarded send with no progress this long fails */

typedef struct {
    ba_ssh ssh;
    ns_tcp_conn *conn;
    uint8_t peer[4];
    uint64_t start_ms, last_ms;
    uint8_t buf[4096];             /* received, not yet taken by the core */
    UINTN have;
} ssh_sess;

/* A forwarded channel serving one HTTP request */
typedef struct {
    int used;
    int dead;                      /* the channel or the connection is gone: sends fail */
    int sess, ch, slot;
} ssh_vconn;

static ba_ssh_config g_cfg;
static ssh_sess g_s[SSH_SESSIONS];
static ssh_vconn g_vc[SSH_SESSIONS][BA_SSH_MAX_FWD];
static int g_after_session;        /* 1 = reboot, 2 = shutdown, 3 = hot reload, once the output is sent */
static ssh_sess *g_cur;            /* the session being fed (whose command is running) */
static ssh_sess *g_after_owner;    /* the session that asked for it */

static struct { uint8_t ip[4]; int fails; uint64_t until_ms; } g_backoff[BACKOFF_SLOTS];

/* ---- time: TSC calibrated once against a 10 ms Stall ---- */

static uint64_t g_tsc_per_ms;

static inline uint64_t tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t now_ms(void) {
    if (!g_tsc_per_ms) {
        uint64_t a = tsc();
        gBS->Stall(10000);
        g_tsc_per_ms = (tsc() - a) / 10;
        if (!g_tsc_per_ms) g_tsc_per_ms = 1;
    }
    return tsc() / g_tsc_per_ms;
}

/* ---- config lines ---- */

static int starts(const char *s, const char *e, const char *p) {
    while (*p) {
        if (s >= e || *s != *p) return 0;
        s++;
        p++;
    }
    return 1;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int ba_ssh_conf_line(const char *ls, const char *le) {
    while (le > ls && (le[-1] == ' ' || le[-1] == '\t' || le[-1] == '\r')) le--;
    if (starts(ls, le, "ssh=")) {
        g_enabled = le - ls == 5 && ls[4] == '1';
        return 1;
    }
    if (starts(ls, le, "mgmt_api=")) {
        g_mgmt_api = le - ls == 10 && ls[9] == '1';
        return 1;
    }
    if (starts(ls, le, "ssh_port=")) {
        uint32_t v = 0;
        for (const char *p = ls + 9; p < le && *p >= '0' && *p <= '9' && v < 65536; p++) v = v * 10 + (uint32_t)(*p - '0');
        if (v > 0 && v < 65536) g_port = (uint16_t)v;
        return 1;
    }
    if (starts(ls, le, "ssh_host_seed=")) {
        const char *h = ls + 14;
        g_have_conf_seed = 0;
        if (le - h != 64) return 1;
        for (int i = 0; i < 32; i++) {
            int a = hexval(h[2 * i]), b = hexval(h[2 * i + 1]);
            if (a < 0 || b < 0) return 1;
            g_conf_seed[i] = (uint8_t)(a << 4 | b);
        }
        g_have_conf_seed = 1;
        return 1;
    }
    if (starts(ls, le, "ssh_key=")) {
        UINTN n = (UINTN)(le - ls - 8);
        if (g_keys_len + n + 1 < KEYS_TEXT_MAX) {
            for (UINTN i = 0; i < n; i++) g_keys_text[g_keys_len + i] = ls[8 + i];
            g_keys_len += n;
            g_keys_text[g_keys_len++] = '\n';
        }
        return 1;
    }
    return 0;
}

/* ---- callbacks for the core ---- */

/* -O3 merged the three callback stores in ba_ssh_server_start into one vector store whose first
 * pointer came from a data literal; before efi/reloc.c applied relocations that literal was the
 * raw image offset (QEMU: #UD). An empty asm on each address makes gcc build it in a register
 * (RIP-relative), so it needs no relocation either way. */
#define CODE_ADDR(f) ({ __typeof__(f) *p_ = &(f); __asm__("" : "+r"(p_)); p_; })

static int cb_random(void *ctx, uint8_t *out, size_t n) {
    (void)ctx;
    return ba_entropy_get(out, n);
}

static void cb_log(void *ctx, const char *line) {
    (void)ctx;
    efi_print_ascii("  ");
    efi_print_ascii(line);
    efi_print_ascii("\r\n");
}

/* `log [offset]`: the log from offset to now, copied straight out (printing it would tee it
 * into the log again). The same source as GET /api/log. */
static int exec_log(const char *arg, char *out, size_t cap, size_t *len) {
    UINTN off = 0;
    while (*arg == ' ') arg++;
    for (; *arg >= '0' && *arg <= '9'; arg++) off = off * 10 + (UINTN)(*arg - '0');
    UINTN pos = efi_log_pos();
    if (off > pos) off = pos;
    if (pos - off > cap) off = pos - cap;          /* the newest part that fits */
    const char *log = efi_log_buf();
    for (UINTN i = off; i < pos; i++) out[i - off] = log[i];
    *len = pos - off;
    return 0;
}

static int word_is(const char *cmd, const char *w) {
    while (*w) if (*cmd++ != *w++) return 0;
    return *cmd == 0 || *cmd == ' ';
}

static int cb_exec(void *ctx, const char *cmd, char *out, size_t cap, size_t *len) {
    (void)ctx;
    if (word_is(cmd, "log")) return exec_log(cmd + 3, out, cap, len);
    if (word_is(cmd, "push")) {                  /* the image comes on stdin (plan 5.1) */
        if (g_after_session) { *len = 0; return 1; }
        return ba_push_begin(cmd + 4, out, cap, len);
    }
    efi_capture_begin(out, cap);
    int r;
    if (word_is(cmd, "reload")) {                /* plan 5.2: starts once this reply is out */
        r = g_after_session ? 1 : ba_reload_cmd(cmd + 6, 1);
        if (r == 0 && ba_reload_pending()) { g_after_session = 3; g_after_owner = g_cur; }
    } else {
        g_api_context = 1;
        r = ba_exec_cmd(cmd);
        g_api_context = 0;
        if (r == -2) r = BA_SSH_EXEC_BLOCKED;
        else r = 0;
        if (g_reboot_pending) { g_after_session = 1; g_after_owner = g_cur; }
        if (g_shutdown_pending) { g_after_session = 2; g_after_owner = g_cur; }
    }
    *len = efi_capture_end();
    return r;
}

static void cb_stdin_data(void *ctx, const uint8_t *d, size_t n) {
    (void)ctx;
    ba_push_data(d, n);
}

static int cb_stdin_end(void *ctx, char *out, size_t cap, size_t *len) {
    (void)ctx;
    return ba_push_end(out, cap, len);
}

/* ---- direct-tcpip: forwards into the HTTP server ---- */

static int sess_index(const ba_ssh *s) {
    for (int i = 0; i < SSH_SESSIONS; i++)
        if (&g_s[i].ssh == s) return i;
    return -1;
}

static int is_own_host(const char *h) {
    const char *names[2] = { "127.0.0.1", "localhost" };
    for (int k = 0; k < 2; k++) {
        const char *a = names[k], *b = h;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) return 1;
    }
    /* our own address, dotted */
    const uint8_t *ip = ns_get_state()->ip;
    const char *p = h;
    for (int i = 0; i < 4; i++) {
        uint32_t v = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 4) { v = v * 10 + (uint32_t)(*p++ - '0'); digits++; }
        if (!digits || v != ip[i]) return 0;
        if (i < 3 && *p++ != '.') return 0;
    }
    return *p == 0;
}

static uint32_t cb_fwd_open(ba_ssh *s, int ch, const char *host, uint32_t port) {
    int si = sess_index(s);
    if (si < 0 || port == 0 || port > 65535 || !is_own_host(host)) return 0;
    ssh_vconn *vc = &g_vc[si][ch];
    if (vc->used) return 0;                  /* an old request on this channel is still running */
    int slot = ba_http_vslot_open((uint16_t)port, vc);
    if (slot < 0) return 0;                  /* not serving on that port, or no free slot */
    vc->used = 1;
    vc->dead = 0;
    vc->sess = si;
    vc->ch = ch;
    vc->slot = slot;
    return BA_HTTP_VSLOT_WINDOW;
}

static void cb_fwd_data(ba_ssh *s, int ch, const uint8_t *d, size_t n) {
    int si = sess_index(s);
    if (si < 0 || !g_vc[si][ch].used || g_vc[si][ch].dead) return;
    ba_http_vslot_data(g_vc[si][ch].slot, d, n);
}

static void cb_fwd_end(ba_ssh *s, int ch, int eof) {
    int si = sess_index(s);
    if (si < 0 || !g_vc[si][ch].used || g_vc[si][ch].dead) return;
    if (!eof) g_vc[si][ch].dead = 1;
    ba_http_vslot_end(g_vc[si][ch].slot, eof);
}

static int session_io(ssh_sess *S);

/* A handler's send on a forwarded connection: into the channel, flushing the session (commands
 * held) until all of it is out or the client stops taking it. */
int ba_ssh_vconn_send(void *v, const void *data, size_t len) {
    ssh_vconn *vc = (ssh_vconn *)v;
    const uint8_t *d = (const uint8_t *)data;
    uint64_t last = now_ms();
    for (;;) {
        if (vc->dead) return -1;
        ssh_sess *S = &g_s[vc->sess];
        if (len) {
            size_t k = ba_ssh_fwd_send(&S->ssh, vc->ch, d, len);
            d += k;
            len -= k;
            if (k) last = now_ms();
        }
        ns_poll();
        if (!g_in_poll) {
            g_in_poll = 1;
            int held = S->ssh.hold;
            S->ssh.hold = 1;
            session_io(S);
            if (S->conn) S->ssh.hold = held;
            g_in_poll = 0;
        }
        if (!len) return vc->dead ? -1 : 0;
        if (now_ms() - last > SEND_STALL_MS) return -1;
    }
}

void ba_ssh_vconn_close(void *v) {
    ssh_vconn *vc = (ssh_vconn *)v;
    if (!vc->dead && g_s[vc->sess].conn) ba_ssh_fwd_close(&g_s[vc->sess].ssh, vc->ch);
    vc->used = 0;
}

/* ---- host key ---- */

static int load_host_seed(uint8_t seed[32]) {
    if (g_have_conf_seed) {
        for (int i = 0; i < 32; i++) seed[i] = g_conf_seed[i];
        efi_print_ascii("  ssh: host key from the node config\r\n");
        return 0;
    }
    CHAR16 name[] = { 'B', 'o', 'o', 't', 'A', 'I', 'S', 's', 'h', 'H', 'o', 's', 't', 'K', 'e', 'y', 0 };
    UINTN sz = 32;
    uint32_t attr = 0;
    if (gST->RuntimeServices->GetVariable(name, &g_bootai_guid, &attr, &sz, seed) == EFI_SUCCESS && sz == 32) {
        efi_print_ascii("  ssh: host key from NV variable BootAISshHostKey\r\n");
        return 0;
    }
    if (ba_entropy_get(seed, 32) != 0) return -1;
    EFI_STATUS st = gST->RuntimeServices->SetVariable(name, &g_bootai_guid,
        EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS, 32, seed);
    efi_print_ascii(st == EFI_SUCCESS ? "  ssh: new host key, saved to NV variable BootAISshHostKey (lost if this firmware has no lasting NVRAM)\r\n"
                                      : "  ssh: new host key for this boot only (NVRAM write failed; set ssh_host_seed=)\r\n");
    return 0;
}

/* ---- start ---- */

int ba_ssh_server_enabled(void) { return g_enabled; }

/* David 2027-01-01: with ssh=1 the plaintext management endpoints are off unless mgmt_api=1. */
int ba_ssh_mgmt_api_allowed(void) { return !g_enabled || g_mgmt_api; }

void ba_ssh_server_start(void) {
    if (!g_enabled || g_listening) return;
    if (ba_entropy_init() != 0) {
        ba_entropy_status();
        efi_print_ascii("  ssh: NOT started: no working entropy source\r\n");
        return;
    }
    int nk = ba_ssh_parse_authorized_keys(g_keys_text, g_keys_len, g_cfg.auth_keys, BA_SSH_MAX_KEYS);
    if (nk <= 0) {
        efi_print_ascii(nk < 0 ? "  ssh: NOT started: a bad ssh_key= line\r\n"
                               : "  ssh: NOT started: no ssh_key= (ssh-ed25519) in the config\r\n");
        return;
    }
    g_cfg.n_auth_keys = nk;
    if (load_host_seed(g_cfg.host_seed) != 0) {
        efi_print_ascii("  ssh: NOT started: no entropy for a host key\r\n");
        return;
    }
    g_cfg.random = CODE_ADDR(cb_random);
    g_cfg.exec = CODE_ADDR(cb_exec);
    g_cfg.log = CODE_ADDR(cb_log);
    g_cfg.fwd_open = CODE_ADDR(cb_fwd_open);
    g_cfg.fwd_data = CODE_ADDR(cb_fwd_data);
    g_cfg.fwd_end = CODE_ADDR(cb_fwd_end);
    g_cfg.stdin_data = CODE_ADDR(cb_stdin_data);
    g_cfg.stdin_end = CODE_ADDR(cb_stdin_end);
    if (ns_tcp_listen(g_port, SSH_SESSIONS) != 0) {
        efi_print_ascii("  ssh: NOT started: no listener slot\r\n");
        return;
    }
    g_listening = 1;
    char num[8];
    int k = 0;
    for (uint32_t v = g_port; v; v /= 10) num[k++] = (char)('0' + v % 10);
    char msg[64] = "  ssh: listening on port ";
    int m = 25;
    while (k) msg[m++] = num[--k];
    msg[m] = 0;
    efi_print_ascii(msg);
    efi_print_ascii(nk == 1 ? ", 1 key\r\n" : ", keys\r\n");
    ba_ssh_server_hostkey();
    ba_reload_healthy();                    /* after a hot reload: SSH is back, watchdog off */
}

/* ---- source checks + backoff ---- */

static int lan_ok(const uint8_t ip[4]) {
    ns_state *ns = ns_get_state();
    return ba_ssh_source_ok(ip, ns->ip, ns->subnet);
}

static int backoff_slot(const uint8_t ip[4], int create) {
    int free_slot = -1;
    for (int i = 0; i < BACKOFF_SLOTS; i++) {
        if (g_backoff[i].fails && g_backoff[i].ip[0] == ip[0] && g_backoff[i].ip[1] == ip[1] &&
            g_backoff[i].ip[2] == ip[2] && g_backoff[i].ip[3] == ip[3]) return i;
        if (!g_backoff[i].fails && free_slot < 0) free_slot = i;
    }
    if (!create) return -1;
    if (free_slot < 0) free_slot = (int)(now_ms() % BACKOFF_SLOTS);
    for (int j = 0; j < 4; j++) g_backoff[free_slot].ip[j] = ip[j];
    g_backoff[free_slot].fails = 0;
    return free_slot;
}

static void end_session(ssh_sess *S) {
    int slot;
    if (!S->ssh.authed) {
        slot = backoff_slot(S->peer, 1);
        int f = ++g_backoff[slot].fails;
        uint64_t wait = f >= 9 ? 300000 : (uint64_t)1000 << (f - 1);
        if (wait > 300000) wait = 300000;
        g_backoff[slot].until_ms = now_ms() + wait;
    } else if ((slot = backoff_slot(S->peer, 0)) >= 0) {
        g_backoff[slot].fails = 0;
    }
    int si = (int)(S - g_s);
    for (int ch = 0; ch < BA_SSH_MAX_FWD; ch++) {
        ssh_vconn *vc = &g_vc[si][ch];
        if (vc->used && !vc->dead) { vc->dead = 1; ba_http_vslot_end(vc->slot, 0); }
    }
    ns_tcp_close(S->conn);
    S->conn = 0;
    S->have = 0;
    ba_ssh_wipe(&S->ssh);
}

/* Move bytes both ways for one session until nothing moves. Returns 0 once the session ended. */
static int session_io(ssh_sess *S) {
    if (!S->conn) return 0;
    g_cur = S;
    for (int round = 0; round < 64; round++) {
        const uint8_t *o;
        size_t on = ba_ssh_out(&S->ssh, &o);
        int progress = 0;
        if (on) {
            int w = ns_tcp_write(S->conn, o, on > 0x7fffffff ? 0x7fffffff : (int)on);
            if (w == NS_TCP_RESET) { end_session(S); return 0; }
            if (w > 0) { ba_ssh_sent(&S->ssh, (size_t)w); progress = 1; }
        }
        if (S->have < sizeof(S->buf)) {
            int r = ns_tcp_read(S->conn, S->buf + S->have, (int)(sizeof(S->buf) - S->have));
            if (r < 0) { end_session(S); return 0; }
            if (r > 0) { S->have += (UINTN)r; S->last_ms = now_ms(); }
        }
        if (S->have) {
            size_t used = ba_ssh_feed(&S->ssh, S->buf, S->have);
            for (UINTN i = used; i < S->have; i++) S->buf[i - used] = S->buf[i];
            S->have -= used;
            if (used) progress = 1;
        } else {
            int pending = S->ssh.cmd_pending;
            ba_ssh_poll(&S->ssh);               /* input that waited behind a command */
            if (pending && !S->ssh.cmd_pending) progress = 1;
        }
        /* ns_tcp_close sends what is left, then FIN; only a reboot/shutdown waits for the ACKs */
        if (ba_ssh_done(&S->ssh) && (!g_after_session || ns_tcp_unsent(S->conn) == 0)) {
            end_session(S);
            return 0;
        }
        uint64_t t = now_ms();
        if ((!S->ssh.authed && t - S->start_ms > 30000) || t - S->last_ms > 600000) {
            efi_print_ascii("  ssh: session timed out\r\n");
            end_session(S);
            return 0;
        }
        if (!progress) break;
    }
    return 1;
}

/* ---- poll ---- */

static void accept_one(void) {
    ssh_sess *S = 0;
    for (int i = 0; i < SSH_SESSIONS && !S; i++)
        if (!g_s[i].conn) S = &g_s[i];
    if (!S) return;                         /* all busy: the next one waits in the listen backlog */
    ns_tcp_conn *c = ns_tcp_accept(g_port);
    if (!c) return;
    uint16_t pport;
    ns_tcp_peer(c, S->peer, &pport);
    int slot = backoff_slot(S->peer, 0);
    if (!lan_ok(S->peer)) {
        efi_print_ascii("  ssh: refused a connection from outside the LAN / subnet\r\n");
        ns_tcp_close(c);
    } else if (slot >= 0 && now_ms() < g_backoff[slot].until_ms) {
        ns_tcp_close(c);                    /* still backing off after failed auth */
    } else if (ba_entropy_reseed() != 0 || ba_ssh_init(&S->ssh, &g_cfg) != 0) {
        efi_print_ascii("  ssh: refused: no entropy\r\n");
        ns_tcp_close(c);
    } else {
        S->conn = c;
        S->have = 0;
        S->ssh.app = S;
        S->start_ms = S->last_ms = now_ms();
    }
}

void ba_ssh_server_poll(void) {
    if (!g_listening || g_in_poll) return;
    g_in_poll = 1;
    accept_one();
    for (int i = 0; i < SSH_SESSIONS; i++) session_io(&g_s[i]);
    if (g_after_session && (!g_after_owner || !g_after_owner->conn)) {
        /* the asking session has its answer: drop the others, then act */
        for (int i = 0; i < SSH_SESSIONS; i++)
            if (g_s[i].conn) end_session(&g_s[i]);
        if (g_after_session == 3) { ns_tcp_unlisten(g_port); g_listening = 0; ba_reload_now(); }
        if (g_after_session == 2) efi_shutdown();
        efi_reboot();
    }
    g_in_poll = 0;
}

/* `ssh hostkey`: the public host key, as a known_hosts / authorized_keys line */
void ba_ssh_server_hostkey(void) {
    if (!g_listening) { efi_print_ascii("  ssh: not running\r\n"); return; }
    char line[128] = "  ssh: host key ";
    ba_ssh_host_key_line(g_cfg.host_seed, line + 16, sizeof(line) - 16);
    efi_print_ascii(line);
    efi_print_ascii("\r\n");
}
