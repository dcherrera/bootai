/*
 * ns_net.c — Custom network stack: init, frame dispatch, raw TX
 *
 * Phase 5c: Core of the custom network stack. Uses direct IWN data
 * path functions (iwn_snp_direct_tx/rx) instead of the SNP protocol
 * function pointer table, which hangs on Dell E6510 firmware.
 */

#include "ns_net.h"

/* ---- Freestanding helpers ---- */

static void ns_memset(void *dst, int val, int n) {
    uint8_t *d = (uint8_t *)dst;
    while (n-- > 0) *d++ = (uint8_t)val;
}

static void ns_memcpy(void *dst, const void *src, int n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n-- > 0) *d++ = *s++;
}

/* ---- Global state ---- */

static ns_state g_ns;

ns_state *ns_get_state(void) { return &g_ns; }

/* ---- Init ---- */

static void ns_print_mac(void);

void ns_init(EFI_SIMPLE_NETWORK_PROTOCOL *snp) {
    ns_memset(&g_ns, 0, sizeof(g_ns));
    g_ns.snp = snp;

    /* Detect driver: wired before WiFi (e1000e > rtl8111 > IWN) */
    if (e1000e_snp_is_installed()) {
        g_ns.driver = NS_DRIVER_E1000E;
        e1000e_snp_get_mac(g_ns.mac);
    } else if (rtl8111_snp_is_installed()) {
        g_ns.driver = NS_DRIVER_RTL8111;
        rtl8111_snp_get_mac(g_ns.mac);
    } else {
        g_ns.driver = NS_DRIVER_IWN;
        iwn_snp_get_mac(g_ns.mac);
    }

    ns_print_mac();
}

static void ns_print_mac(void) {
    efi_print_ascii("  ns: init MAC ");
    for (int i = 0; i < 6; i++) {
        uint8_t b = g_ns.mac[i];
        char hex[3];
        hex[0] = "0123456789ABCDEF"[b >> 4];
        hex[1] = "0123456789ABCDEF"[b & 0xF];
        hex[2] = 0;
        efi_print_ascii(hex);
        if (i < 5) efi_print_ascii(":");
    }
    efi_print_ascii("\r\n");
}

int ns_init_snp(EFI_SIMPLE_NETWORK_PROTOCOL *snp) {
    ns_memset(&g_ns, 0, sizeof(g_ns));
    if (ns_snp_attach(snp, g_ns.mac) != 0) return -1;
    g_ns.snp = snp;
    g_ns.driver = NS_DRIVER_SNP;
    ns_print_mac();
    return 0;
}

int ns_is_ready(void) {
    return g_ns.ip_ready;
}

void ns_get_ip(uint8_t *ip) {
    ns_memcpy(ip, g_ns.ip, 4);
}

void ns_get_mac(uint8_t *mac) {
    ns_memcpy(mac, g_ns.mac, 6);
}

/* ---- Raw frame send ---- */

#ifdef BA_NET_FAULT_DROP_TX
/* Test builds only (make NET_FAULT_DROP_TX=N): the first N frames of the boot
 * are lost, like a peer port that does not forward yet after a link reset. */
static int g_fault_dropped;
#endif

void ns_raw_send(const uint8_t *dst_mac, uint16_t ethertype,
                 const uint8_t *payload, int len) {
#ifdef BA_NET_FAULT_DROP_TX
    if (g_fault_dropped < BA_NET_FAULT_DROP_TX) {
        if (g_fault_dropped++ == 0)
            efi_print_ascii("  ns: TEST BUILD drops the first TX frames (NET_FAULT_DROP_TX)\r\n");
        return;
    }
#endif
    if (g_ns.driver == NS_DRIVER_E1000E)
        e1000e_snp_direct_tx(dst_mac, ethertype, payload, len);
    else if (g_ns.driver == NS_DRIVER_RTL8111)
        rtl8111_snp_direct_tx(dst_mac, ethertype, payload, len);
    else if (g_ns.driver == NS_DRIVER_IWN)
        iwn_snp_direct_tx(dst_mac, ethertype, payload, len);
    else if (g_ns.driver == NS_DRIVER_SNP)
        ns_snp_tx(dst_mac, ethertype, payload, len);
}

/* ---- Clock + entropy (TSC) ---- */

static inline uint64_t ns_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t g_tsc_per_ms;
static uint64_t g_tsc_base;

/* Calibrated once against Stall (10 ms) */
uint64_t ns_now_ms(void) {
    if (!g_tsc_per_ms) {
        uint64_t t0 = ns_rdtsc();
        gBS->Stall(10000);
        uint64_t dt = ns_rdtsc() - t0;
        g_tsc_per_ms = dt / 10 ? dt / 10 : 1;
        g_tsc_base = t0;
    }
    return (ns_rdtsc() - g_tsc_base) / g_tsc_per_ms + 1;
}

uint32_t ns_entropy32(void) {
    uint64_t t = ns_rdtsc();
    return (uint32_t)t ^ (uint32_t)(t >> 32);
}

/* ---- Frame receive + dispatch ---- */

static int g_ns_rx_count = 0;

int ns_poll_rx_count(void) { return g_ns_rx_count; }

/* One pending frame: 1 if there was one */
static int ns_poll_one(void) {
    uint8_t frame[1518];
    int frame_len = 0;
    int ret;

    if (g_ns.driver == NS_DRIVER_E1000E)
        ret = e1000e_snp_direct_rx(frame, (int)sizeof(frame), &frame_len);
    else if (g_ns.driver == NS_DRIVER_RTL8111)
        ret = rtl8111_snp_direct_rx(frame, (int)sizeof(frame), &frame_len);
    else if (g_ns.driver == NS_DRIVER_IWN)
        ret = iwn_snp_direct_rx(frame, (int)sizeof(frame), &frame_len);
    else if (g_ns.driver == NS_DRIVER_SNP)
        ret = ns_snp_rx(frame, (int)sizeof(frame), &frame_len);
    else
        return 0;

    if (ret != 0) return 0;

    if (frame_len < 14) return 1;

    g_ns_rx_count++;

    /* Parse EtherType at offset 12-13 */
    uint16_t ethertype = ((uint16_t)frame[12] << 8) | frame[13];

    switch (ethertype) {
    case 0x0806:  /* ARP */
        ns_arp_handle(frame, frame_len);
        break;
    case 0x0800:  /* IPv4 */
        /* Learn source MAC→IP from every IPv4 frame (not just ARP).
         * This keeps the ARP table fresh and prevents eviction of
         * active TCP peers by other devices' ARP broadcasts. */
        if (frame_len >= 14 + 20) {
            const uint8_t *src_mac = frame + 6;        /* Ethernet src MAC */
            const uint8_t *src_ip  = frame + 14 + 12;  /* IPv4 src IP */
            ns_arp_learn(src_ip, src_mac);
        }
        ns_ip_handle(frame, frame_len);
        break;
    default:
        break;
    }
    return 1;
}

/* Every pending frame (up to the RX ring's depth), then the TCP timers.
 * Nested calls (ARP resolve from inside a handler) only take frames. */
void ns_poll(void) {
    static int depth;
    depth++;
    for (int i = 0; i < 64 && ns_poll_one(); i++)
        ;
    if (depth == 1 && g_ns.ip_ready) ns_tcp_tick();
    depth--;
}
