/*
 * http_vslot.h — HTTP requests that arrive over an SSH direct-tcpip channel (ssh spec §13):
 * an HTTP server slot fed by the SSH server instead of ns_tcp (efi/http_server.c), and the
 * connection it answers on (tcp4_conn_t.vconn, efi/ssh_server.c).
 */

#ifndef BOOTAI_HTTP_VSLOT_H
#define BOOTAI_HTTP_VSLOT_H

#include <stddef.h>
#include <stdint.h>

#define BA_HTTP_VSLOT_WINDOW 8191    /* HTTP_REQ_BUF_SIZE - 1: one request per connection */

/* A slot for a forwarded connection to `port`: its index, or -1 if that port is not being
 * served or every slot is busy. vconn is what the handler's tcp4_conn_t carries. */
int  ba_http_vslot_open(uint16_t port, void *vconn);
void ba_http_vslot_data(int slot, const uint8_t *d, size_t n);
/* eof = 1: the request is complete. eof = 0: the client is gone (the slot is dropped, or its
 * running handler's sends fail). */
void ba_http_vslot_end(int slot, int eof);

/* The handler side (tcp4_send / tcp4_close on a tcp4_conn_t with vconn set) */
int  ba_ssh_vconn_send(void *vconn, const void *data, size_t len);   /* 0 ok, -1 gone or stalled */
void ba_ssh_vconn_close(void *vconn);

#endif /* BOOTAI_HTTP_VSLOT_H */
