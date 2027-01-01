# Build Plan: BootAI Network Boot + Remote Access (bank-3)

> **START HERE.** The *how*. The *why* is `bootai_netboot_spec.md` ("spec §N"); read §2, §3, §5 and §7 first.
> Builds on `bootai_ssh_plan.md` (its phases run as this plan's Phase 6). Rules: pure C in the EFI app and tools, BootAI
> conventions (`ba_` prefix), shell only for thin wrappers. Tests and scripts live in the repo (`test/`, `tools/`), scratch in
> `build/scratch/`. Every gate is shown red before it is trusted green. Commits carry no AI attribution. Agents push branches;
> David merges. One PR per phase.
> **Runs on:** Local (Mac builds) + G5 (boot server, over `ssh g5`) + bank-3 (David's board, private link only).

---

## Phase 0: decisions + bank-3 setup

- [ ] **0.1** David: remote power fallback (spec §14.1); Monocypher (spec §14.2, blocks Phase 6 only)
- [ ] **0.2** David: bank-3 (BTC-S37, spec §8) cabled to a free G5 `br0` port (spec §3). If it can't sit near G5, record the
      home-LAN proxy-DHCP fallback here and in spec §3 before Phase 1
- [ ] **0.3** David: setup screens per spec §8.2 (UEFI only, network stack + IPv4 PXE, Secure Boot off, network first, AC power-on);
      record RAM and whether a UEFI IPv4 PXE entry appears for the Realtek into spec §8 (this confirms option (a))
- [ ] **0.4** Only if the Realtek has no UEFI PXE: an Intel NIC with a UEFI ROM in a free slot (spec §8.1 (c)), then redo 0.3

## Phase 1: boot server on G5

- [ ] **1.1** Check on G5: port 8470/8471 free, `g5lan.service` flags unchanged since the spec (spec §3); stop if they drifted
- [ ] **1.2** `tools/netboot/g5/`: `netboot.conf.in` (dnsmasq, spec §4.2, MAC placeholder), `g5lan-netboot.conf` (systemd drop-in
      adding `--conf-file`), `bootai-http.service` (busybox httpd on 10.10.0.1:8470, spec §4.3), `install.sh` (do/undo, like
      `tools/g5/offstick.sh`)
- [ ] **1.3** `/data/g5store/netboot/{tftp,http,builds,log}` tree (spec §4.4), owned `david`, `bootai.conf` 0640
- [ ] **1.4** `tools/netboot_deploy.sh <node> [--promote]`: `make NETBOOT=1 efi` → `builds/<sha>/` → test slot; `--promote` → good
      slot; keep last 10 builds (spec §4.5)
- [ ] **1.5** Install on G5 at a quiet time; restart `g5lan.service` once; confirm storage1 and bank-2 still lease; read bank-3's MAC
      from the dnsmasq log on its first PXE try and fill it in
- [ ] **1.6** Test: from bank-1's link (or a Mac on G5's link), TFTP `bootai.efi` and HTTP GET `bank-3/bootai.conf` succeed; a MAC
      without the `bootai` tag gets no boot file (red: tag removed → it does)
- [ ] **Document:** `docs/guides/netboot-server.md` (what runs on G5, how to undo)

## Phase 2: BootAI netboot mode (headless, no volume)

- [ ] **2.1** `efi/netboot.{c,h}`: `ba_netboot_detect()` — LoadedImage → DeviceHandle has PXE_BASE_CODE / HTTP-boot LoadFile and no
      SimpleFileSystem (spec §5.1); `NETBOOT=1` Makefile flag for defaults only
- [ ] **2.2** Boot NIC: SNP from the DeviceHandle; skip `e1000e_probe()` in netboot mode; `ns_init(snp)` with Start/Initialize only
      if needed (spec §5.2)
- [ ] **2.3** Addressing from `PXE_BASE_CODE->Mode` (StationIp, mask, DhcpAck siaddr); fallback `ns_dhcp_run()` parsing siaddr,
      options 12/54/66/67; no-router lease works (spec §5.3)
- [ ] **2.4** `ns_tcp_connect()` in `efi/ns_tcp.c` (active open on the single-connection state machine)
- [ ] **2.5** `efi/http_fetch.{c,h}`: `ba_http_fetch(url, &buf, &size)` — HTTP/1.0 GET, Content-Length required, chunked refused,
      one AllocatePages, stream into it (spec §5.6)
- [ ] **2.6** `bootai.conf` fetch + parse via the `wifi.conf` parser (keys spec §5.4); node name from option 12, else MAC
- [ ] **2.7** Headless: auto mDNS + `ba_http_serve(serve)`; keypress drops to REPL (spec §5.5)
- [ ] **2.8** `/api/update` under netboot → 409 with the deploy hint (spec §4.5)
- [ ] **2.9** UDP log stream in `efi/console.c` (16-byte header: boot id + seq; backlog sent once up) + `tools/netboot/logrecv.c`
      + `bootai-log.service` on G5 (spec §5.7)
- [ ] **2.10** Test (host, `test/host/`): conf parser, HTTP header parser (truncated, oversized, chunked → refused), red first
- [ ] **Document:** `docs/architecture/netboot.md`; `docs/architecture/networking.md` (SNP path under netboot)

## Phase 3: weights over the network

- [ ] **3.1** `efi/ba_sha256.{c,h}` (FIPS 180-4) — this is `bootai_ssh_plan.md` 1.2; tick it there too
- [ ] **3.2** Manifest fetch + parse; fetch each file; size + SHA-256 check; free on mismatch (spec §5.6)
- [ ] **3.3** `ba_tokenizer_load_buffer()`; netboot branch in `ensure_model_loaded()` → `ba_model_load_buffer()`
- [ ] **3.4** `model=` in `bootai.conf` loads at boot; `load <name>` fetches from the server under netboot
- [ ] **3.5** Test (host): SHA-256 FIPS vectors; manifest parser; one flipped byte fails the check (red)

## Phase 4: recovery

- [ ] **4.1** Fix `SetWatchdogTimer` prototype in `efi/efi.h`; arm at start with `watchdog=` (default 300 s, code 0x10000)
- [ ] **4.2** `ba_watchdog_kick()` from the serve poll loop, fetch progress, token loops in `api.c` + `command_chat`, prefill, REPL
      read (spec §7.1)
- [ ] **4.3** `reboot cold` (EfiResetCold); `reboot test` via `ba_reload_from_buffer()` (spec §5.8) — shared with ssh plan 5.2
- [ ] **4.4** `tools/bank3.sh {cmd|log|health|reboot|reboot-test|power}` over `ssh -L` through G5; token and plug password read on G5,
      never printed (spec §6.1, §7.3)
- [ ] **4.5** Power: install the plug (per 0.1), set its local password, `bank3.sh power cycle`
- [ ] **Document:** `docs/guides/bank3-recovery.md` (watchdog, reboot, power, G5 down)

## Phase 5: QEMU netboot test, then bank-3 bring-up

- [ ] **5.1** OVMF with `NETWORK_ENABLE/IP4/HTTP_BOOT` built from EDK2 as a `--label cpu --ops` scheduler job; `.fd` into ignored
      `build/ovmf/`; EDK2 tag + command into spec §12
- [ ] **5.2** `test/netboot/qemu_netboot.sh`: headless QEMU, slirp TFTP + host HTTP, fixed timeout, kills only its own pid; passes on
      the spec §12 markers + `/api/health` via hostfwd
- [ ] **5.3** Red proofs in QEMU: no `bootai.conf` → API locked; corrupted model → SHA fail; hanging build → watchdog reset; bad
      `test.efi` → old image keeps serving
- [ ] **5.4** bank-3 (with David): power on → PXE → serving; `bank3.sh cmd meminfo`; `log`; `reboot`; `reboot test`; watchdog
      reset; plug cycle
- [ ] **5.5** Measure spec §13 rows (model fetch MB/s at 0.5B and 3B, boot-to-serve, reset-to-serve); if fetch is too slow, rx_buf +
      window scaling in `ns_tcp.c` and re-measure
- [ ] **Document:** README "Network boot"; `CLAUDE.md` nodes table gets bank-3 and the netboot dev loop

## Phase 6: SSH (stage B, spec §6.2)

- [ ] **6.1** Run `bootai_ssh_plan.md` Phases 0-5 with the netboot changes in spec §6.2: host key seed in NV variable
      `BootAISshHostKey`; `authorized_keys` embedded from `config/authorized_keys` (git-ignored); push to RAM; no `reload --install`;
      handoff in a volatile variable; source check 10.10.0.0/24; entropy with no RDRAND (EFI_RNG probe, else jitter + DRBG) (needs 0.1 Monocypher)
- [ ] **6.2** `ssh bank3` alias (ProxyJump g5) for David + agents (spec §6.3); `tools/dev_push.sh bank3` = build → push → reload → log
- [ ] **6.3** Test: `ssh_plan` 2.4/3.4/5.5 gates pass on bank-3; host key survives a reboot and a promote; a key not in the embedded
      list is refused (red)
- [ ] **Document:** README "Remote development (SSH)" covers netboot; `bootai_ssh_spec.md` status

## Phase 7 (1b): disks + install to disk

- [ ] **7.1** `disks` command: BlockIO handles + media, PCI class 01 controllers, which lack a BlockIO (spec §10.2)
- [ ] **7.2** Decide from 7.1 on bank-3: firmware BlockIO only, or `efi/ba_ahci.{c,h}` / `efi/ba_nvme.{c,h}` (polled, one queue,
      publishes BlockIO) — record in spec §10.2; ⚠ an own AHCI/NVMe driver is its own phase-sized job, break it down first
- [ ] **7.3** `install --disk N [--yes]` sourcing files over HTTP + SHA-256 (spec §10.3); `bootai.conf` copied to the ESP
- [ ] **7.4** Netboot code, disk weights: netboot loads from the BTAI partition when its SHA-256 matches the manifest (spec §10.4)
- [ ] **7.5** Disk boot on bank-3: full device path in `Boot####` (H2) and removable fallback path (H5); network first, disk second
- [ ] **7.6** Test: install → reboot with G5 up (network boot, disk weights) and with G5's HTTP stopped (disk boot); wrong-disk
      refusal (red)
- [ ] **Document:** `docs/architecture/hd-install.md` (network source, disks command, boot result on bank-3)

## Later phases (planned when reached; spec §11)

- K0 probe · K1 devinit + VRAM · K2 MMU + channel + copy engine · K3 compute + vector-add (go/no-go) · K4 matvec · K5 one layer ·
  K6 whole model · K7 reclock — from `bootai-k80-research.md` §5

## Cleanup

- [ ] Delete this plan and spec once built (repo rule); keep the facts in `docs/architecture/netboot.md`
