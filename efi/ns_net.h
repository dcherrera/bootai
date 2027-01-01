/*
 * ns_net.h — Custom network stack types and declarations
 *
 * Phase 5c: ARP/DHCP/IP/UDP/TCP directly on raw SNP frames.
 * Used on Dell E6510 where UEFI IP stack DXE drivers are absent.
 */

#ifndef BOOTAI_NS_NET_H
#define BOOTAI_NS_NET_H

#include "efi.h"

/* ---- Driver selection ---- */

#define NS_DRIVER_NONE   0
#define NS_DRIVER_IWN    1
#define NS_DRIVER_E1000E 2
#define NS_DRIVER_RTL8111 3
#define NS_DRIVER_SNP    4   /* a firmware SNP (DUET BiosSnp16, UEFI UNDI) */

/* ---- Network state ---- */

typedef struct {
    EFI_SIMPLE_NETWORK_PROTOCOL *snp;
    int     driver;           /* NS_DRIVER_* */
    uint8_t mac[6];           /* Our MAC */
    uint8_t ip[4];            /* Our IP (from DHCP) */
    uint8_t gateway[4];       /* Gateway IP */
    uint8_t subnet[4];        /* Subnet mask */
    uint8_t dns[4];           /* DNS server */
    int     ip_ready;         /* 1 after DHCP completes */
} ns_state;

/* ---- ARP table entry ---- */

#define NS_ARP_TABLE_SIZE 64

typedef struct {
    uint8_t ip[4];
    uint8_t mac[6];
    int valid;
} ns_arp_entry;

/* ---- TCP connection ---- */

#define NS_TCP_RX_BUF_SIZE 65536
#define NS_TCP_TX_BUF_SIZE 32768  /* sent but unacked + not yet sent */
#define NS_TCP_POOL        8      /* inbound connections at once, over every listener */
#define NS_TCP_LISTENERS   4      /* ports listened on at once (HTTP, SSH, ...) */
#define NS_TCP_BACKLOG     8      /* handshakes + unaccepted connections per port */

struct ns_tcp_conn {
    uint8_t  remote_ip[4];
    uint8_t  remote_mac[6];
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t seq;             /* Our next sequence number (snd_nxt) */
    uint32_t ack;             /* Their next sequence number (rcv_nxt) */
    int      state;
    uint8_t  rx_buf[NS_TCP_RX_BUF_SIZE];
    int      rx_len;          /* Bytes in rx_buf */
    int      rx_fin;          /* FIN received */
    /* Optional sink (ns_tcp_set_sink): in-order data goes straight here
     * instead of rx_buf, e.g. a model fetched into its final buffer */
    uint8_t *sink;
    uint64_t sink_cap;
    uint64_t sink_len;
    /* Send side: tx_buf holds the bytes from snd_una on (sent, then unsent),
     * kept until the peer ACKs them so a lost segment is resent */
    uint32_t snd_una;         /* Oldest unacked sequence number */
    uint32_t snd_wnd;         /* Peer's advertised window */
    uint8_t  tx_buf[NS_TCP_TX_BUF_SIZE];
    int      tx_len;
    uint8_t  syn_unacked;     /* our SYN (or SYN+ACK) is not acked yet */
    uint8_t  fin_queued;      /* close(): send a FIN once tx_buf drains */
    uint8_t  fin_sent;
    uint8_t  fin_acked;
    uint8_t  reset;           /* RST received, or retransmits gave up */
    uint8_t  in_pool;         /* a pool slot (inbound), not caller storage */
    uint8_t  in_use;          /* pool slot taken */
    uint8_t  accepted;        /* handed to the application by ns_tcp_accept */
    uint8_t  app_closed;      /* the application let go (ns_tcp_close) */
    int      retries;         /* retransmits since the last new ACK */
    uint64_t rto_at;          /* ms: resend from snd_una then, 0 = nothing in flight */
    uint64_t deadline;        /* ms: a closed-by-app slot is freed by then */
};

/* TCP states */
#define NS_TCP_CLOSED      0
#define NS_TCP_LISTEN      1
#define NS_TCP_SYN_RCVD    2
#define NS_TCP_ESTABLISHED 3
#define NS_TCP_FIN_WAIT_1  4
#define NS_TCP_FIN_WAIT_2  5
#define NS_TCP_CLOSING     6
#define NS_TCP_TIME_WAIT   7
#define NS_TCP_SYN_SENT    8
#define NS_TCP_CLOSE_WAIT  9
#define NS_TCP_LAST_ACK    10

/* ns_tcp_read / ns_tcp_write results besides a byte count */
#define NS_TCP_EOF   (-1)     /* peer sent FIN and every byte was read */
#define NS_TCP_RESET (-2)     /* RST, or the peer stopped ACKing */

/* ---- UDP port callback ---- */

#define NS_UDP_MAX_BINDINGS 4

typedef void (*ns_udp_callback)(const uint8_t *data, int len,
                                const uint8_t *src_ip, uint16_t src_port);

/* ---- Public API: init + poll ---- */

void     ns_init(EFI_SIMPLE_NETWORK_PROTOCOL *snp);
int      ns_init_snp(EFI_SIMPLE_NETWORK_PROTOCOL *snp);  /* 0 = up */

/* ns_snp.c: frames over a firmware SNP */
EFI_SIMPLE_NETWORK_PROTOCOL *ns_snp_find(void);
int      ns_snp_attach(EFI_SIMPLE_NETWORK_PROTOCOL *snp, uint8_t mac[6]);
void     ns_snp_tx(const uint8_t *dst_mac, uint16_t ethertype, const uint8_t *payload, int len);
int      ns_snp_rx(uint8_t *frame, int max, int *len);
int      ns_is_ready(void);      /* 1 after DHCP */
void     ns_get_ip(uint8_t *ip);  /* Copy our IP */
void     ns_get_mac(uint8_t *mac);
void     ns_poll(void);           /* Process the pending frames, then TCP timers */

/* ---- ARP ---- */

int      ns_arp_resolve(const uint8_t *ip, uint8_t *mac_out);
void     ns_arp_handle(const uint8_t *frame, int len);
void     ns_arp_learn(const uint8_t *ip, const uint8_t *mac);
void     ns_arp_dump(void);  /* Print ARP table for diagnostics */

/* ---- DHCP ---- */

int      ns_dhcp_run(void);  /* blocking: returns 0 on success */

/* ---- IP ---- */

int      ns_ip_send(const uint8_t *dst_ip, uint8_t protocol,
                    const uint8_t *payload, int len);
void     ns_ip_handle(const uint8_t *frame, int len);

/* ---- UDP ---- */

void     ns_udp_send(const uint8_t *dst_ip, uint16_t src_port,
                     uint16_t dst_port, const uint8_t *data, int len);
void     ns_udp_handle(const uint8_t *ip_payload, int len,
                       const uint8_t *src_ip);
int      ns_udp_bind(uint16_t port, ns_udp_callback cb);
void     ns_udp_unbind(uint16_t port);

/* ---- TCP ---- */

/* Server side: a fixed pool of NS_TCP_POOL connections shared by every
 * listener. The stack completes handshakes on its own (ns_poll), so a SYN
 * that lands while the application is busy waits in the backlog instead of
 * getting a RST. A SYN past the backlog or the pool is dropped: the client
 * resends it. */
int      ns_tcp_listen(uint16_t port, int backlog);  /* 0, or -1: table full */
void     ns_tcp_unlisten(uint16_t port);             /* RSTs its unaccepted conns */
ns_tcp_conn *ns_tcp_accept(uint16_t port);           /* non-blocking: NULL = none */
/* Non-blocking I/O: bytes moved, 0 = nothing yet / tx full, or NS_TCP_EOF / NS_TCP_RESET */
int      ns_tcp_read(ns_tcp_conn *conn, void *buf, int max_len);
int      ns_tcp_write(ns_tcp_conn *conn, const void *data, int len);
/* Blocking: queue every byte (polling while tx_buf is full): len, or -1 */
int      ns_tcp_send(ns_tcp_conn *conn, const void *data, int len);
/* Blocking: wait up to timeout_ms for data: bytes, 0 = EOF, -1 = timeout / reset */
int      ns_tcp_recv(ns_tcp_conn *conn, void *buf, int max_len,
                     int timeout_ms);
/* Pool connection: queue a FIN after the unsent data and return; the stack
 * frees the slot when the close completes. A connect()ed one waits up to 1 s. */
void     ns_tcp_close(ns_tcp_conn *conn);
void     ns_tcp_peer(const ns_tcp_conn *conn, uint8_t ip[4], uint16_t *port);
int      ns_tcp_unsent(const ns_tcp_conn *conn);     /* bytes not yet ACKed */
/* Active open (client side). One outbound connection at a time, separate
 * from the server's, so a fetch can run from inside an API request. */
int      ns_tcp_connect(const uint8_t *ip, uint16_t port, ns_tcp_conn *conn,
                        int timeout_ms);
/* Route in-order data into buf (cap bytes, len already filled) and tell the
 * peer the window that opens */
void     ns_tcp_set_sink(ns_tcp_conn *conn, void *buf, uint64_t cap,
                         uint64_t len);
void     ns_tcp_handle(const uint8_t *ip_payload, int len,
                       const uint8_t *src_ip);
void     ns_tcp_tick(void);       /* retransmits + timeouts; ns_poll runs it */
uint64_t ns_now_ms(void);         /* monotonic ms (TSC) */
uint32_t ns_entropy32(void);      /* TSC bits: ISNs, ephemeral ports */

/* ---- Internal: raw frame send ---- */

void     ns_raw_send(const uint8_t *dst_mac, uint16_t ethertype,
                     const uint8_t *payload, int len);

/* ---- Internal: access global state ---- */

ns_state *ns_get_state(void);

/* ---- Debug: frame counters + diagnostics ---- */

int      ns_poll_rx_count(void);  /* Total frames received by ns_poll() */
void     ns_tcp_diag(void);       /* Print TCP state for diagnostics */

#endif /* BOOTAI_NS_NET_H */
