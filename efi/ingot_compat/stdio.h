/* stdio.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_STDIO_H
#define BA_INGOT_COMPAT_STDIO_H
#include <stddef.h>
typedef struct ba_ingot_file FILE;
int uefi_snprintf(char *buf, size_t n, const char *fmt, ...);
#define snprintf uefi_snprintf
int printf(const char *fmt, ...);
int puts(const char *s);
FILE *fopen(const char *path, const char *mode);
int fclose(FILE *f);
size_t fwrite(const void *p, size_t size, size_t n, FILE *f);
#endif
