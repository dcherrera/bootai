/*
 * rtl8111.h — Realtek RTL8111/8168 Ethernet driver public API for BootAI
 *
 * Phase 0: PCI probe, chip ID, reset, MAC read
 * Phase 1: PHY + link, RX/TX descriptor rings, polled data path
 */

#pragma once

#include "../efi/efi.h"

/* Phase 0: find the NIC, reset it, read the MAC. EFI_NOT_FOUND if none. */
EFI_STATUS rtl8111_probe(void);

/* Status / MAC */
int  rtl8111_is_found(void);
void rtl8111_get_mac(uint8_t *mac);
void rtl8111_status_cmd(void);

/* Phase 1: data path (polled). rx_poll: 1 = frame copied, 0 = none */
int  rtl8111_is_up(void);
int  rtl8111_rx_poll(uint8_t *buf, int buf_size, int *frame_len);
int  rtl8111_transmit(const uint8_t *frame, int len);
int  rtl8111_send(const uint8_t *dst_mac, uint16_t ethertype,
                  const uint8_t *payload, int payload_len);
uint32_t rtl8111_tx_ok_count(void);
uint32_t rtl8111_tx_fail_count(void);

/* Phase 1: REPL commands */
void rtl8111_poll_cmd(void);
void rtl8111_arp_cmd(void);
void rtl8111_dump_cmd(void);
