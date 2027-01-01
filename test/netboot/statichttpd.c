/*
 * statichttpd.c — a tiny static file server for the QEMU netload test: GET
 * only, HTTP/1.0, Content-Length, one connection at a time, no fork. It
 * stands in for the boot server's busybox httpd.
 *
 *   statichttpd ROOT PORT        (binds 127.0.0.1; QEMU user net reaches it as 10.0.2.2)
 *
 * Paths with ".." or a leading "." segment are refused. Each request is logged
 * to stderr as "GET /path -> status bytes".
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void reply_status(int fd, int code, const char *text) {
    char h[128];
    int n = snprintf(h, sizeof(h), "HTTP/1.0 %d %s\r\nContent-Length: 0\r\n\r\n", code, text);
    write_all(fd, h, (size_t)n);
}

static void serve_one(int fd, const char *root) {
    char req[2048];
    size_t have = 0;
    while (have < sizeof(req) - 1) {
        ssize_t r = read(fd, req + have, sizeof(req) - 1 - have);
        if (r <= 0) return;
        have += (size_t)r;
        req[have] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) break;
    }
    char path[1024];
    if (sscanf(req, "GET %1023s HTTP/", path) != 1) { reply_status(fd, 400, "Bad Request"); return; }
    if (path[0] != '/' || strstr(path, "..") || strstr(path, "/.")) {
        reply_status(fd, 403, "Forbidden");
        fprintf(stderr, "GET %s -> 403\n", path);
        return;
    }
    char file[2048];
    snprintf(file, sizeof(file), "%s%s", root, path);
    int f = open(file, O_RDONLY);
    struct stat st;
    if (f < 0 || fstat(f, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (f >= 0) close(f);
        reply_status(fd, 404, "Not Found");
        fprintf(stderr, "GET %s -> 404\n", path);
        return;
    }
    char h[128];
    int n = snprintf(h, sizeof(h), "HTTP/1.0 200 OK\r\nContent-Length: %lld\r\n\r\n", (long long)st.st_size);
    if (write_all(fd, h, (size_t)n) == 0) {
        static char buf[1 << 16];
        ssize_t r;
        while ((r = read(f, buf, sizeof(buf))) > 0)
            if (write_all(fd, buf, (size_t)r) != 0) break;
    }
    close(f);
    fprintf(stderr, "GET %s -> 200 %lld\n", path, (long long)st.st_size);
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: statichttpd ROOT PORT\n"); return 2; }
    signal(SIGPIPE, SIG_IGN);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)atoi(argv[2]));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 4) != 0) {
        perror("statichttpd: bind/listen");
        return 1;
    }
    for (;;) {
        int c = accept(s, 0, 0);
        if (c < 0) { if (errno == EINTR) continue; perror("accept"); return 1; }
        serve_one(c, argv[1]);
        close(c);
    }
}
