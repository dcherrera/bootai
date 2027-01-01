/* errno.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_ERRNO_H
#define BA_INGOT_COMPAT_ERRNO_H
extern int ba_ingot_errno;
#define errno ba_ingot_errno
#define EINTR 4
#define EIO 5
#define ENOMEM 12
#define EINVAL 22
#define ENOSYS 38
#define EAGAIN 11
#endif
