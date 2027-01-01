/* pthread.h: Ingot decoder under BootAI (see README). A thread runs on an AP (efi/ba_ap.c) while
 * ba_ingot_threads_on allows it; otherwise pthread_create fails and Ingot runs the work inline.
 * Mutexes spin; condition variables are counters the waiters spin on. */
#ifndef BA_INGOT_COMPAT_PTHREAD_H
#define BA_INGOT_COMPAT_PTHREAD_H
typedef struct { int ap; } pthread_t;
typedef struct { int unused; } pthread_attr_t;
typedef struct { int locked; } pthread_mutex_t;
typedef struct { int unused; } pthread_mutexattr_t;
typedef struct { unsigned seq; } pthread_cond_t;
typedef struct { int unused; } pthread_condattr_t;
typedef struct { int done; } pthread_once_t;
#define PTHREAD_ONCE_INIT {0}
#define PTHREAD_MUTEX_INITIALIZER {0}
int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int pthread_join(pthread_t t, void **ret);
int pthread_once(pthread_once_t *once, void (*fn)(void));
int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a);
int pthread_mutex_destroy(pthread_mutex_t *m);
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_unlock(pthread_mutex_t *m);
int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a);
int pthread_cond_destroy(pthread_cond_t *c);
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int pthread_cond_signal(pthread_cond_t *c);
int pthread_cond_broadcast(pthread_cond_t *c);
/* BootAI: allow threads (on > 0) with idle(ctx) called by boot-core waits, or stop (0) */
void ba_ingot_threads_on(int on, void (*idle)(void *), void *ctx);
#endif
