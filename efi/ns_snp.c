/*
 * ns_snp.c — ns_* stack over a firmware EFI_SIMPLE_NETWORK_PROTOCOL
 *
 * Used when BootAI has no driver of its own for the NIC but the firmware
 * publishes an SNP for it: DUET's BiosSnp16 (SNP over the NIC option ROM's
 * UNDI on a legacy-BIOS board), or a UEFI board's UNDI driver with no IP
 * stack bound. Frames go through Transmit/Receive; nothing touches the NIC.
 */

#include "efi.h"
#include "ns_net.h"

extern EFI_GUID gEfiSimpleNetworkProtocolGuid;

#define SNP_BY_PROTOCOL 2   /* EFI_LOCATE_SEARCH_TYPE ByProtocol */

static EFI_SIMPLE_NETWORK_PROTOCOL *g_snp;
static uint8_t g_tx_buf[1518];
static int g_tx_busy;          /* g_tx_buf handed to Transmit, not yet recycled */

static void snp_memcpy(void *dst, const void *src, int n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n-- > 0) *d++ = *s++;
}

/* Bring the SNP to Initialized with unicast + broadcast receive. */
static int snp_bring_up(EFI_SIMPLE_NETWORK_PROTOCOL *snp) {
    EFI_STATUS st;
    if (!snp->Mode) return -1;
    if (snp->Mode->State == EFI_SIMPLE_NETWORK_STOPPED) {
        st = snp->Start(snp);
        if (st != EFI_SUCCESS) return -1;
    }
    if (snp->Mode->State == EFI_SIMPLE_NETWORK_STARTED) {
        st = snp->Initialize(snp, 0, 0);
        if (st != EFI_SUCCESS) return -1;
    }
    if (snp->Mode->State != EFI_SIMPLE_NETWORK_INITIALIZED) return -1;
    snp->ReceiveFilters(snp, EFI_SIMPLE_NETWORK_RECEIVE_UNICAST |
                             EFI_SIMPLE_NETWORK_RECEIVE_BROADCAST, 0, 0, 0, 0);
    return 0;
}

EFI_SIMPLE_NETWORK_PROTOCOL *ns_snp_find(void) {
    UINTN count = 0;
    EFI_HANDLE *handles = 0;
    EFI_SIMPLE_NETWORK_PROTOCOL *found = 0;

    if (gBS->LocateHandleBuffer(SNP_BY_PROTOCOL, &gEfiSimpleNetworkProtocolGuid,
                                0, &count, &handles) != EFI_SUCCESS)
        return 0;
    for (UINTN i = 0; i < count && !found; i++) {
        EFI_SIMPLE_NETWORK_PROTOCOL *snp = 0;
        if (gBS->HandleProtocol(handles[i], &gEfiSimpleNetworkProtocolGuid,
                                (void **)&snp) != EFI_SUCCESS || !snp || !snp->Mode)
            continue;
        if (snp->Mode->HwAddressSize != 6 || snp->Mode->MediaHeaderSize != 14)
            continue;   /* Ethernet only */
        found = snp;
    }
    gBS->FreePool(handles);
    return found;
}

int ns_snp_attach(EFI_SIMPLE_NETWORK_PROTOCOL *snp, uint8_t mac[6]) {
    if (!snp || snp_bring_up(snp) != 0) return -1;
    g_snp = snp;
    g_tx_busy = 0;
    snp_memcpy(mac, snp->Mode->CurrentAddress.Addr, 6);
    return 0;
}

/* Recycle the TX buffer: SNP owns it until GetStatus hands it back. */
static int snp_tx_reclaim(void) {
    for (int tries = 0; g_tx_busy && tries < 1000; tries++) {
        uint32_t irq = 0;
        void *done = 0;
        if (g_snp->GetStatus(g_snp, &irq, &done) != EFI_SUCCESS) return -1;
        if (done == (void *)g_tx_buf) g_tx_busy = 0;
        else if (!done) gBS->Stall(10);
    }
    return g_tx_busy ? -1 : 0;
}

void ns_snp_tx(const uint8_t *dst_mac, uint16_t ethertype,
               const uint8_t *payload, int len) {
    if (!g_snp || len < 0 || len > (int)sizeof(g_tx_buf) - 14) return;
    if (snp_tx_reclaim() != 0) return;
    snp_memcpy(g_tx_buf, dst_mac, 6);
    snp_memcpy(g_tx_buf + 6, g_snp->Mode->CurrentAddress.Addr, 6);
    g_tx_buf[12] = (uint8_t)(ethertype >> 8);
    g_tx_buf[13] = (uint8_t)ethertype;
    snp_memcpy(g_tx_buf + 14, payload, len);
    int n = 14 + len;
    if (n < 60) {                       /* pad to the Ethernet minimum */
        for (int i = n; i < 60; i++) g_tx_buf[i] = 0;
        n = 60;
    }
    if (g_snp->Transmit(g_snp, 0, (UINTN)n, g_tx_buf, 0, 0, 0) == EFI_SUCCESS)
        g_tx_busy = 1;
}

int ns_snp_rx(uint8_t *frame, int max, int *len) {
    UINTN size = (UINTN)max;
    if (!g_snp) return -1;
    EFI_STATUS st = g_snp->Receive(g_snp, 0, &size, frame, 0, 0, 0);
    if (st != EFI_SUCCESS) return -1;
    *len = (int)size;
    return 0;
}
