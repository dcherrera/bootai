/*
 * ssh_server.h — BootAI's SSH server in the EFI app (efi/ssh_server.c).
 */

#ifndef BOOTAI_SSH_SERVER_H
#define BOOTAI_SSH_SERVER_H

int  ba_ssh_conf_line(const char *ls, const char *le);   /* 1 if the config line was an ssh*= line */
int  ba_ssh_server_enabled(void);
int  ba_ssh_mgmt_api_allowed(void);                      /* 0: /api/cmd, /api/update, /api/log answer 403 */
void ba_ssh_server_start(void);                          /* after the network is up; logs why not */
void ba_ssh_server_poll(void);                           /* non-blocking; call from every wait loop */
void ba_ssh_server_hostkey(void);                        /* `ssh hostkey` */

#endif /* BOOTAI_SSH_SERVER_H */
