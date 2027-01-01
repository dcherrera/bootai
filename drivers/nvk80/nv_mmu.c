/*
 * nv_mmu.c — the GPU's virtual memory (GK104-class MMU): page directory, 4 KB page tables, the
 * instance block's VM pointer, TLB invalidate
 *
 * Formats as nouveau's nvkm/subdev/mmu/vmmgf100.c and vmmgk104.c (MIT, see NOTICE) use them, with
 * 128 KB big pages (0x100c80 bit 0 clear, nouveau's gk110 default; fb/gf100.c gf100_fb_init_page):
 *
 *   VA [39:27] PDE (8 bytes): low word = big-page table (unused here, 0 = none),
 *                             high word = small-page table >> 8 | target (1 = VRAM)
 *   VA [26:12] PTE (8 bytes): low word = PA >> 8 | valid (bit 0) | priv (1) | read-only (2),
 *                             high word = target << 1 (0 = VRAM) | kind << 4 (0 = pitch)
 *   instance block + 0x200: PD address | target, + 0x208: VA limit - 1
 *   TLB: wait 0x100c80[23:16] (free slots), 0x100cb8 = PD >> 12 << 4 | target,
 *        0x100cbc = 0x80000000 | PAGE_ALL (1) [| HUB_ONLY (4) for the BAR1 VM], wait 0x100c80[15]
 *
 * Only small pages are used. The PD is one 4 KB page (512 PDEs, 64 GB of VA; the VA limit keeps
 * the MMU inside it). Every table lives in the VRAM arena (nv_mem.c).
 *
 * That code's notice (Copyright 2017 Red Hat Inc.):
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include "nv_internal.h"

#define PDE_SHIFT   27
#define SPT_ENTRIES (1u << (PDE_SHIFT - 12))   /* 32768 PTEs: 256 KB per small-page table */
#define TLB_PDB     0x100cb8
#define TLB_TRIGGER 0x100cbc

int nv_mmu_reg(uint32_t off) {
    return off == NV_MMU_CTRL || off == TLB_PDB || off == TLB_TRIGGER || off == NV_LTC_LPG;
}

/* 128 KB big pages (nouveau gk110), before any table is built; 0 ok */
int nv_mmu_init(const nv_gpu *g) {
    uint32_t c = nv_rd32(g, NV_MMU_CTRL), l = nv_rd32(g, NV_LTC_LPG);
    if (nv_pri_err(c) || nv_pri_err(l)) return -1;
    if (nv_wr32(g, NV_MMU_CTRL, c & ~1u) || nv_wr32(g, NV_LTC_LPG, l | 2u)) return -1;
    return (nv_rd32(g, NV_MMU_CTRL) & 1u) ? -1 : 0;
}

int nv_vm_new(const nv_gpu *g, nv_vm *vm, uint64_t limit) {
    for (uint32_t i = 0; i < sizeof(*vm); i++) ((uint8_t *)vm)[i] = 0;
    if (!limit || limit > ((uint64_t)NV_VM_PDES << PDE_SHIFT)) return -1;
    vm->limit = limit;
    vm->pd = nv_vram_alloc(g, 0x1000, 0x1000);
    return vm->pd ? 0 : -1;
}

static uint64_t pte_addr(const nv_vm *vm, uint64_t va) {
    return vm->spt[va >> PDE_SHIFT] + ((va >> 12) & (SPT_ENTRIES - 1)) * 8u;
}

/* Map [va, va+bytes) to VRAM [pa, ...), 4 KB pages; flags NV_MAP_PRIV / NV_MAP_RO. 0 ok */
int nv_vm_map(const nv_gpu *g, nv_vm *vm, uint64_t va, uint64_t pa, uint64_t bytes, uint32_t flags) {
    if ((va | pa | bytes) & 0xFFFu || !bytes || va + bytes > vm->limit || va + bytes < va) return -1;
    for (uint64_t o = 0; o < bytes; o += 0x1000u) {
        uint32_t pdei = (uint32_t)((va + o) >> PDE_SHIFT);
        if (!vm->spt[pdei]) {
            uint64_t spt = nv_vram_alloc(g, SPT_ENTRIES * 8u, 0x1000);
            if (!spt) return -1;
            vm->spt[pdei] = spt;
            nv_vram_wr32(g, vm->pd + pdei * 8u, 0);                          /* no big-page table */
            nv_vram_wr32(g, vm->pd + pdei * 8u + 4, (uint32_t)(spt >> 8) | 1u);   /* SPT in VRAM */
        }
        uint64_t p = pa + o;
        nv_vram_wr32(g, pte_addr(vm, va + o), (uint32_t)(p >> 8) | 1u | (flags & (NV_MAP_PRIV | NV_MAP_RO)));
        nv_vram_wr32(g, pte_addr(vm, va + o) + 4, 0);                        /* VRAM, kind 0 */
    }
    return 0;
}

/* The walk the MMU does, over what VRAM holds now (read back, not our copy). 0 ok, *pa set;
 * -1 VA past the limit, -2 PDE has no VRAM small-page table, -3 PTE not valid or not VRAM. */
int nv_vm_walk(const nv_gpu *g, const nv_vm *vm, uint64_t va, uint64_t *pa, uint32_t *pte_lo) {
    if (va >= vm->limit) return -1;
    uint32_t pdei = (uint32_t)(va >> PDE_SHIFT);
    uint32_t hi = nv_vram_rd32(g, vm->pd + pdei * 8u + 4);
    if ((hi & 3u) != 1u) return -2;
    uint64_t spt = (uint64_t)(hi & ~0xFu) << 8;
    uint64_t e = spt + ((va >> 12) & (SPT_ENTRIES - 1)) * 8u;
    uint32_t lo = nv_vram_rd32(g, e), ph = nv_vram_rd32(g, e + 4);
    if (pte_lo) *pte_lo = lo;
    if (!(lo & 1u) || (ph & 6u)) return -3;
    *pa = ((uint64_t)(lo & ~0xFu) << 8) | (va & 0xFFFu);
    return 0;
}

/* Point an instance block at the VM (nouveau gf100_vmm_join): PD in VRAM, limit - 1 */
void nv_vm_join(const nv_gpu *g, const nv_vm *vm, uint64_t inst) {
    nv_vram_wr32(g, inst + 0x200, (uint32_t)vm->pd);
    nv_vram_wr32(g, inst + 0x204, (uint32_t)(vm->pd >> 32));
    nv_vram_wr32(g, inst + 0x208, (uint32_t)(vm->limit - 1));
    nv_vram_wr32(g, inst + 0x20c, (uint32_t)((vm->limit - 1) >> 32));
}

static int wait_bits(const nv_gpu *g, uint32_t off, uint32_t mask, uint32_t us) {
    for (uint32_t t = 0; t < us; t += 10) {
        if (nv_rd32(g, off) & mask) return 0;
        nv_stall_us(10);
    }
    return -1;
}

/* Flush host writes, then drop the MMU's cached translations for this VM (nouveau
 * gf100_vmm_invalidate). hub_only for the BAR1 VM. 0 ok, -1 a write refused, -2 a wait timed out. */
int nv_vm_flush(const nv_gpu *g, const nv_vm *vm, int hub_only) {
    if (nv_bar_flush(g) != 0) return -2;
    if (wait_bits(g, NV_MMU_CTRL, 0x00ff0000u, 2000000) != 0) return -2;
    if (nv_wr32(g, TLB_PDB, (uint32_t)((vm->pd >> 12) << 4))) return -1;
    if (nv_wr32(g, TLB_TRIGGER, 0x80000000u | 1u | (hub_only ? 4u : 0u))) return -1;
    return wait_bits(g, NV_MMU_CTRL, 0x00008000u, 2000000) ? -2 : 0;
}
