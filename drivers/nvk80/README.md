# nvk80

A bare-metal driver for NVIDIA Tesla K80 (GK210) dies. Self-contained: it includes nothing of the
program that hosts it; the host implements `nvk80_platform.h` (config space, MMIO reads, delays,
the firmware's PCI view, memory, output, SHA-256) and calls `nv_cmd()` (`nvk80.h`).

Phase 0 (this code) probes: PCI tree, BARs and bridge windows, BAR sizing, placing BAR0 when the
firmware left it unassigned, chip id, straps, POST state, clocks, VBIOS. It writes no GPU registers.

    make test-nvk80        host tests against a fake board
    make check-nvk80-got   no GOT relocations (hosts that apply no relocations need this)

In BootAI the host side is `efi/nvk80_efi.c` and the commands are `gpu ...` over SSH or the REPL.
Parts are ported from nouveau (MIT); see BootAI's NOTICE.

Phase 1 (context-switch microcode): `fuc/` holds nouveau's FECS/GPCCS sources, `tools/fucasm*` is our
falcon assembler (C, no envytools). No NVIDIA firmware is used.

    make nvk80-fuc         assemble fuc/ into build/nvk80/fuc/*.fuc3.h
    make test-nvk80-fuc    byte-identical to nouveau's generated headers

Bring-up on a die (in this order; each prints what it read back):

    gpu map N ADDR         BAR0 (the firmware leaves it unassigned)
    gpu gr N on            PGRAPH out of reset (PMC_ENABLE bit 12)
    gpu ring N start       PRI ring start, the VBIOS devinit sequence: GPC registers answer after it
    gpu falcon N probe     our probe program on FECS and every GPCCS: each must answer its mailbox
    gpu falcon N ctxctl    the gk110 context-switch microcode: upload, read back, start FECS
    gpu falcon N           status; gpu falcon N dump fecs|gpcI imem|dmem OFF COUNT reads memory back

Writes go only where `nv_wr_allowed` says (PMC_ENABLE, 0x260, the PRI ring start, FECS/GPCCS).
