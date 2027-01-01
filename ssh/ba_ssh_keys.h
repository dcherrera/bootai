/*
 * ba_ssh_keys.h — parse OpenSSH authorized_keys text for ssh-ed25519 keys.
 */

#ifndef BOOTAI_SSH_KEYS_H
#define BOOTAI_SSH_KEYS_H

#include <stddef.h>
#include <stdint.h>

/* Lines "ssh-ed25519 <base64 blob> [comment]". Blank lines, '#' comments and other key types
 * are skipped; a line with options before the type is refused (we support none). Returns the
 * number of keys stored (at most max), or -1 on a malformed ssh-ed25519 line or an option line. */
int ba_ssh_parse_authorized_keys(const char *text, size_t n, uint8_t keys[][32], int max);

/* Connection source rule (ssh spec §8, netboot spec §6.2): the peer must be an RFC 1918 address
 * and on our own subnet (ip/mask; a zero mask checks RFC 1918 only). 1 = allowed. */
int ba_ssh_source_ok(const uint8_t peer[4], const uint8_t ip[4], const uint8_t mask[4]);

#endif /* BOOTAI_SSH_KEYS_H */
