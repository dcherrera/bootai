/*
 * rtl8111.h — Realtek RTL8111/8168 Ethernet driver public API for BootAI
 *
 * Phase 0: PCI probe, chip ID, reset, MAC read
 */

#pragma once

#include "../efi/efi.h"

/* Phase 0: find the NIC, reset it, read the MAC. EFI_NOT_FOUND if none. */
EFI_STATUS rtl8111_probe(void);

/* Status / MAC */
int  rtl8111_is_found(void);
void rtl8111_get_mac(uint8_t *mac);
void rtl8111_status_cmd(void);
