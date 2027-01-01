/*
 * ingot_libc.c — the libc pieces the vendored Ingot decoder (third_party/ingot) needs that
 * uefi_libc.c does not have. Built with -Iefi/ingot_compat (see its README): memory is
 * uefi_malloc, files/directories/mmap always fail (BootAI feeds Ingot from a callback), and
 * pthread_create always fails, so Ingot runs its work inline on this core.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#include "ingot_compat/stdlib.h"
#include "ingot_compat/string.h"
#include "ingot_compat/stdio.h"
#include "ingot_compat/math.h"
#include "ingot_compat/errno.h"
#include "ingot_compat/unistd.h"
#include "ingot_compat/fcntl.h"
#include "ingot_compat/sys/stat.h"
#include "ingot_compat/sys/mman.h"
#include "ingot_compat/dirent.h"
#include "ingot_compat/pthread.h"

int ba_ingot_errno;

/* ---- strings ---- */

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    for (; n; n--, a++, b++) {
        if (*a != *b || !*a)
            return (unsigned char)*a - (unsigned char)*b;
    }
    return 0;
}

char *strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

char *getenv(const char *name) {
    (void)name;
    return NULL;
}

/* ---- qsort: heap sort (no recursion, no extra memory) ---- */

static void swap_bytes(unsigned char *a, unsigned char *b, size_t size) {
    while (size--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

static void sift_down(unsigned char *base, size_t root, size_t n, size_t size,
                      int (*cmp)(const void *, const void *)) {
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n)
            return;
        if (child + 1 < n && cmp(base + child * size, base + (child + 1) * size) < 0)
            child++;
        if (cmp(base + root * size, base + child * size) >= 0)
            return;
        swap_bytes(base + root * size, base + child * size, size);
        root = child;
    }
}

void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) {
    unsigned char *b = base;
    if (n < 2 || !size)
        return;
    for (size_t i = n / 2; i-- > 0;)
        sift_down(b, i, n, size, cmp);
    for (size_t end = n - 1; end > 0; end--) {
        swap_bytes(b, b + end * size, size);
        sift_down(b, 0, end, size, cmp);
    }
}

/* ---- math (exact: the decoder rebuilds bits, so these must not approximate) ---- */

float ldexpf(float x, int e) {
    if (e > 400)
        e = 400;
    if (e < -400)
        e = -400;
    return (float)ldexp((double)x, e); /* exact in double, one rounding to float */
}

float nextafterf(float x, float y) {
    union { float f; uint32_t u; } v = {x};
    if (x != x || y != y)
        return x + y;
    if (x == y)
        return y;
    if (x == 0.0f) {
        v.u = 1;
        return y > 0.0f ? v.f : -v.f;
    }
    if ((x < y) == (x > 0.0f))
        v.u++;
    else
        v.u--;
    return v.f;
}

long lround(double x) {
    return x < 0.0 ? -(long)(-x + 0.5) : (long)(x + 0.5);
}

/* ---- stdio: nothing to print to from the decoder ---- */

int printf(const char *fmt, ...) {
    (void)fmt;
    return 0;
}

int puts(const char *s) {
    (void)s;
    return 0;
}

FILE *fopen(const char *path, const char *mode) {
    (void)path;
    (void)mode;
    errno = ENOSYS;
    return NULL;
}

int fclose(FILE *f) {
    (void)f;
    return 0;
}

size_t fwrite(const void *p, size_t size, size_t n, FILE *f) {
    (void)p;
    (void)size;
    (void)n;
    (void)f;
    return 0;
}

/* ---- files, directories, mmap: none ---- */

int open(const char *path, int flags, ...) {
    (void)path;
    (void)flags;
    errno = ENOSYS;
    return -1;
}

ssize_t read(int fd, void *buf, size_t n) {
    (void)fd;
    (void)buf;
    (void)n;
    errno = ENOSYS;
    return -1;
}

ssize_t write(int fd, const void *buf, size_t n) {
    (void)fd;
    (void)buf;
    (void)n;
    errno = ENOSYS;
    return -1;
}

ssize_t pread(int fd, void *buf, size_t n, off_t at) {
    (void)at;
    return read(fd, buf, n);
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t at) {
    (void)at;
    return write(fd, buf, n);
}

off_t lseek(int fd, off_t at, int whence) {
    (void)fd;
    (void)at;
    (void)whence;
    errno = ENOSYS;
    return -1;
}

int close(int fd) {
    (void)fd;
    return 0;
}

int ftruncate(int fd, off_t n) {
    (void)fd;
    (void)n;
    errno = ENOSYS;
    return -1;
}

int unlink(const char *path) {
    (void)path;
    errno = ENOSYS;
    return -1;
}

long sysconf(int name) {
    return name == _SC_PAGESIZE ? 4096 : 1;
}

int fstat(int fd, struct stat *st) {
    (void)fd;
    (void)st;
    errno = ENOSYS;
    return -1;
}

int stat(const char *path, struct stat *st) {
    (void)path;
    (void)st;
    errno = ENOSYS;
    return -1;
}

void *mmap(void *addr, size_t n, int prot, int flags, int fd, off_t at) {
    (void)addr;
    (void)n;
    (void)prot;
    (void)flags;
    (void)fd;
    (void)at;
    errno = ENOSYS;
    return MAP_FAILED;
}

int munmap(void *addr, size_t n) {
    (void)addr;
    (void)n;
    return 0;
}

int posix_madvise(void *addr, size_t n, int advice) {
    (void)addr;
    (void)n;
    (void)advice;
    return 0;
}

DIR *opendir(const char *path) {
    (void)path;
    errno = ENOSYS;
    return NULL;
}

struct dirent *readdir(DIR *d) {
    (void)d;
    return NULL;
}

int closedir(DIR *d) {
    (void)d;
    return 0;
}

/* ---- threads: one core ---- */

int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg) {
    (void)t;
    (void)a;
    (void)fn;
    (void)arg;
    return EAGAIN;
}

int pthread_join(pthread_t t, void **ret) {
    (void)t;
    (void)ret;
    return EINVAL;
}

int pthread_once(pthread_once_t *once, void (*fn)(void)) {
    if (!once->done) {
        once->done = 1;
        fn();
    }
    return 0;
}

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
    (void)m;
    (void)a;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *m) {
    (void)m;
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t *m) {
    (void)m;
    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t *m) {
    (void)m;
    return 0;
}

int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) {
    (void)c;
    (void)a;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *c) {
    (void)c;
    return 0;
}

int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
    (void)c;
    (void)m;
    return EINVAL; /* never reached: no thread was started to wait for */
}

int pthread_cond_signal(pthread_cond_t *c) {
    (void)c;
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *c) {
    (void)c;
    return 0;
}
