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

Kernels (Phase 5): nothing NVIDIA in the chain. `kernels/*.kas` are GK110 assembly in envytools'
syntax; `tools/kepas*` is our assembler (C; forms transcribed from envytools' GK110 tables, MIT). It
inserts the sched words and writes our kernel binary format, NVKB (`nvkb.h`: code, registers, shared
and local memory, CTA shape, parameters into cb0, constants).

    make nvk80-kepas       build/nvk80/kepas; kernels/X.kas -> build/nvk80/kern/X.h (the NVKB image)
    make test-nvk80-kepas  the corpus word-for-word against envyas's, each form red-proven, the fixture

The loader (`nv_kbin.c`) checks an image against the blob and the GK110 limits, puts its code in the
code segment (each kernel at its own PROGRAM_OFFSET), gives it a cb0 with its constants, and
launches it: parameters into cb0, one QMD per launch from the header, up to 16 launches in one kick,
each released with a timestamp. The host tests run launched kernels on `tests/fake_sm.c`, a
functional GK110 SM for the forms kepas emits.

A kernel may `.include FILE` (relative to itself); in an included file `%` becomes `_N` (N counts the
includes), so a block with a loop can be included twice. `kernels/inc/` holds the float blocks the Qwen
kernels share: `fdiv` and `fsqrt` (correctly rounded, integer only: the same bits as SSE's divss and
sqrtss; `tests/fmath_ref.h` is their algorithm, checked against the host's FPU on every square root),
`fexp` (BootAI's expf, operation for operation) and `fsilu`.

    make test-nvk80-fmath-full   every non-negative finite square root and 200 M divisions (~2 min)

The shim for a host's inference path (`nvk80.h`, `nv_shim.c`): a heap in VRAM after the arena, seen at
the same addresses by every kernel (below 4 GB, mapped as it is handed out), uploads and downloads
through the copy engine, a few words by PRAMIN (`nvk80_poke`), the built-in kernels by name, and
launch graphs: launches recorded once, written to VRAM (a QMD, a cb0 and a release per launch, one
push segment) at their first run, then replayed by one GPFIFO entry and one kick per run.
`nvk80_matvec_q8` runs on the same heap. BootAI's Qwen on a die (`efi/gpu_qwen.c`) is one graph per
token, the same float operations in the same order as `model/qwen2.c`:

    kernels/embed.kas rmsnorm.kas qknorm.kas matvec_f32.kas matvec_q8.kas rope.kas attn.kas silu_mul.kas

Found on the die (each now modeled in the fake): a QMD's shared memory size must be a multiple of 256
(16 bytes trapped LAUNCH, as cb0 did), and `$nctaidx` does not read the grid's width (kernels take it
as a parameter; the fake refuses `$ntid*` and `$nctaid*`).

    tools/nvk80/kepas_check.sh ENVYAS   re-run the envyas comparison (an envytools build, not in the repo)

Bring-up on a die (in this order; each prints what it read back):

    gpu map N ADDR         BAR0 (the firmware leaves it unassigned)
    gpu devinit N run      the die's own VBIOS init scripts (PLLs, memory, PRI ring, POSTed bit)
    gpu gr N pgob          power up PGRAPH's gated units (after it, 0x400xxx answers)
    gpu falcon N ctxctl    the gk110 context-switch microcode with its register lists: FECS and every
                           GPCCS report ready (SCRATCH0 bit 31) and the context size
    gpu vram N test [MB]   VRAM through PRAMIN: 4 KB of every MB, then MB dense
    gpu mmu N              GPU virtual memory: a page directory + 4 KB page tables in VRAM, read back
                           and walked, TLB invalidate
    gpu fifo N test        PFIFO: PBDMAs, BAR1's VM (USERD), a GPFIFO channel on CE0's runlist; the
                           PBDMA runs our push buffer (semaphore releases into VRAM, read back)
    gpu ce N test [MB]     the copy engine: host RAM -> VRAM -> VRAM -> host RAM, compared, MB/s
    gpu ce N vram [MB]     every dword of VRAM outside the arena, pattern + inverse, through CE
    gpu gr N ctx           (after gr N pgob) the golden context: PGRAPH reset, GR init (nouveau's gk110b
                           lists, floorsweeping from the die), ctxctl, grctx main on a current channel,
                           FECS's save into our buffer; then a compute channel with a copy of it
    gpu gr N compute       that channel on GR's runlist, KEPLER_COMPUTE_B bound: inline-to-memory and two
                           report semaphores land in VRAM, read back
    gpu gr N kernel [L]    (after gr N ctx) the fixture kernel (kernels/fixture.kas: 16 CTAs x 128 threads,
                           each writes pattern ^ its index) through the NVKB loader (nv_kbin.c), L launches
                           in one kick (1..16), every word read back; with L > 1 the launches' release
                           timestamps and the time from one launch to the next

    gpu matvec N ROWS COLS [L] | gpu matvec N qwen
                           (BootAI's side, efi/gpu_matvec.c) BootAI's CPU matvec_q8 and kernels/matvec_q8.kas on
                           die N on the same weights, every output compared as bits; launch to launch, GB/s
    gpu gr N mvpatch K [LO HI]  debug: the next matvec loads with instruction K replaced (default: exit)
    gpu qwen N math [K]    (efi/gpu_qwen_cmd.c) fdiv, fsqrt, fexp, fsilu on K inputs each against BootAI's
                           divss, sqrtss, expf and fast_silu, as bits
    gpu qwen N load        the loaded model's weights onto die N, the token graph recorded
    gpu qwen N layer [T]   one layer + the final norm and lm_head beside a one-layer CPU copy, T tokens:
                           q, the K/V cache slot, attention, up, silu*up, x, the norm, the logits as bits
    gpu qwen N check [T]   the whole model beside a CPU copy: a chat prompt, then T greedy tokens; every
                           token's logits as bits, the tokens, prefill and decode tok/s of both
    gpu qwen N on | off    chat, /v1 and the REPL run on the die (ba_model_forward's hook), or the CPU
    gpu qwen N prof        the last token's GPU time and GB/s per kernel

Reclock (K80 Phase 7; the VBIOS's own P-states, everything read back, boot clocks on any miss):

    gpu pstate N           the P-states and clock steps with their voltages (speedo fuse, temperature),
                           the VID now, the cap; `make nvk80-nvperf` prints the same from a ROM file
    gpu clk N measure      the SM clock, timed by kernels/clock.kas (cycles against the ns timer)
    gpu clk N set P [STEP] | boot   a P-state's clock step (voltage first if it needs more), or back
    gpu ram N [init|pause] the memory configs; once a boot the rammap scripts and training patterns
    gpu ram N plan|set KHZ the GDDR5 switch as a script (printed, or run: FB paused, PLLs, training),
                           then the clock, VRAM kept and written, a kernel; a miss goes back
    gpu reclock N [boot]   the fastest P-state (memory, then core) or back to boot, in one

    gpu devinit N parse    walk the scripts without running them; `make nvk80-nvinit` builds
                           build/nvk80/nvinit, which runs them over a VBIOS file against a register file
    gpu ring N start       the PRI ring start alone (devinit does it too)
    gpu falcon N probe     our probe program on FECS and every GPCCS: each must answer its mailbox
    gpu falcon N           status; gpu falcon N dump fecs|gpcI imem|dmem OFF COUNT reads memory back
    gpu fifo N [init]      engines and runlists (PTOP), PBDMAs, faults; init alone sets PFIFO up

Writes go only where `nv_wr_allowed` says (PMC_ENABLE, 0x260, the PRI ring start, FECS/GPCCS, the
power-gate steps, PRAMIN, the MMU's page size and TLB, the BAR flush, PFIFO's PBDMA/BAR1/runlist/
preempt/interrupt registers and our channels' CCSRs; for GR init all of PGRAPH 0x400000-0x41ffff, each GPC's
window and two LTC words), except devinit's: those go where the VBIOS says, never to the die's PCI
identity in the config mirror or to the PROM.

Everything the GPU reads (page tables, instance blocks, GPFIFOs, push buffers) is in VRAM, in the
driver's arena (`nv_mem.c`, 16-32 MB), written through PRAMIN. Only the copy engine touches host
RAM (`nv_dma_alloc` buffers); `gpu ce` turns bus mastering on for the die and the bridges above it.
