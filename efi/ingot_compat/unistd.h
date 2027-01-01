/* unistd.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_UNISTD_H
#define BA_INGOT_COMPAT_UNISTD_H
#include <stddef.h>
#include "sys/types.h"
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define STDIN_FILENO 0
#define _SC_PAGESIZE 30
#define _SC_NPROCESSORS_ONLN 84
ssize_t read(int fd, void *buf, size_t n);
ssize_t write(int fd, const void *buf, size_t n);
ssize_t pread(int fd, void *buf, size_t n, off_t at);
ssize_t pwrite(int fd, const void *buf, size_t n, off_t at);
off_t lseek(int fd, off_t at, int whence);
int close(int fd);
int ftruncate(int fd, off_t n);
int unlink(const char *path);
long sysconf(int name);
#endif
