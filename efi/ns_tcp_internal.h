/*
 * ns_tcp_internal.h — shared between ns_tcp.c (segments, input, timers)
 * and ns_tcp_api.c (pool, listeners, the calls the application makes)
 */

#ifndef BOOTAI_NS_TCP_INTERNAL_H
#define BOOTAI_NS_TCP_INTERNAL_H

#include "ns_net.h"

#define TCP_FIN  0x01
#define TCP_SYN  0x02
#define TCP_RST  0x04
#define TCP_PSH  0x08
#define TCP_ACK  0x10

#define TCP_MSS          1460
#define TCP_CWND         (16 * TCP_MSS)  /* in flight at most: the NIC TX ring is 64 deep */
#define TCP_RTO_MS       200             /* first resend; doubles per retry */
#define TCP_RTO_MAX_MS   3200
#define TCP_MAX_RETRIES  7               /* about 16 s of silence, then RST */
#define TCP_SYN_RETRIES  3               /* a half-open SYN_RCVD gives up sooner */
#define TCP_LINGER_MS    5000            /* a slot the app closed is freed by then */
#define TCP_RESERVE      2               /* pool slots one port leaves for the others */

typedef struct {
    uint16_t port;   /* 0 = free */
    int      backlog;
} tcp_listener;

extern ns_tcp_conn  g_tcp_pool[NS_TCP_POOL];
extern ns_tcp_conn *g_tcp_out;     /* ns_tcp_connect()'s, caller storage */
extern tcp_listener g_tcp_listen[NS_TCP_LISTENERS];

static inline int tcp_seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline int tcp_seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

void     tcp_memset(void *dst, int val, int n);
void     tcp_memcpy(void *dst, const void *src, int n);
int      tcp_send_segment(ns_tcp_conn *c, uint8_t flags, const uint8_t *data, int len);
void     tcp_send_rst(const uint8_t *dst_ip, uint16_t src_port, uint16_t dst_port,
                      uint32_t seq, uint32_t ack);
void     tcp_output(ns_tcp_conn *c);       /* send what the window allows, then a queued FIN */
void     tcp_abort(ns_tcp_conn *c);        /* RST to the peer, conn CLOSED + reset */
void     tcp_free(ns_tcp_conn *c);         /* give a pool slot back */
void     tcp_maybe_free(ns_tcp_conn *c);   /* ... if nobody needs it any more */
uint32_t tcp_next_isn(void);
void     tcp_tw_add(const ns_tcp_conn *c);  /* remember a closed 4-tuple for 30 s */
tcp_listener *tcp_find_listener(uint16_t port);

#endif /* BOOTAI_NS_TCP_INTERNAL_H */
