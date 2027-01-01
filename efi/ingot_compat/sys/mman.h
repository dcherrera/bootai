/* sys/mman.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_SYS_MMAN_H
#define BA_INGOT_COMPAT_SYS_MMAN_H
#include <stddef.h>
#include "sys/types.h"
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FAILED ((void *)-1)
#define POSIX_MADV_SEQUENTIAL 2
#define POSIX_MADV_WILLNEED 3
void *mmap(void *addr, size_t n, int prot, int flags, int fd, off_t at);
int munmap(void *addr, size_t n);
int posix_madvise(void *addr, size_t n, int advice);
#endif
