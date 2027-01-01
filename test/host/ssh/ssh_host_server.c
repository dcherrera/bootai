/*
 * ssh_host_server.c — BootAI's SSH core on a host socket, for tests against stock OpenSSH
 * (ssh plan 0.3 / 2.4). The core (ssh/) is the same code the EFI app links; only the socket
 * loop and the command dispatcher here are stand-ins (the EFI app uses ns_tcp and ba_exec_cmd).
 *
 *   ssh_host_server PORT AUTHORIZED_KEYS HOST_SEED_FILE MAX_CONNECTIONS
 *
 * Listens on 127.0.0.1:PORT, serves one connection at a time and exits after MAX_CONNECTIONS
 * (a fixed cap, 1..100) or after 60 s with no connection. HOST_SEED_FILE holds the 32-byte
 * Ed25519 seed; it is created from the OS entropy source if missing. No fork, no exec.
 *
 * Fake commands: meminfo, version, echo <text>, big <bytes>, fail (exit 3), chat (blocked).
 */

#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "ssh/ba_ssh.h"
#include "ssh/ba_ssh_keys.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

static int host_random(void *ctx, uint8_t *out, size_t n) {
    (void)ctx;
    while (n > 0) {
        size_t k = n > 256 ? 256 : n;
        if (getentropy(out, k) != 0) return -1;
        out += k;
        n -= k;
    }
    return 0;
}

static void host_log(void *ctx, const char *line) {
    (void)ctx;
    fprintf(stderr, "[server] %s\n", line);
}

static int host_exec(void *ctx, const char *cmd, char *out, size_t cap, size_t *len) {
    (void)ctx;
    *len = 0;
    if (strcmp(cmd, "chat") == 0) return BA_SSH_EXEC_BLOCKED;
    if (strcmp(cmd, "fail") == 0) {
        *len = (size_t)snprintf(out, cap, "  failed on purpose\r\n");
        return 3;
    }
    if (strcmp(cmd, "meminfo") == 0) {
        *len = (size_t)snprintf(out, cap, "  Memory: 8192 MB total, 7900 MB free (host test)\r\n");
        return 0;
    }
    if (strcmp(cmd, "version") == 0) {
        *len = (size_t)snprintf(out, cap, "  BootAI SSH host test\r\n");
        return 0;
    }
    if (strncmp(cmd, "echo ", 5) == 0) {
        *len = (size_t)snprintf(out, cap, "%s\r\n", cmd + 5);
        return 0;
    }
    if (strncmp(cmd, "big ", 4) == 0) {
        size_t n = (size_t)strtoul(cmd + 4, 0, 10);
        if (n > cap) n = cap;
        for (size_t i = 0; i < n; i++) out[i] = (char)('a' + i % 26);
        *len = n;
        return 0;
    }
    *len = (size_t)snprintf(out, cap, "  unknown command: %s\r\n", cmd);
    return 1;
}

static int load_file(const char *path, char *buf, size_t cap, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    *n = fread(buf, 1, cap, f);
    fclose(f);
    return 0;
}

static int send_all(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t k = send(fd, p, n, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static ba_ssh g_sess;
static ba_ssh_config g_cfg;

static void serve(int fd) {
    ba_ssh *s = &g_sess;
    ba_ssh_init(s, &g_cfg);
    uint8_t buf[16384];
    size_t have = 0;
    for (;;) {
        const uint8_t *o;
        size_t on = ba_ssh_out(s, &o);
        if (on) {
            if (send_all(fd, o, on) != 0) break;
            ba_ssh_sent(s, on);
            continue;
        }
        if (ba_ssh_done(s)) break;
        if (have) {
            size_t used = ba_ssh_feed(s, buf, have);
            memmove(buf, buf + used, have - used);
            have -= used;
            if (used) continue;
        }
        struct pollfd pf = { fd, POLLIN, 0 };
        int pr = poll(&pf, 1, 30000);
        if (pr <= 0) { fprintf(stderr, "[server] idle timeout\n"); break; }
        ssize_t k = recv(fd, buf + have, sizeof(buf) - have, 0);
        if (k <= 0) { fprintf(stderr, "[server] client closed the connection\n"); break; }
        have += (size_t)k;
    }
    fprintf(stderr, "[server] session end: %s\n", s->close_reason ? s->close_reason : "connection closed");
    ba_ssh_wipe(s);
}

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s PORT AUTHORIZED_KEYS HOST_SEED_FILE MAX_CONNECTIONS\n", argv[0]);
        return 2;
    }
    int port = atoi(argv[1]);
    int max_conns = atoi(argv[4]);
    if (port <= 0 || port > 65535 || max_conns < 1 || max_conns > 100) {
        fprintf(stderr, "bad PORT or MAX_CONNECTIONS\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);

    static char keys_text[65536];
    size_t kn = 0;
    if (load_file(argv[2], keys_text, sizeof(keys_text), &kn) != 0) { perror(argv[2]); return 2; }
    g_cfg.n_auth_keys = ba_ssh_parse_authorized_keys(keys_text, kn, g_cfg.auth_keys, BA_SSH_MAX_KEYS);
    if (g_cfg.n_auth_keys < 0) { fprintf(stderr, "bad authorized_keys\n"); return 2; }

    char seed[32];
    size_t sn = 0;
    if (load_file(argv[3], seed, sizeof(seed), &sn) != 0 || sn != 32) {
        if (host_random(0, (uint8_t *)seed, 32) != 0) return 2;
        FILE *f = fopen(argv[3], "wb");
        if (!f || fwrite(seed, 1, 32, f) != 32) { perror(argv[3]); return 2; }
        fclose(f);
    }
    memcpy(g_cfg.host_seed, seed, 32);
    g_cfg.random = host_random;
    g_cfg.exec = host_exec;
    g_cfg.log = host_log;

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) { perror("bind"); return 2; }
    fprintf(stderr, "[server] listening on 127.0.0.1:%d, %d key(s), up to %d connection(s)\n",
            port, g_cfg.n_auth_keys, max_conns);

    for (int c = 0; c < max_conns; c++) {
        struct pollfd pf = { ls, POLLIN, 0 };
        if (poll(&pf, 1, 60000) <= 0) { fprintf(stderr, "[server] no connection for 60 s, exiting\n"); break; }
        int fd = accept(ls, 0, 0);
        if (fd < 0) continue;
        serve(fd);
        close(fd);
    }
    close(ls);
    return 0;
}
