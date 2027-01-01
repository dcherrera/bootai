/*
 * test_ns_snp.c — host test: efi/ns_snp.c (the ns_* stack over a firmware
 * SNP) against a fake EFI_SIMPLE_NETWORK_PROTOCOL.
 *
 *   find:    skips non-Ethernet SNPs, picks the Ethernet one
 *   attach:  Stopped -> Start -> Initialize, filters unicast + broadcast, MAC
 *   tx:      frame = dst | our MAC | ethertype | payload, padded to 60 bytes
 *   tx:      the buffer is not reused until GetStatus hands it back
 *   rx:      a queued frame comes back; an empty queue is "nothing"
 */

#include "efi/efi.h"
#include "efi/ns_net.h"

#include <stdio.h>
#include <string.h>

EFI_BOOT_SERVICES *gBS;
EFI_GUID gEfiSimpleNetworkProtocolGuid = { 0xA19832B9, 0xAC25, 0x11D3,
    { 0x9A, 0x2D, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D } };

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

/* ---- fake SNPs: [0] is not Ethernet, [1] is ---- */
static EFI_SIMPLE_NETWORK_PROTOCOL snp[2];
static EFI_SIMPLE_NETWORK_MODE mode[2];
static int starts, inits;
static uint32_t filters;
static uint8_t tx_frame[1600];
static UINTN tx_len;
static int tx_count;
static void *tx_pending;        /* buffer the fake still owns */
static int recycle_after;       /* GetStatus calls before it hands the buffer back */
static uint8_t rx_frame[64];
static UINTN rx_len;

static EFI_STATUS EFIAPI f_start(EFI_SIMPLE_NETWORK_PROTOCOL *s) {
    starts++; s->Mode->State = EFI_SIMPLE_NETWORK_STARTED; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI f_init(EFI_SIMPLE_NETWORK_PROTOCOL *s, UINTN a, UINTN b) {
    (void)a; (void)b; inits++; s->Mode->State = EFI_SIMPLE_NETWORK_INITIALIZED; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI f_filters(EFI_SIMPLE_NETWORK_PROTOCOL *s, uint32_t en, uint32_t dis,
                                   BOOLEAN r, UINTN n, EFI_MAC_ADDRESS *m) {
    (void)s; (void)dis; (void)r; (void)n; (void)m; filters = en; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI f_status(EFI_SIMPLE_NETWORK_PROTOCOL *s, uint32_t *irq, void **txb) {
    (void)s; *irq = 0;
    if (txb) {
        *txb = 0;
        if (tx_pending && recycle_after-- <= 0) { *txb = tx_pending; tx_pending = 0; }
    }
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI f_tx(EFI_SIMPLE_NETWORK_PROTOCOL *s, UINTN hs, UINTN bs, void *buf,
                              EFI_MAC_ADDRESS *src, EFI_MAC_ADDRESS *dst, uint16_t *proto) {
    (void)s; (void)src; (void)dst; (void)proto;
    if (hs != 0 || tx_pending) return EFI_DEVICE_ERROR;   /* reuse before recycle = bug */
    memcpy(tx_frame, buf, bs); tx_len = bs; tx_count++; tx_pending = buf;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI f_rx(EFI_SIMPLE_NETWORK_PROTOCOL *s, UINTN *hs, UINTN *bs, void *buf,
                              EFI_MAC_ADDRESS *src, EFI_MAC_ADDRESS *dst, uint16_t *proto) {
    (void)s; (void)hs; (void)src; (void)dst; (void)proto;
    if (!rx_len) return EFI_NOT_READY;
    if (*bs < rx_len) return EFI_BUFFER_TOO_SMALL;
    memcpy(buf, rx_frame, rx_len); *bs = rx_len; rx_len = 0;
    return EFI_SUCCESS;
}

/* ---- fake boot services ---- */
static EFI_HANDLE handles_buf[2] = { (EFI_HANDLE)1, (EFI_HANDLE)2 };
static EFI_STATUS EFIAPI f_locate(int t, EFI_GUID *g, void *k, UINTN *n, EFI_HANDLE **b) {
    (void)t; (void)g; (void)k; *n = 2; *b = handles_buf; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI f_handle(EFI_HANDLE h, EFI_GUID *g, void **i) {
    (void)g; *i = &snp[(UINTN)h - 1]; return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI f_free(void *p) { (void)p; return EFI_SUCCESS; }
static EFI_STATUS EFIAPI f_stall(UINTN us) { (void)us; return EFI_SUCCESS; }

int main(void) {
    static EFI_BOOT_SERVICES bs;
    bs.LocateHandleBuffer = f_locate;
    bs.HandleProtocol = f_handle;
    bs.FreePool = f_free;
    bs.Stall = f_stall;
    gBS = &bs;

    for (int i = 0; i < 2; i++) {
        snp[i].Start = f_start; snp[i].Initialize = f_init; snp[i].ReceiveFilters = f_filters;
        snp[i].GetStatus = f_status; snp[i].Transmit = f_tx; snp[i].Receive = f_rx;
        snp[i].Mode = &mode[i];
        mode[i].State = EFI_SIMPLE_NETWORK_STOPPED;
        mode[i].HwAddressSize = 6; mode[i].MediaHeaderSize = 14;
    }
    mode[0].MediaHeaderSize = 0;          /* not Ethernet: must be skipped */
    const uint8_t mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    memcpy(mode[1].CurrentAddress.Addr, mac, 6);

    EFI_SIMPLE_NETWORK_PROTOCOL *found = ns_snp_find();
    CHECK(found == &snp[1], "find picks the Ethernet SNP, skips the other");

    uint8_t got_mac[6] = { 0 };
    CHECK(ns_snp_attach(found, got_mac) == 0, "attach succeeds");
    CHECK(starts == 1 && inits == 1, "attach runs Start then Initialize once");
    CHECK(filters == (EFI_SIMPLE_NETWORK_RECEIVE_UNICAST | EFI_SIMPLE_NETWORK_RECEIVE_BROADCAST),
          "attach enables unicast + broadcast receive");
    CHECK(memcmp(got_mac, mac, 6) == 0, "attach returns the SNP's MAC");

    const uint8_t dst[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    const uint8_t payload[3] = { 0xaa, 0xbb, 0xcc };
    ns_snp_tx(dst, 0x0806, payload, 3);
    CHECK(tx_count == 1 && tx_len == 60, "short frame padded to 60 bytes");
    CHECK(memcmp(tx_frame, dst, 6) == 0 && memcmp(tx_frame + 6, mac, 6) == 0,
          "frame has dst then our MAC");
    CHECK(tx_frame[12] == 0x08 && tx_frame[13] == 0x06 && tx_frame[14] == 0xaa &&
          tx_frame[16] == 0xcc && tx_frame[17] == 0 && tx_frame[59] == 0,
          "ethertype, payload, zero padding");

    recycle_after = 3;                    /* buffer comes back on the 4th GetStatus */
    ns_snp_tx(dst, 0x0800, payload, 3);
    CHECK(tx_count == 2, "second send waits for the buffer, then goes out");

    uint8_t big[1600] = { 0 };
    ns_snp_tx(dst, 0x0800, big, 1505);    /* 14 + 1505 > 1518 */
    CHECK(tx_count == 2, "oversized payload refused");

    uint8_t frame[1518];
    int len = 0;
    CHECK(ns_snp_rx(frame, sizeof frame, &len) != 0, "empty receive queue = nothing");
    memset(rx_frame, 0x5a, 42); rx_len = 42;
    CHECK(ns_snp_rx(frame, sizeof frame, &len) == 0 && len == 42 && frame[41] == 0x5a,
          "queued frame received");

    printf(fails ? "FAIL\n" : "PASS\n");
    return fails ? 1 : 0;
}
