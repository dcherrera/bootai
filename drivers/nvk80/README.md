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
    gpu devinit N run      the die's own VBIOS init scripts (PLLs, memory, PRI ring, POSTed bit)
    gpu gr N pgob          power up PGRAPH's gated units (after it, 0x400xxx answers)
    gpu falcon N ctxctl    the gk110 context-switch microcode with its register lists: FECS and every
                           GPCCS report ready (SCRATCH0 bit 31) and the context size
    gpu vram N test [MB]   VRAM through PRAMIN: 4 KB of every MB, then MB dense

    gpu devinit N parse    walk the scripts without running them; `make nvk80-nvinit` builds
                           build/nvk80/nvinit, which runs them over a VBIOS file against a register file
    gpu ring N start       the PRI ring start alone (devinit does it too)
    gpu falcon N probe     our probe program on FECS and every GPCCS: each must answer its mailbox
    gpu falcon N           status; gpu falcon N dump fecs|gpcI imem|dmem OFF COUNT reads memory back

Writes go only where `nv_wr_allowed` says (PMC_ENABLE, 0x260, the PRI ring start, FECS/GPCCS, the
power-gate steps, PRAMIN), except devinit's: those go where the VBIOS says, never to the die's PCI
identity in the config mirror or to the PROM.
