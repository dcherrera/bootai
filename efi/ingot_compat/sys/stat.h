/* sys/stat.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_SYS_STAT_H
#define BA_INGOT_COMPAT_SYS_STAT_H
#include "sys/types.h"
struct stat {
    mode_t st_mode;
    off_t st_size;
};
#define S_IFMT 0170000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
int fstat(int fd, struct stat *st);
int stat(const char *path, struct stat *st);
#endif
