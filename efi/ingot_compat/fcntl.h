/* fcntl.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_FCNTL_H
#define BA_INGOT_COMPAT_FCNTL_H
#include "sys/types.h"
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_CREAT 0100
#define O_TRUNC 01000
#define O_EXCL 0200
#define O_CLOEXEC 02000000
int open(const char *path, int flags, ...);
#endif
