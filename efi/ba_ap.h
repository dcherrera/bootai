/*
 * ba_ap.h — run work on the other cores (application processors) while BootAI stays in boot
 * services on the boot core. The APs are started with our own INIT-SIPI-SIPI (no firmware MP
 * services needed), run a trampoline into long mode on the boot core's page tables, and then
 * wait on a mailbox. Code on an AP must not call boot services (no allocation, no console, no
 * Stall): it runs plain C on memory the boot core gave it.
 */

#ifndef BOOTAI_BA_AP_H
#define BOOTAI_BA_AP_H

#include <stdint.h>

#define BA_AP_MAX 8

/* Start the APs once (boot core only; later calls return the same count). Returns how many
 * reached the mailbox (0: none, or this board can't; ba_ap_why() says why). */
int ba_ap_start(void);

/* Why ba_ap_start found no AP ("" when it found some). */
const char *ba_ap_why(void);

/* APs up, and the local APIC ids seen (boot core first). */
int ba_ap_count(void);

/* Post fn(arg) to an idle AP. Returns its index, or -1 when none is idle. */
int ba_ap_run(void (*fn)(void *), void *arg);

/* Post fn(arg) to AP i if it is idle: 0, else -1 (boot core only, like every post). */
int ba_ap_post(int i, void (*fn)(void *), void *arg);

/* 1 when AP i is up and has no job. */
int ba_ap_idle(int i);

/* 1 once AP i finished the job posted to it. */
int ba_ap_done(int i);

/* Wait for AP i's job (boot core), calling idle(ctx) now and then (may be NULL); AP i is idle
 * again after. */
void ba_ap_join(int i, void (*idle)(void *), void *ctx);

/* 1 when the caller runs on an AP, 0 on the boot core. */
int ba_ap_self(void);

/* The boot core's and each AP's local APIC id (for `mpinfo`): ids[0] is the boot core's. */
int ba_ap_ids(uint32_t *ids, int max);

#endif
