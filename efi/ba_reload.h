/*
 * ba_reload.h — push + hot reload (efi/ba_reload.c, ssh plan 5.x).
 */

#ifndef BOOTAI_RELOAD_H
#define BOOTAI_RELOAD_H

#include <stddef.h>
#include <stdint.h>

/* push <size> <sha256> over SSH: begin returns BA_SSH_EXEC_STDIN (or an error status), the
 * channel's data goes to ba_push_data, and ba_push_end checks it at EOF (0 = staged). */
int  ba_push_begin(const char *args, char *out, size_t cap, size_t *len);
void ba_push_data(const uint8_t *d, size_t n);
int  ba_push_end(char *out, size_t cap, size_t *len);

/* `reload [--watchdog S] | reload --install`: 0 = loaded and pending (via_ssh / API: it starts
 * once the reply is out, by ba_reload_now), else the failure status; this image keeps running. */
int  ba_reload_cmd(const char *args, int via_ssh);
int  ba_reload_pending(void);
void ba_reload_now(void);          /* does not return */
int  ba_reload_install(void);

void ba_reload_boot(void);         /* at start: read the handoff record */
void ba_reload_healthy(void);      /* SSH is back: disarm the reload watchdog */
void ba_reload_version(void);      /* the `version` lines */

#endif /* BOOTAI_RELOAD_H */
