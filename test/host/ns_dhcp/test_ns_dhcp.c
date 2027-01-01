/*
 * test_ns_dhcp.c — host test: efi/ns_dhcp.c against a scripted DHCP server,
 * a fake UDP/raw layer and a fake clock (Stall moves it)
 *
 *   make test-ns-dhcp
 *
 *   clean:     nothing lost: one DISCOVER, one REQUEST, lease
 *   lost1:     the first DISCOVER is lost (a peer port not forwarding yet after
 *              our link reset): sent again 2-3 s later, same xid, lease
 *   lost3:     three lost: the fourth try gets the lease
 *   late:      the OFFER to the first DISCOVER arrives 3.1 s later, in the second wait
 *   reqlost:   the first REQUEST is lost: sent again, lease
 *   silent:    no server: four DISCOVERs over 30-34 s, then failure, no REQUEST
 */

#include "efi/efi.h"
#include "efi/ns_net.h"

#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

/* ---- fakes: clock, boot services, printing, iwn debug hooks ---- */

EFI_BOOT_SERVICES *gBS;
static EFI_BOOT_SERVICES fake_bs;
static uint64_t now_us;

static EFI_STATUS EFIAPI f_stall(UINTN us) { now_us += us; return EFI_SUCCESS; }
uint32_t ns_entropy32(void) { return (uint32_t)(now_us / 1000) * 2654435761u; }
void efi_print_ascii(const char *s) { (void)s; }
void iwn_rx_set_debug(int on) { (void)on; }
void iwn_rx_print_debug(void) {}
void iwn_snp_debug_state(void) {}

static ns_state g_st = { .mac = { 0x00, 0x55, 0x59, 0x68, 0x0a, 0x47 } };
ns_state *ns_get_state(void) { return &g_st; }

/* ---- port 68 binding ---- */

static ns_udp_callback bound_cb;
int ns_udp_bind(uint16_t port, ns_udp_callback cb) { if (port == 68) bound_cb = cb; return 0; }
void ns_udp_unbind(uint16_t port) { if (port == 68) bound_cb = 0; }

/* ---- the server: records what we send, answers after a delay unless told to drop ---- */

typedef struct { uint8_t type; uint32_t xid; uint64_t at_ms; } sent_msg;

static sent_msg sent[32];
static int n_sent;

static int count_sent(uint8_t type) {
    int n = 0;
    for (int i = 0; i < n_sent; i++) n += sent[i].type == type;
    return n;
}
static int drop_discover, drop_request;   /* lose the next N of each */
static int server_on;
static int offer_delay_ms;
static int only_first;                    /* answer the first DISCOVER only */

static uint8_t reply[300];
static int reply_len;
static uint64_t reply_due_us;   /* 0 = nothing pending */
static int delivered;

static void build_reply(uint32_t xid, uint8_t type) {
    memset(reply, 0, sizeof(reply));
    reply[0] = 2;                                  /* BOOTREPLY */
    reply[4] = (uint8_t)(xid >> 24); reply[5] = (uint8_t)(xid >> 16);
    reply[6] = (uint8_t)(xid >> 8);  reply[7] = (uint8_t)xid;
    reply[16] = 10; reply[17] = 10; reply[18] = 0; reply[19] = 13;   /* yiaddr */
    reply[236] = 0x63; reply[237] = 0x82; reply[238] = 0x53; reply[239] = 0x63;
    int p = 240;
    reply[p++] = 53; reply[p++] = 1; reply[p++] = type;
    reply[p++] = 54; reply[p++] = 4; reply[p++] = 10; reply[p++] = 10; reply[p++] = 0; reply[p++] = 1;
    reply[p++] = 1;  reply[p++] = 4; reply[p++] = 255; reply[p++] = 255; reply[p++] = 255; reply[p++] = 0;
    reply[p++] = 255;
    reply_len = p;
}

void ns_raw_send(const uint8_t *dst, uint16_t et, const uint8_t *pkt, int len) {
    (void)dst;
    if (et != 0x0800 || len < 28 + 243) return;
    const uint8_t *d = pkt + 28;                   /* past IPv4 + UDP */
    uint32_t xid = (uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | d[7];
    uint8_t type = d[242];                         /* option 53 is first */
    if (n_sent < 32) sent[n_sent++] = (sent_msg){ type, xid, now_us / 1000 };
    if (!server_on) return;
    if (type == 1 && drop_discover > 0) { drop_discover--; return; }
    if (type == 1 && only_first && count_sent(1) > 1) return;
    if (type == 3 && drop_request > 0) { drop_request--; return; }
    build_reply(xid, type == 1 ? 2 : 5);
    reply_due_us = now_us + (uint64_t)(type == 1 ? offer_delay_ms : 1) * 1000 + 1;
}

void ns_poll(void) {
    if (reply_due_us && now_us >= reply_due_us) {
        reply_due_us = 0;
        delivered++;
        uint8_t src[4] = { 10, 10, 0, 1 };
        if (bound_cb) bound_cb(reply, reply_len, src, 67);
    }
}
int ns_poll_rx_count(void) { return delivered; }

/* ---- runs ---- */

static int run(int on, int lose_disc, int lose_req, int delay_ms) {
    n_sent = 0; delivered = 0; reply_due_us = 0; now_us = 1000000;
    only_first = 0; server_on = on; drop_discover = lose_disc; drop_request = lose_req; offer_delay_ms = delay_ms;
    memset(&g_st.ip, 0, 4);
    g_st.ip_ready = 0;
    return ns_dhcp_run();
}

static int late_run(void) {
    n_sent = 0; delivered = 0; reply_due_us = 0; now_us = 1000000;
    server_on = 1; drop_discover = 0; drop_request = 0; offer_delay_ms = 3100; only_first = 1;
    memset(&g_st.ip, 0, 4);
    g_st.ip_ready = 0;
    return ns_dhcp_run();
}

static int leased(void) {
    return g_st.ip_ready && g_st.ip[0] == 10 && g_st.ip[1] == 10 && g_st.ip[2] == 0 && g_st.ip[3] == 13;
}

int main(void) {
    fake_bs.Stall = f_stall;
    gBS = &fake_bs;

    CHECK(run(1, 0, 0, 5) == 0 && leased(), "clean: lease");
    CHECK(count_sent(1) == 1 && count_sent(3) == 1, "clean: one DISCOVER, one REQUEST");

    CHECK(run(1, 1, 0, 5) == 0 && leased(), "lost1: lease after a lost DISCOVER");
    CHECK(count_sent(1) == 2, "lost1: DISCOVER sent twice");
    CHECK(n_sent >= 2 && sent[1].at_ms - sent[0].at_ms >= 2000 && sent[1].at_ms - sent[0].at_ms < 3100,
          "lost1: second DISCOVER 2-3 s after the first");
    CHECK(n_sent >= 2 && sent[0].xid == sent[1].xid, "lost1: same xid on the retransmission");

    CHECK(run(1, 3, 0, 5) == 0 && leased() && count_sent(1) == 4, "lost3: lease on the fourth DISCOVER");

    CHECK(late_run() == 0 && leased(), "late: the first DISCOVER's OFFER, arriving in the second wait, counts");
    CHECK(count_sent(1) == 2 && count_sent(3) == 1, "late: two DISCOVERs, one REQUEST");

    CHECK(run(1, 0, 1, 5) == 0 && leased() && count_sent(3) == 2, "reqlost: REQUEST sent again, lease");

    uint64_t t0 = 1000000 / 1000;
    CHECK(run(0, 0, 0, 0) != 0 && !g_st.ip_ready, "silent: no lease, failure returned");
    uint64_t took = now_us / 1000 - t0;
    CHECK(count_sent(1) == 4 && count_sent(3) == 0, "silent: four DISCOVERs, no REQUEST");
    CHECK(took >= 30000 && took <= 34100, "silent: gives up after 30-34 s");

    printf(fails ? "ns_dhcp: %d FAILED\n" : "ns_dhcp: all passed\n", fails);
    return fails ? 1 : 0;
}
