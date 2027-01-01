/*
 * rtl8111_ring.c — RX/TX descriptor rings and the polled data path
 *
 * Phase 1: 64-slot RX and TX rings (C+ descriptors, 2 KiB buffers, below
 * 4 GiB), data-path register setup, rx_poll, async transmit with reclaim,
 * stop. Reference: OpenBSD sys/dev/ic/re.c (re_init, re_rxeof, re_encap).
 */

#include "rtl8111_internal.h"

#define RTL_MIN_FRAME  60     /* without CRC */
#define RTL_MAX_FRAME  1518   /* without CRC, VLAN-tagged max */

/* Order plain buffer stores against the descriptor / doorbell stores */
#define rtl_barrier() __asm__ __volatile__("" ::: "memory")

/* ---- DMA memory (below 4 GiB, page-aligned: satisfies the 256 B ring rule) ---- */

static int rtl_dma_alloc(rtl8111_dma *dma, uint32_t size) {
    UINTN pages = (size + 4095) / 4096;
    uint64_t addr = 0xFFFFFFFF;
    if (gBS->AllocatePages(1 /* AllocateMaxAddress */, EfiLoaderData, pages, &addr) != EFI_SUCCESS)
        return -1;
    dma->paddr = addr;
    dma->vaddr = (void *)(uintptr_t)addr;
    dma->size = (uint32_t)(pages * 4096);
    uint8_t *p = (uint8_t *)dma->vaddr;
    for (uint32_t i = 0; i < dma->size; i++)
        p[i] = 0;
    return 0;
}

static void rtl_dma_free(rtl8111_dma *dma) {
    if (dma->vaddr) {
        gBS->FreePages(dma->paddr, dma->size / 4096);
        dma->vaddr = 0;
        dma->paddr = 0;
        dma->size = 0;
    }
}

static int rtl_rings_alloc(void) {
    rtl8111_dev *d = &g_rtl8111;
    if (d->rx.desc_dma.vaddr)
        return 0;   /* kept across stop / restart */
    if (rtl_dma_alloc(&d->rx.desc_dma, RTL8111_RX_COUNT * sizeof(rtl_desc)) ||
        rtl_dma_alloc(&d->rx.buf_dma, RTL8111_RX_COUNT * RTL8111_BUF_SIZE) ||
        rtl_dma_alloc(&d->tx.desc_dma, RTL8111_TX_COUNT * sizeof(rtl_desc)) ||
        rtl_dma_alloc(&d->tx.buf_dma, RTL8111_TX_COUNT * RTL8111_BUF_SIZE)) {
        rtl_dma_free(&d->rx.desc_dma);
        rtl_dma_free(&d->rx.buf_dma);
        rtl_dma_free(&d->tx.desc_dma);
        rtl_dma_free(&d->tx.buf_dma);
        return -1;
    }
    d->rx.descs = (rtl_desc *)d->rx.desc_dma.vaddr;
    d->tx.descs = (rtl_desc *)d->tx.desc_dma.vaddr;
    return 0;
}

static uint32_t rx_slot_cmd(uint32_t i) {
    uint32_t c = RTL_DESC_OWN | RTL8111_BUF_SIZE;
    if (i == RTL8111_RX_COUNT - 1) c |= RTL_DESC_EOR;
    return c;
}

/* ---- Start: rings + data-path registers (after reset and PHY start) ---- */

int rtl8111_rings_start(void) {
    rtl8111_dev *d = &g_rtl8111;
    if (rtl_rings_alloc() != 0)
        return -1;

    /* C+ command goes first, before the other data-path registers */
    rtl_wr16(RTL_CPCMD, d->chip.cpcmd);

    for (uint32_t i = 0; i < RTL8111_RX_COUNT; i++) {
        rtl_desc *r = &d->rx.descs[i];
        uint64_t a = d->rx.buf_dma.paddr + (uint64_t)i * RTL8111_BUF_SIZE;
        r->vlanctl = 0;
        r->addr_lo = (uint32_t)a;
        r->addr_hi = (uint32_t)(a >> 32);
        r->cmdstat = rx_slot_cmd(i);
    }
    for (uint32_t i = 0; i < RTL8111_TX_COUNT; i++) {
        rtl_desc *t = &d->tx.descs[i];
        t->cmdstat = 0;
        t->vlanctl = 0;
        t->addr_lo = 0;
        t->addr_hi = 0;
    }
    d->rx.cur = 0;
    d->tx.prod = d->tx.cons = d->tx.used = 0;
    rtl_barrier();

    rtl_wr32(RTL_RXDESC_HI, (uint32_t)(d->rx.desc_dma.paddr >> 32));
    rtl_wr32(RTL_RXDESC_LO, (uint32_t)d->rx.desc_dma.paddr);
    rtl_wr32(RTL_TXDESC_HI, (uint32_t)(d->tx.desc_dma.paddr >> 32));
    rtl_wr32(RTL_TXDESC_LO, (uint32_t)d->tx.desc_dma.paddr);
    if (d->chip.rxdv_gated)   /* 8168G: RX DMA stays gated off until this bit is cleared */
        rtl_wr32(RTL_MISC, rtl_rd32(RTL_MISC) & ~RTL_MISC_RXDV_GATE);

    /* own MAC + broadcast + all multicast (mDNS needs 224.0.0.251) */
    uint32_t txcfg = RTL_TXCFG_IFG_STD | RTL_TXCFG_DMA_UNLIM;
    uint32_t rxcfg = RTL_RXCFG_FIFO_NONE | RTL_RXCFG_DMA_UNLIM | d->chip.rxcfg_extra |
                     RTL_RXCFG_OWN | RTL_RXCFG_BCAST | RTL_RXCFG_MULTI;
    rtl_wr32(RTL_TXCFG, txcfg);
    rtl_wr8(RTL_ETTHR, 16);
    rtl_wr32(RTL_RXCFG, rxcfg);

    rtl_wr8(RTL_CMD, RTL_CMD_TX_EN | RTL_CMD_RX_EN);

    /* Again with TX/RX on: some 8168 revisions only latch the configs and the
     * receive filter once enabled (re(4) rewrites RXCFG here; Linux writes both
     * only after enabling). Harmless where the first write held. */
    rtl_wr32(RTL_TXCFG, txcfg);
    rtl_wr32(RTL_RXCFG, rxcfg);
    rtl_wr32(RTL_MAR0, 0xFFFFFFFF);
    rtl_wr32(RTL_MAR4, 0xFFFFFFFF);
    rtl_wr16(RTL_RXMAXSIZE, RTL8111_BUF_SIZE);
    if (d->chip.gig)
        rtl_wr8(RTL_CFG1, rtl_rd8(RTL_CFG1) | RTL_CFG1_DRVLOAD);

    rtl_wr16(RTL_IMR, 0);
    rtl_wr16(RTL_ISR, 0xFFFF);
    d->rings_up = 1;
    return 0;
}

/* ---- Stop: idle RX first so no frame lands in a buffer being reused.
 * Also used at probe on a chip someone else left running: the stop request
 * keeps TX/RX as found (never turns on an engine that was off). ---- */

void rtl8111_stop(void) {
    rtl8111_dev *d = &g_rtl8111;
    rtl_wr32(RTL_RXCFG, rtl_rd32(RTL_RXCFG) & ~RTL_RXCFG_ACCEPT_MASK);
    if (d->chip.rxdv_gated)   /* 8168G: gate RX DMA before stopping (rings_start opens it) */
        rtl_wr32(RTL_MISC, rtl_rd32(RTL_MISC) | RTL_MISC_RXDV_GATE);
    if (d->chip.gig) {
        uint8_t on = rtl_rd8(RTL_CMD) & (RTL_CMD_TX_EN | RTL_CMD_RX_EN);
        rtl_wr8(RTL_CMD, RTL_CMD_STOPREQ | on);
        for (int i = 0; i < 1000; i++) {
            if (rtl_rd32(RTL_TXCFG) & RTL_TXCFG_QUEUE_EMPTY)
                break;
            gBS->Stall(100);
        }
    } else {
        rtl_wr8(RTL_CMD, 0);
    }
    gBS->Stall(1000);
    rtl_wr16(RTL_IMR, 0);
    rtl_wr16(RTL_ISR, 0xFFFF);
    d->rings_up = 0;
}

/* ---- RX ---- */

int rtl8111_rx_poll(uint8_t *buf, int buf_size, int *frame_len) {
    rtl8111_dev *d = &g_rtl8111;
    if (!d->rings_up)
        return 0;

    /* Some chips ignore a doorbell while busy: re-kick a stuck TX now and then */
    if ((++d->polls & 1023) == 0 && d->tx.used > 0 &&
        (d->tx.descs[d->tx.cons].cmdstat & RTL_DESC_OWN))
        rtl_wr8(d->chip.txpoll, RTL_TXPOLL_NPQ);

    uint16_t isr = rtl_rd16(RTL_ISR);
    if (isr)
        rtl_wr16(RTL_ISR, isr);

    for (int n = 0; n < RTL8111_RX_COUNT; n++) {
        uint32_t i = d->rx.cur;
        rtl_desc *r = &d->rx.descs[i];
        uint32_t st = r->cmdstat;
        if (st & RTL_DESC_OWN)
            return 0;
        rtl_barrier();

        int len = (int)(st & d->chip.rx_len_mask);
        uint32_t err = st >> d->chip.rx_stat_shift;
        int got = 0;

        if ((st & (RTL_DESC_SOF | RTL_DESC_EOF)) != (RTL_DESC_SOF | RTL_DESC_EOF)) {
            d->cnt.rx_drop_frag++;           /* spans descriptors: not ours to rebuild */
        } else if ((err & RTL_RXD_ERRSUM) || len < 14 + RTL_ETHER_CRC_LEN) {
            d->cnt.rx_drop_err++;
        } else {
            len -= RTL_ETHER_CRC_LEN;
            if (len > buf_size) len = buf_size;
            const uint8_t *src = (const uint8_t *)d->rx.buf_dma.vaddr + (UINTN)i * RTL8111_BUF_SIZE;
            for (int k = 0; k < len; k++)
                buf[k] = src[k];
            *frame_len = len;
            d->cnt.rx_ok++;
            got = 1;
        }

        /* Give the slot back to the chip (buffer address is unchanged) */
        rtl_barrier();
        r->cmdstat = rx_slot_cmd(i);
        d->rx.cur = (i + 1) % RTL8111_RX_COUNT;
        if (got)
            return 1;
    }
    return 0;
}

/* ---- TX ---- */

void rtl8111_tx_reclaim(void) {
    rtl8111_tx_ring *t = &g_rtl8111.tx;
    while (t->used > 0) {
        uint32_t st = t->descs[t->cons].cmdstat;
        if (st & RTL_DESC_OWN)
            break;
        if (st & RTL_TXD_ERRSUM) g_rtl8111.cnt.tx_err++;
        else g_rtl8111.cnt.tx_ok++;
        t->cons = (t->cons + 1) % RTL8111_TX_COUNT;
        t->used--;
    }
}

int rtl8111_transmit(const uint8_t *frame, int len) {
    rtl8111_dev *d = &g_rtl8111;
    if (!d->rings_up || len < 14 || len > RTL_MAX_FRAME)
        return -1;

    rtl8111_tx_reclaim();
    if (d->tx.used == RTL8111_TX_COUNT) {
        d->cnt.tx_full++;
        return -1;
    }

    uint32_t i = d->tx.prod;
    uint8_t *dst = (uint8_t *)d->tx.buf_dma.vaddr + (UINTN)i * RTL8111_BUF_SIZE;
    int k = 0;
    for (; k < len; k++) dst[k] = frame[k];
    for (; k < RTL_MIN_FRAME; k++) dst[k] = 0;   /* pad short frames ourselves */

    rtl_desc *t = &d->tx.descs[i];
    uint64_t a = d->tx.buf_dma.paddr + (uint64_t)i * RTL8111_BUF_SIZE;
    t->vlanctl = 0;
    t->addr_lo = (uint32_t)a;
    t->addr_hi = (uint32_t)(a >> 32);
    uint32_t cmd = RTL_DESC_OWN | RTL_DESC_SOF | RTL_DESC_EOF | (uint32_t)k;
    if (i == RTL8111_TX_COUNT - 1) cmd |= RTL_DESC_EOR;
    rtl_barrier();
    t->cmdstat = cmd;

    d->tx.prod = (i + 1) % RTL8111_TX_COUNT;
    d->tx.used++;
    rtl_barrier();
    rtl_wr8(d->chip.txpoll, RTL_TXPOLL_NPQ);
    return 0;
}

int rtl8111_send(const uint8_t *dst_mac, uint16_t ethertype,
                 const uint8_t *payload, int payload_len) {
    uint8_t frame[RTL_MAX_FRAME];
    if (payload_len < 0 || 14 + payload_len > RTL_MAX_FRAME)
        return -1;
    for (int i = 0; i < 6; i++) frame[i] = dst_mac[i];
    for (int i = 0; i < 6; i++) frame[6 + i] = g_rtl8111.mac[i];
    frame[12] = (uint8_t)(ethertype >> 8);
    frame[13] = (uint8_t)ethertype;
    for (int i = 0; i < payload_len; i++) frame[14 + i] = payload[i];
    return rtl8111_transmit(frame, 14 + payload_len);
}

uint32_t rtl8111_tx_ok_count(void)   { return g_rtl8111.cnt.tx_ok; }
uint32_t rtl8111_tx_fail_count(void) { return g_rtl8111.cnt.tx_err + g_rtl8111.cnt.tx_full; }

int rtl8111_is_up(void) {
    if (!g_rtl8111_found || !g_rtl8111.rings_up)
        return 0;
    return rtl8111_link_check();
}

/* ---- Phase 2: ns_* stack wrappers (same names and conventions as e1000e) ---- */

int rtl8111_snp_is_installed(void) {
    return rtl8111_is_up();
}

void rtl8111_snp_get_mac(uint8_t *mac) {
    rtl8111_get_mac(mac);
}

int rtl8111_snp_direct_tx(const uint8_t *dst_mac, uint16_t ethertype,
                          const uint8_t *payload, int len) {
    return rtl8111_send(dst_mac, ethertype, payload, len);
}

int rtl8111_snp_direct_rx(uint8_t *buf, int buf_size, int *frame_len) {
    return rtl8111_rx_poll(buf, buf_size, frame_len) ? 0 : -1;
}
