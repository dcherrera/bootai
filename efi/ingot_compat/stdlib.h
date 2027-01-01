/* stdlib.h: Ingot decoder under BootAI (see README) */
#ifndef BA_INGOT_COMPAT_STDLIB_H
#define BA_INGOT_COMPAT_STDLIB_H
#include <stddef.h>
void *uefi_malloc(size_t n);
void *uefi_calloc(size_t count, size_t size);
void *uefi_realloc(void *ptr, size_t n);
void uefi_free(void *ptr);
#define malloc uefi_malloc
#define calloc uefi_calloc
#define realloc uefi_realloc
#define free uefi_free
void abort(void);
void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));
char *getenv(const char *name);
#endif
