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
