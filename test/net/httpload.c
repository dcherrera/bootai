/*
 * httpload.c — parallel HTTP/1.0 load for a BootAI board (or QEMU's hostfwd)
 *
 *   httpload HOST PORT [-c CONNS] [-n REQUESTS] [-d SECONDS] [-p PATH] [-i IDLE] [-f FIRST_MS]
 *            [-t TIMEOUT_MS] [-P NPORTS]
 *
 * One process, no threads: CONNS sockets at once under poll(), each doing back-to-back
 * "GET PATH HTTP/1.0" until REQUESTS are done. With -d, new requests stop after SECONDS
 * (REQUESTS, default then 2M, is the cap). IDLE extra sockets connect first and
 * send nothing (a slow client); the load must still get through beside them.
 * Idle socket i connects to PORT + (CONNS + i) % NPORTS, past the load's own ports.
 * Counts every request that does not come back as a whole 200: refused (RST to the SYN),
 * reset (RST or EOF before a status line), timeout, bad status, short body.
 * Prints first byte and total latency (p50/p99/max, ms, from the connect).
 * Exit 0 only when every request succeeded and the p99 first byte <= FIRST_MS.
 */

#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_CONNS 64

enum { ST_IDLE, ST_CONNECTING, ST_SENDING, ST_READING };

typedef struct {
    int fd, st, sent, got;
    double t0, tfirst;
    char resp[256];   /* the head of the response, enough for the status line */
    long body;        /* bytes read past the head's first 256 */
} slot;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double pct(double *v, int n, double p) {
    if (n == 0) return 0;
    int i = (int)(p * (n - 1) + 0.5);
    return v[i];
}

static struct sockaddr_in g_addr;
static char g_req[512];
static int g_req_len;
static long n_ok, n_refused, n_reset, n_timeout, n_bad, n_short;

static int g_nports = 1;

/* Socket i connects to PORT + i % nports (QEMU's hostfwd listens with a
 * backlog of 1, so one host port per client keeps parallel connects apart) */
static int open_conn(slot *s, int i) {
    struct sockaddr_in a = g_addr;
    a.sin_port = htons((uint16_t)(ntohs(g_addr.sin_port) + i % g_nports));
    s->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->fd < 0) { perror("socket"); exit(2); }
    fcntl(s->fd, F_SETFL, fcntl(s->fd, F_GETFL) | O_NONBLOCK);
    int one = 1;
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    s->sent = s->got = 0;
    s->body = 0;
    s->tfirst = 0;
    s->t0 = now_ms();
    int rc = connect(s->fd, (struct sockaddr *)&a, sizeof a);
    s->st =(rc == 0) ? ST_SENDING : ST_CONNECTING;
    if (rc != 0 && errno != EINPROGRESS) { close(s->fd); s->fd = -1; return -1; }
    return 0;
}

/* One request finished (ok or not): record it, close the socket */
static void finish(slot *s, int ok, double *first, double *total, int *nlat) {
    if (ok) {
        first[*nlat] = s->tfirst - s->t0;
        total[*nlat] = now_ms() - s->t0;
        (*nlat)++;
        n_ok++;
    }
    close(s->fd);
    s->fd = -1;
    s->st = ST_IDLE;
}

/* Whole response read (EOF): a 200 with a body of Content-Length bytes? */
static int response_ok(slot *s) {
    if (s->got < 12 || strncmp(s->resp, "HTTP/1.", 7) != 0) { n_reset++; return 0; }
    if (strncmp(s->resp + 9, "200", 3) != 0) { n_bad++; return 0; }
    char *cl = strstr(s->resp, "Content-Length: ");
    char *end = strstr(s->resp, "\r\n\r\n");
    if (cl && end) {
        long want = atol(cl + 16);
        long have = s->got - (long)(end + 4 - s->resp) + s->body;
        if (have != want) { n_short++; return 0; }
    }
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s HOST PORT [-c CONNS] [-n REQUESTS] [-d SECONDS] [-p PATH] [-i IDLE] "
                        "[-f FIRST_MS] [-t TIMEOUT_MS] [-P NPORTS]\n", argv[0]);
        return 2;
    }
    int conns = 8, idle = 0;
    long total_req = 1000;
    int n_given = 0;
    double dur_s = 0;
    const char *path = "/health";
    double first_max = 1e9, timeout = 10000;
    for (int i = 3; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-c")) conns = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-n")) { total_req = atol(argv[i + 1]); n_given = 1; }
        else if (!strcmp(argv[i], "-d")) dur_s = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "-p")) path = argv[i + 1];
        else if (!strcmp(argv[i], "-i")) idle = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-f")) first_max = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "-t")) timeout = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "-P")) g_nports = atoi(argv[i + 1]);
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    if (dur_s > 0 && !n_given) total_req = 2000000;
    if (conns < 1 || conns + idle > MAX_CONNS || total_req < 1 || g_nports < 1) {
        fprintf(stderr, "need 1 <= CONNS, CONNS + IDLE <= %d, REQUESTS >= 1\n", MAX_CONNS);
        return 2;
    }
    memset(&g_addr, 0, sizeof g_addr);
    g_addr.sin_family = AF_INET;
    g_addr.sin_port = htons((uint16_t)atoi(argv[2]));
    if (inet_pton(AF_INET, argv[1], &g_addr.sin_addr) != 1) {
        fprintf(stderr, "HOST must be an IPv4 address\n");
        return 2;
    }
    g_req_len = snprintf(g_req, sizeof g_req, "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", path, argv[1]);

    /* slow clients: connected, never send */
    int idle_fd[MAX_CONNS];
    for (int i = 0; i < idle; i++) {
        struct sockaddr_in a = g_addr;
        a.sin_port = htons((uint16_t)(ntohs(g_addr.sin_port) + (conns + i) % g_nports));
        idle_fd[i] = socket(AF_INET, SOCK_STREAM, 0);
        if (idle_fd[i] < 0 || connect(idle_fd[i], (struct sockaddr *)&a, sizeof a) != 0) {
            fprintf(stderr, "idle connect %d failed: %s\n", i, strerror(errno));
            return 1;
        }
    }

    double *first = malloc(sizeof(double) * (size_t)total_req);
    double *tot = malloc(sizeof(double) * (size_t)total_req);
    if (!first || !tot) return 2;
    int nlat = 0;
    long started = 0, done = 0;
    slot s[MAX_CONNS];
    struct pollfd pf[MAX_CONNS];
    for (int i = 0; i < conns; i++) { s[i].fd = -1; s[i].st = ST_IDLE; }
    double t_start = now_ms();

    while (done < total_req) {
        if (dur_s > 0 && started < total_req && now_ms() - t_start > dur_s * 1e3) total_req = started;
        for (int i = 0; i < conns; i++) {
            if (s[i].st == ST_IDLE && started < total_req) {
                started++;
                if (open_conn(&s[i], i) != 0) { n_refused++; done++; }
            }
            pf[i].fd = s[i].fd;
            pf[i].events = (s[i].st == ST_CONNECTING || s[i].st == ST_SENDING) ? POLLOUT : POLLIN;
            pf[i].revents = 0;
        }
        poll(pf, (nfds_t)conns, 50);
        double t = now_ms();
        for (int i = 0; i < conns; i++) {
            slot *c = &s[i];
            if (c->st == ST_IDLE) continue;
            if (t - c->t0 > timeout) { n_timeout++; finish(c, 0, first, tot, &nlat); done++; continue; }
            if (!pf[i].revents) continue;
            if (c->st == ST_CONNECTING) {
                int err = 0;
                socklen_t el = sizeof err;
                getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el);
                if (err) { n_refused++; finish(c, 0, first, tot, &nlat); done++; continue; }
                c->st = ST_SENDING;
            }
            if (c->st == ST_SENDING) {
                ssize_t w = write(c->fd, g_req + c->sent, (size_t)(g_req_len - c->sent));
                if (w < 0 && errno != EAGAIN) { n_reset++; finish(c, 0, first, tot, &nlat); done++; continue; }
                if (w > 0) c->sent += (int)w;
                if (c->sent == g_req_len) c->st = ST_READING;
                continue;
            }
            char buf[16384];
            ssize_t r = read(c->fd, buf, sizeof buf);
            if (r < 0 && errno == EAGAIN) continue;
            if (r > 0) {
                if (!c->tfirst) c->tfirst = now_ms();
                int room = (int)sizeof c->resp - 1 - c->got;
                int k = r < room ? (int)r : room;
                memcpy(c->resp + c->got, buf, (size_t)k);
                c->got += k;
                c->resp[c->got] = 0;
                c->body += r - k;
                continue;
            }
            /* EOF, or an error (RST) */
            int ok = (r == 0) && response_ok(c);
            if (r < 0) n_reset++;
            finish(c, ok, first, tot, &nlat);
            done++;
        }
    }
    double dt = (now_ms() - t_start) / 1e3;
    for (int i = 0; i < idle; i++) close(idle_fd[i]);

    qsort(first, (size_t)nlat, sizeof(double), cmp_d);
    qsort(tot, (size_t)nlat, sizeof(double), cmp_d);
    long failed = total_req - n_ok;
    printf("httpload %s:%s%s c=%d idle=%d: %ld requests, %ld ok, %ld failed "
           "(refused %ld, reset %ld, timeout %ld, bad status %ld, short %ld), %.1f req/s\n",
           argv[1], argv[2], path, conns, idle, total_req, n_ok, failed,
           n_refused, n_reset, n_timeout, n_bad, n_short, dt > 0 ? total_req / dt : 0);
    printf("  first byte ms: p50 %.2f p99 %.2f max %.2f | total ms: p50 %.2f p99 %.2f max %.2f\n",
           pct(first, nlat, 0.5), pct(first, nlat, 0.99), nlat ? first[nlat - 1] : 0,
           pct(tot, nlat, 0.5), pct(tot, nlat, 0.99), nlat ? tot[nlat - 1] : 0);
    int pass = failed == 0 && pct(first, nlat, 0.99) <= first_max;
    printf("%s\n", pass ? "PASS" : "FAIL");
    free(first);
    free(tot);
    return pass ? 0 : 1;
}
