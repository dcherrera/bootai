# BootAI Network Boot + Remote Access (bank-3) — Spec

> The *why* and every fact. The *how* is `bootai_netboot_plan.md` ("plan Phase N").
> Status: **SPEC, not started** (David, 2026-12-31).
> Builds on `bootai_ssh_spec.md` (SSH + hot reload) and reuses its design. §6 lists only what changes under netboot.
> Tags: **[fact]** = read in the code or measured; **[est]** = estimate; **[check]** = verify on bank-3 or in QEMU.

## 1. Goal

A board with no OS, no USB stick and no K80s ("bank-3") that David powers on and that comes up running BootAI:

1. **Full network boot.** Firmware PXE-boots `bootai.efi` from a boot server. BootAI fetches its config and model weights
   over the network. Nothing is stored on the board.
2. **Remote access** from the Mac and from agents: run a command, read logs, push a new build, reboot. First over the existing
   HTTP management API through an SSH tunnel, then over BootAI's own SSH server (`bootai_ssh_spec.md`). Keys only, LAN only.
3. **Recovery without hands:** a hang resets itself (UEFI watchdog). A wedged board is power-cycled remotely (smart plug).
   Every boot loads a known-good image.
4. **Then Phase 1b:** disk (SATA/NVMe) drivers working properly, and installing BootAI to disk, after network boot works.
5. **Later:** K80 driver bring-up (`TeamIDE_Research/drafts/agent_reports/bootai-k80-research.md`). Named in §11, not planned here.

**Non-goals (Phase 1):** Wi-Fi netboot (PXE is wired only), IPv6, Secure Boot signing, internet exposure, changes to the home
router, multiple boards at once (the design allows more; one is built and tested).

## 2. What BootAI already has, and what breaks under netboot

All from the code on `main` at 54d0e3b [fact].

| Piece | Where | Today | Under netboot (no local volume) |
|---|---|---|---|
| Boot flow | `efi/main.c` `efi_main` → `app_main` | fs init → load `\drivers\` → `e1000e_probe()` → `efi_net_init()` → Wi-Fi auto-connect → **REPL waits on the keyboard** (PROD: chat) | fs init fails ("Filesystem: unavailable"), which is harmless. **The REPL then waits for a keyboard nobody is at.** Needs a headless mode that serves automatically (§5.5). |
| File system | `efi/fs.c` `efi_fs_init()` | Enumerates every SimpleFileSystem handle and picks the first with `\rwkvos\model.btw`, else `\EFI\BOOT\BOOTX64.EFI` | No handle, so `EFI_NOT_FOUND`. Every file read or write fails: `wifi.conf`, `bootai.log`, the model, the vocab, `/api/update`. |
| Config | `efi/wifi.c` | `\wifi.conf`: Wi-Fi networks + `api_token=` | No token, so **the management API is locked out** (`mgmt_auth_check` returns 0 when no token is set). Config must come over the network (§5.4). |
| Model load | `main.c` `ensure_model_loaded()`, `model/loader.c` | File paths first, then the raw BTAI partition through BlockIO → `ba_model_load_buffer(buf, size)` | **`ba_model_load_buffer` already takes a RAM buffer**, so weights fetched over HTTP plug straight in (§5.6). |
| Network stacks | `efi/net.c` `efi_net_init()` | With no own driver it connects all controllers and uses firmware `Ip4Config2` + `TCP4`. With e1000e/iwn it uses its own `ns_*` stack (ARP/IP/UDP/TCP/DHCP). `ns_init(snp)` can run over any SNP (iwn uses it). | After PXE the firmware's SNP is bound to the boot NIC. See §5.2 for the e1000e conflict. |
| Own TCP | `efi/ns_tcp.c` | **Server side only**: listen/accept/send/recv/close. One connection at a time, 64 KB rx buffer, no window scaling. | HTTP GET of weights needs a **client** connect: `ns_tcp_connect` is new work (§5.6). |
| HTTP client | `net.c` `efi_http_get()` | HTTP/1.0 into a caller buffer, **firmware TCP4 only** (`tcp4_connect` has no `ns_*` path) | Not usable for GB-sized weights as is. |
| HTTP server | `efi/http_server.c`, `efi/mgmt_api.c`, `efi/api.c` | `serve [port]` (typed; blocked from the API): `/api/cmd`, `/api/log?offset=N`, `/api/health`, `/api/update`, `/health`, `/v1/models`, `/v1/chat/completions` (SSE). Bearer token. | Works over either stack. `/api/update` writes `\EFI\BOOT\BOOTX64.EFI` on the volume, so under netboot it must say "deploy on the server" (§4.5). |
| Reboot | `main.c` `efi_reboot()` | `ResetSystem(EfiResetWarm)` after flushing the log | Works. Add a cold reset (§7.2). |
| Watchdog | — | **Never called.** `SetWatchdogTimer` is declared as `void *` in `efi.h` | UEFI arms a 5-minute watchdog before starting a boot option [fact, UEFI spec 2.x §3.1.2]. If the firmware honours it, BootAI resets after 5 minutes. Must be handled either way (§7.1). |
| mDNS | `efi/mdns.c` | Advertises `bootai.local` (A record only) | Fine. Not relied on: G5's avahi ignores `br0` [fact], and bank-2's avahi once renamed itself `bank-3` on a name clash (servers.md, 11-21). Use the fixed IP (§3). |
| Log | `efi/console.c` | 128 KB ring, flushed to `\bootai.log` before each prompt | No volume: ring only, lost on reset. Add a UDP log stream to the boot server (§5.7). |
| e1000e | `e1000e/e1000e_hw.c`, `e1000e_regs.h` | At boot `e1000e_probe()` walks PCI IO handles and takes the first matching Intel NIC: 82577LM/LC, 82578DM, 82579LM/V, I217-LM/V, I218-LM/V, I219-LM/V, 82574L. **It resets the NIC through PCI IO without disconnecting the firmware's driver.** | If bank-3's boot NIC is on that list, BootAI and the firmware's UNDI/SNP driver drive one NIC at once (§5.2). |

## 3. Topology: bank-3 on G5's private bank link

**Decision (most consistent with what exists):** bank-3's onboard NIC is cabled to a free port on **G5's `br0`**, the private
bank link (10.10.0.0/24). G5 is the boot server. The home router is not touched.

Facts about G5's `br0` (read 2026-12-31) [fact]:
- `br0` bridges G5's eight Intel 82571 ports at **10.10.0.1/24**. bank-1's and bank-2's links are on it. Five ports are free.
- **A DHCP server already runs on it:** `g5lan.service` is dnsmasq on `br0` only (`--port=0`, so no DNS). It has a dynamic range
  10.10.0.100-150, fixed hosts (storage1, bank-2), the router option 10.10.0.1, and NAT out of G5's Wi-Fi. Its log and leases
  live in `/data/g5store/netlab/`.
- Only one DHCP server can own `br0`, so **netboot extends `g5lan.service`**. It does not run a second dnsmasq (§4.2).
- Port 80 on G5 is already taken (docker-proxy). BootAI's files are served on their own port (§4.3).
- G5's OS is on a slow USB flash stick, and its RAID is `/data/g5store`. **All netboot files live on the RAID** (`/data/g5store/netboot/`).

Why not the alternatives:
- **sp7 is Wi-Fi only.** PXE is wired, so sp7 could only act as a proxy-DHCP server on the home LAN. That needs a wired path to the
  home switch and puts a PXE responder on the family network.
- **Home LAN + proxy-DHCP** (dnsmasq `--dhcp-range=...,proxy` on a wired box) also works and needs no router change. It stays the
  fallback if bank-3 can't sit near G5 (the plan's 0.2 records the choice).

Addresses:

| Name | Address | How |
|---|---|---|
| G5 (boot server, jump host) | 10.10.0.1 | existing |
| bank-3 | **10.10.0.13** | a dnsmasq `dhcp-host` entry for its MAC, tagged `bootai` |
| SSH from the Mac and agents | `ssh bank3` | `ProxyJump g5` (§6.3) |

**Isolation:** the `bootai` tag sends **no router option**, so bank-3 has no default route and can't reach the internet or the home
LAN. It only talks to 10.10.0.0/24. BootAI needs nothing beyond G5.

## 4. The boot chain

### 4.1 Which netboot method

| Method | What the firmware does | Firmware support | Use |
|---|---|---|---|
| **UEFI PXE, IPv4 (default)** | DHCP → TFTP downloads the file named in the DHCP reply → `LoadImage`/`StartImage` | Nearly every UEFI board with a UEFI network stack (the setup item "Network Stack" / "IPv4 PXE Support") | **Default.** `bootai.efi` is about 600 KB, and TFTP moves that in about 1 s on a LAN [est]. Weights don't go over TFTP (§5.6). |
| UEFI HTTP Boot | DHCP (client arch 16, vendor class `HTTPClient`) → HTTP GET of a URL | UEFI 2.5+ and often absent on older AMI boards [check] | Optional. Same files, served over HTTP. Only worth it if PXE misbehaves. |
| iPXE chainload | PXE loads `snponly.efi` (iPXE over the firmware's SNP), and iPXE's script then loads `bootai.efi` over HTTP | Anything that can PXE | **Fallback** if the firmware's PXE/TFTP is flaky, or to get a boot menu / per-build choice. iPXE is GPLv2: it runs as a separate binary served from G5 and is never linked into BootAI. |

BootAI needs nothing from the firmware after the load beyond the SNP on the boot NIC, boot services, the RNG/RDRAND (for SSH) and NVRAM.

### 4.2 dnsmasq on G5 (a drop-in for `g5lan.service`)

`g5lan.service` puts its whole config in `ExecStart` flags. Netboot adds one flag, `--conf-file=/etc/g5lan/netboot.conf`,
through a systemd drop-in (`/etc/systemd/system/g5lan.service.d/netboot.conf`), so the existing flags stay untouched and the
change can be removed by deleting two files. Contents of `/etc/g5lan/netboot.conf`:

```
# bank-3: fixed IP, tagged bootai; no default route for it
dhcp-host=<bank-3 MAC>,bank-3,10.10.0.13,set:bootai
dhcp-option=tag:bootai,option:router

# UEFI x64 clients (PXE arch 7 or 9; HTTP Boot arch 16)
dhcp-match=set:efi64,option:client-arch,7
dhcp-match=set:efi64,option:client-arch,9
dhcp-match=set:httpboot,option:client-arch,16

enable-tftp
tftp-root=/data/g5store/netboot/tftp
tftp-secure
dhcp-boot=tag:bootai,tag:efi64,bootai.efi,,10.10.0.1
dhcp-option-force=tag:bootai,tag:httpboot,option:vendor-class,HTTPClient
dhcp-boot=tag:bootai,tag:httpboot,http://10.10.0.1:8470/bootai.efi
```

- Only MACs tagged `bootai` get a boot file, so storage1 and the banks are unaffected.
- TFTP binds to `br0` only, because `--bind-interfaces --interface=br0` is already set.
- Restarting `g5lan.service` briefly interrupts DHCP for storage1 and bank-2. Their leases are 12 h, so a restart does nothing
  visible [est]. The plan does it once, at a quiet time.

### 4.3 File server on G5

- **`bootai-http.service`**: `busybox httpd -f -p 10.10.0.1:8470 -h /data/g5store/netboot/http` (busybox is installed on G5
  [fact]). Read-only static files on the private link only. Port 8470 is free-checked in plan 1.1.
- Why busybox httpd: it is already on the box, serves static files with `Content-Length`, and needs no config. Python is ruled out
  by the "tools in C, never Python" rule. nginx is not installed.

### 4.4 Files on the boot server

```
/data/g5store/netboot/
├── tftp/
│   └── bootai.efi               -> ../builds/<sha>/bootai.efi   (the "good" slot: what every boot loads)
├── http/
│   ├── bootai.efi               -> same target as tftp/bootai.efi (HTTP Boot / iPXE)
│   ├── bank-3/
│   │   ├── bootai.conf           node config (§5.4)
│   │   └── test.efi             -> ../../builds/<sha>/bootai.efi  (the "test" slot, §4.5)
│   ├── models/<name>/
│   │   ├── model.btw             weights (raw .btw, as the loader reads today)
│   │   ├── vocab.btv
│   │   └── manifest              "<size> <sha256> model.btw\n<size> <sha256> vocab.btv\n"
│   └── builds/<sha>/bootai.efi  every pushed build, kept (the deploy tool prunes to the last 10)
└── log/bank-3.log                UDP log stream, appended (§5.7)
```

Model weights come from the library on G5 (`/data/g5store` already holds models). BootAI's loader reads `.btw` + `.btv` today. The
Ingot-only library rule covers weights we publish. BootAI's own export format for its small test models is unchanged in Phase 1.
Whether BootAI reads `.ingot` is a later question (§12).

### 4.5 How a new build gets there: good and test slots

- **`tools/netboot_deploy.sh <node> [--promote]`** (shell, Mac side): builds with `make NETBOOT=1 efi`, copies the build to
  `builds/<git sha>/` on G5 over `ssh g5` (scp), and points the node's **test** slot at it. With `--promote` it also repoints
  **good** (`tftp/bootai.efi`). It never touches other nodes.
- **Every boot loads good.** A test build runs by hot reload over SSH (`bootai_ssh_spec.md` §7: push, then `reload`). Before SSH
  exists, `reboot test` tells the node to fetch and `LoadImage` `bank-3/test.efi` over HTTP once (§5.8). A test build that crashes
  or hangs is reset by the watchdog (§7.1) and comes back on good.
- **Promotion is explicit**, done on the Mac after the test build reports healthy. It replaces `bootai_ssh_spec.md` §7's
  `reload --install`: there is no local `BOOTX64.EFI` to overwrite.
- `/api/update` under netboot answers `409 {"error":"netboot: deploy with tools/netboot_deploy.sh"}`.

## 5. BootAI netboot mode

### 5.1 Detection

At start, BootAI opens `LoadedImage` on its own image handle and checks `DeviceHandle`:
- It has `EFI_PXE_BASE_CODE_PROTOCOL` (PXE) or `EFI_LOAD_FILE_PROTOCOL` with a URI device path (HTTP Boot), and no
  SimpleFileSystem: **netboot mode**.
- Otherwise: today's behaviour, unchanged (USB, HD, DUET).
- Build flag `NETBOOT=1` only changes defaults (headless, serve on). Detection decides the mode at runtime, so one binary also
  still boots from USB.

### 5.2 The NIC

- **Use the NIC that booted:** the SNP on `LoadedImage->DeviceHandle` (or its parent) is the boot NIC. BootAI runs its `ns_*` stack
  over that SNP with `ns_init(snp)`, the path iwn already uses. This works on any NIC the firmware can PXE from (Intel, Realtek,
  Broadcom) with no driver of ours.
- **Skip `e1000e_probe()` in netboot mode.** Taking over a NIC whose firmware SNP/UNDI driver is still bound means two drivers on
  one device. The e1000e reset would kill the firmware driver's rings mid-flight. `e1000e` is for machines with no UEFI network stack.
  A board that PXE-boots has one by definition.
- **Why not the firmware's TCP4?** It is only present when the firmware's network stack binds TCP4/IP4 as well as PXE. Many boards
  bind only what PXE needs [check]. The `ns_*` stack is ours, already runs the server side, and is what SSH is specified on
  (`bootai_ssh_spec.md` §2). Using it everywhere keeps one TCP.
- SNP mode: BootAI calls `snp->Start`/`Initialize` only if the state isn't already `EfiSimpleNetworkInitialized` (after PXE it
  usually is [check]), and sets receive filters for unicast + broadcast.

### 5.3 Addressing

1. Take the lease the firmware already got: `PXE_BASE_CODE->Mode->StationIp`, `SubnetMask` and the `DhcpAck` packet (`siaddr` =
   boot server, option 54 = DHCP server). Seed `ns_*` with it: no second DHCP and no ARP probe.
2. Fallback (HTTP Boot, or Mode not usable): `ns_dhcp_run()`, extended to parse `siaddr` and options 66/67, with the boot server =
   `siaddr`, else option 54.
3. No router option (the `bootai` tag) means no gateway, which is expected, and `ns_*` must not fail on it [check: `ns_dhcp.c` stores
   option 3 only when present].

### 5.4 Node config: `bootai.conf` over HTTP

BootAI fetches `http://<boot server>:8470/<node>/bootai.conf` at start. `<node>` comes from the DHCP host name (option 12,
`bank-3`), falling back to the MAC as `aa-bb-cc-dd-ee-ff`. Format: the same `key=value` lines as `wifi.conf`, same parser.

| Key | Meaning | Default |
|---|---|---|
| `api_token=` | bearer token for the management API | none, so the API stays locked out (today's rule) |
| `serve=` | HTTP port to serve on at boot | `8080` |
| `ssh=` | `1` starts the SSH server (`bootai_ssh_spec.md` §8) | `0` |
| `model=` | `models/<name>` to fetch at boot, or empty for none | empty |
| `log_udp=` | `host:port` for the log stream (§5.7) | `<boot server>:8471` |
| `watchdog=` | seconds; `0` = off | `300` |

- The token is in a file on G5, readable only on the private segment. The HTTP API is plaintext anyway, and §6 is the real channel.
  The file is mode 0640 and owned by `david` on G5.
- **Secrets on the wire:** `api_token` crosses the private link in plaintext, the same exposure as today's `wifi.conf` on USB.
  SSH host keys never cross the wire (§6.2).

### 5.5 Headless

In netboot mode, after network + config, BootAI:
1. fetches the model if `model=` is set (§5.6),
2. starts mDNS and `ba_http_serve(serve)` automatically, with no keyboard needed, and starts SSH if `ssh=1`,
3. keeps the local console usable: a key press on an attached keyboard drops to the REPL, and `serve` restarts from there.

`ba_http_serve` is the poll loop today. The watchdog kick (§7.1) and the UDP log flush (§5.7) go in it.

### 5.6 Weights over HTTP

- **New `ns_tcp_connect(ip, port, conn)`**: active open (SYN, SYN-ACK, ACK) on the same single-connection state machine. Today the
  machine only starts from LISTEN.
- **New `ba_http_fetch(url, &buf, &size)`**: HTTP/1.0 GET over `ns_tcp`. It reads `Content-Length`, `AllocatePages` the whole size
  once (`EfiLoaderData`), and streams the body straight into it, checking progress every 64 MB. It refuses chunked encoding or a
  missing `Content-Length` (busybox httpd sends `Content-Length` for static files [check]).
- **Integrity:** fetch `manifest` first, then each file, then check its size and **SHA-256**. On a mismatch, free it and report.
  `ba_sha256` is plan item 1.2 of `bootai_ssh_plan.md`. It is built here first and the SSH plan reuses it.
- Then `ba_model_load_buffer(buf, size)` for weights and a buffer variant of `ba_tokenizer_load` for the vocab (new:
  `ba_tokenizer_load_buffer`).
- **RAM:** the fetch buffer is the model's buffer: one copy, no file-cache double. It needs weights + KV + activations to fit.
  bank-3's RAM decides the largest model (8 GB on bank-1, §8; bank-3 [check]).
- **Throughput [est]:** `ns_tcp` advertises at most a 64 KB window with no scaling, so the ceiling is window / RTT. On a switched
  1 Gbit link (RTT about 0.2 ms) that is well above wire speed, so the real limit is per-packet SNP polling cost. Guess 20-60 MB/s:
  a 0.5B Q8 model (about 0.5 GB) in 10-25 s, 3B Q8 (about 3.2 GB) in 1-3 min. **Measured in plan Phase 5** and recorded here.
  If it is too slow, grow `rx_buf` and add window scaling (RFC 7323). Both are bounded changes inside `ns_tcp.c`.

### 5.7 Logs without a disk

- **UDP log stream:** every `efi_print_ascii` line also goes out as a UDP datagram to `log_udp` (at most 1400 bytes per datagram,
  with a sequence number and a boot ID in a fixed 16-byte header). G5 appends them to `netboot/log/<node>.log` with a tiny receiver
  (`tools/netboot/logrecv.c`, C, built on G5, run as `bootai-log.service`).
- Lines logged before the network is up are kept in the ring and sent once it is up. A hang or reset therefore leaves its log on G5.
- `GET /api/log` and the SSH `log` command keep reading the ring as today.
- UDP is best effort. A gap in sequence numbers shows as `[lost N]` in the file. The log is plaintext on the private link, like
  everything else on the HTTP side.

### 5.8 `reboot test` (before SSH exists)

`POST /api/cmd {"cmd":"reboot test"}`: fetch `<node>/test.efi` with `ba_http_fetch`, `LoadImage(SourceBuffer)`, stop the `ns_*` poll
and drain its TX, then `StartImage`. The firmware's SNP is left initialized: it is the firmware's driver, not ours, and the new
image uses it as found. Nothing is written. This is the same routine as `bootai_ssh_spec.md` §7 `reload`, minus the push. A
`LoadImage` failure is reported and the old image keeps running. Build it once and let both call it (`ba_reload_from_buffer`).

## 6. Remote access

### 6.1 Stage A: the HTTP management API, tunnelled (Phase 1 netboot)

Usable as soon as netboot works, with no crypto work:

```
ssh -N -L 8080:10.10.0.13:8080 g5        # Mac or agent
curl -H "Authorization: Bearer $TOKEN" -d '{"cmd":"meminfo"}' http://127.0.0.1:8080/api/cmd
curl -H "Authorization: Bearer $TOKEN" 'http://127.0.0.1:8080/api/log?offset=0'
curl -H "Authorization: Bearer $TOKEN" -d '{"cmd":"reboot"}' http://127.0.0.1:8080/api/cmd
```

- The Mac↔G5 leg is SSH (encrypted, keyed). The G5↔bank-3 leg is plaintext on the private bank link, which only G5 and the banks
  can reach.
- `tools/bank3.sh {cmd|log|health|reboot|reboot-test|power}` wraps this (token read on G5 from `bootai.conf`, never printed) so
  agents use one command and never handle the token.
- "Push a file" in stage A = `netboot_deploy.sh` (builds) or copying into `http/` on G5 (data). The node pulls it. Nothing is
  pushed into the node.

### 6.2 Stage B: BootAI's SSH server (`bootai_ssh_spec.md`), with netboot changes

Everything in `bootai_ssh_spec.md` §3-§10 holds (protocol subset, Monocypher, commands, security, limits). Changes under netboot:

| ssh spec item | On USB/HD | Under netboot |
|---|---|---|
| Host key storage (§8, plan 2.2) | `/bootai/ssh_host_ed25519_key` on the boot volume | **A non-volatile UEFI variable** `BootAISshHostKey` (BootAI's own vendor GUID, attributes NV+BS, **no RT**). It holds the 32-byte Ed25519 seed. It is generated on first boot from the entropy source (ssh spec §5) and never leaves the board. It survives reboots and re-deploys, so `known_hosts` stays pinned. A NVRAM reset (CMOS clear) makes a new key, and the Mac then shows the usual host-key-changed warning. |
| `authorized_keys` (§8, plan 2.3) | `/bootai/authorized_keys` on the volume | **Embedded at build time** from `config/authorized_keys` in the build tree (git-ignored, public keys only). A key change = rebuild + promote. Not fetched over HTTP: a fetched key list could be swapped by anyone on the segment. |
| `push` target (§6, plan 5.1) | `/bootai/stage/BOOTX64.EFI.new` | A RAM buffer (no volume). The size and SHA-256 checks are unchanged. |
| `reload --install` (§7, plan 5.3) | copy over `BOOTX64.EFI` | **Dropped.** Promotion is `netboot_deploy.sh --promote` on the Mac (§4.5). |
| Return path after a bad reload (§7) | reboot to the USB's installed build | the watchdog or `reboot` loads G5's good slot |
| Handoff record (§7) | `/bootai/stage/handoff` file | a volatile UEFI variable `BootAIHandoff` (BS only, not NV) |
| LAN-only check (§8) | refuse non-RFC1918 sources | also refuse sources outside the node's own subnet (10.10.0.0/24) |
| Enable (§8) | `ssh=1` in `wifi.conf` | `ssh=1` in `bootai.conf`; the kill switch = set `ssh=0` on G5 and reboot |
| Entropy (§5, plan 0.2) | `EFI_RNG_PROTOCOL`, else RDRAND + TSC jitter | **The Pentium 2117U has no RDRAND** [fact, §8]. So it is `EFI_RNG_PROTOCOL` (probe on bank-3; Aptio 4.6.5 may not have it) [check], else a CPU-jitter collector with SP 800-90B-style health tests feeding a ChaCha20 DRBG, whose state is carried across boots in an NV variable. ssh plan 0.2 decides from the probe. It must not fall back silently (ssh spec §5 still holds). |

**Agent access:** agents reach the other boxes with their own keys, so the agent key is in `config/authorized_keys` by default
(`bootai_ssh_spec.md` §11.2, decided here by consistency). David removes it by editing that file and promoting.

### 6.3 Reaching it the way we reach other boxes

Mac `~/.ssh/config` (David adds it, with the agents' key alongside his):

```
Host bank3
    HostName 10.10.0.13
    User bootai
    ProxyJump g5
    IdentityFile ~/.ssh/id_ed25519
```

- `ssh bank3 meminfo`, `ssh bank3 log 0`, `tools/dev_push.sh bank3` (ssh plan 5.4), the same as `ssh bank`.
- **As an Argus remote: no.** `argus remote add` installs Argus over SSH and runs agent hosts on the box, which needs a POSIX OS.
  BootAI has no processes. Later, an Argus *device* view (status, log tail, reboot, power) could drive `ssh bank3` exec commands,
  or the scheduler could gain an SSH-exec box type for BootAI jobs. Both are Argus work after the K80 phases, not Phase 1.

## 7. Recovery

### 7.1 UEFI watchdog (hangs while in boot services)

- BootAI never calls `ExitBootServices`, so `gBS->SetWatchdogTimer` is always available. Fix its prototype in `efi.h`
  (`EFI_STATUS (EFIAPI *)(UINTN Timeout, UINT64 Code, UINTN DataSize, CHAR16 *Data)`).
- At start: `SetWatchdogTimer(watchdog, 0x10000, 0, NULL)`. BootAI's codes are above 0xFFFF, as the spec requires. Default 300 s.
- **Kick** (re-arm to the same timeout) from: the HTTP/SSH poll loop, every progress check in `ba_http_fetch`, every token in the
  generate loops (`api.c`, `command_chat`), the prefill loop, and the REPL read loop. Long work that can't kick must finish in under
  `watchdog` seconds.
- On expiry the firmware calls `ResetSystem` and the board netboots good again.
- **What it can't catch:** a hang with interrupts off or at raised TPL (the timer event never runs), or a CPU/PCIe lockup. Those
  need power (§7.3).
- Under USB/HD boot the same code runs. That also removes today's possible reset at 5 minutes if a firmware enforces the boot watchdog
  [check on the Dell: BootAI has run past 5 minutes there, so the Dell probably doesn't].

### 7.2 Reboot commands

- `reboot` = `EfiResetWarm` (today). New: `reboot cold` = `EfiResetCold`. Some NICs and (later) K80s only reset fully on cold.
- `reboot test` (§5.8).

### 7.3 Remote power cycle

- **Recommended: Shelly Plug US Gen4** (~$20, 15 A / 1800 W, Wi-Fi, **local HTTP RPC with no cloud needed**):
  `curl "http://<plug>/rpc/Switch.Set?id=0&on=false"`, wait 10 s, then `on=true`. It joins the home Wi-Fi, so G5 and the Mac both
  reach it. Set a local auth password on it. The password is stored on G5 only and `tools/bank3.sh power` reads it. Agents run
  the tool, never the secret.
- **Board setting needed:** "Restore on AC power loss" = **Power On**. Otherwise a power cycle leaves the board off.
- **Alternative with no Wi-Fi device:** a USB relay module (about $5-10) on G5 wired to bank-3's front-panel **reset** header pins.
  It gives a hardware reset, not a power cut, so it won't clear a device wedged across resets. It needs wiring.
- **IPMI:** consumer boards don't have it. If bank-3 is a server board with a BMC, that replaces the plug [check].
- **Later (K80 phases):** the plug's 1800 W rating covers the board plus about 4 K80s at 300 W each. Past that, the plug feeds the
  board PSU only, and the GPUs are powered another way.

### 7.4 When G5 is down

The board's PXE fails and the firmware falls to the next boot option. With no disk, that is setup or the UEFI shell. Set the boot
order to **network only, retry** if the setup offers it [check]. Otherwise a power cycle once G5 is back does it. After Phase 1b, the
disk install is the fallback boot (§10.4).

## 8. bank-3's board and firmware

**Board: Intel BTC-S37**, the same board as bank-1 and bank-2 (David, 2026-12-31). Read from bank-1 on 2026-12-31 [fact]:

| Item | Value |
|---|---|
| Firmware | AMI Aptio, BIOS 4.6.5, dated 05/12/2021 |
| Boot mode today | UEFI (Ubuntu via `\EFI\UBUNTU\GRUBX64.EFI`). CSM is on: there is a legacy `BBS(HD)` entry. **No network boot entries are listed**, consistent with the network stack being off [check on bank-3]. |
| CPU | Pentium 2117U: SSE4.2 yes (BootAI's `-msse4.2` build runs), **no AVX, no RDRAND** |
| RAM | 8 GB on bank-1 (7 GiB usable shown). bank-3 [check] |
| Wired NIC | Realtek RTL8111/8168 [10ec:8168] rev 07 (Linux r8169) |
| Wi-Fi | USB RTL8821AU dongle: unsupported by BootAI and not used |
| Option ROMs | The board does not run GPU option ROMs at POST (`k80_quirk` README). This does not affect the onboard NIC's UEFI driver, which is part of the BIOS image. |

### 8.1 The NIC path on the RTL8111: pick (a)

BootAI's own drivers are e1000e and iwn, and neither matches the RTL8111.

| Option | What | Cost | Verdict |
|---|---|---|---|
| **(a) Firmware UEFI UNDI + SNP** | Aptio's Realtek UEFI UNDI driver PXE-boots the board. BootAI stays in boot services and runs `ns_*` over that driver's `EFI_SIMPLE_NETWORK_PROTOCOL` (§5.2). | 0 lines of driver code. Only the §5.2 work. | **Pick.** Netboot needs a firmware UEFI driver for the boot NIC anyway: no UNDI, no PXE. So whenever netboot works at all, the SNP is there and (a) works. |
| (b) Our own RTL8111 driver | A new `rtl8168/` like `e1000e/`: MAC-version detect (TxConfig), PHY init, RX/TX descriptor rings, polled. Then `ns_*` runs over it. | [est] 1,000-1,500 lines, 1-3 weeks. Risk in per-chip PHY setup: Linux r8169 loads `rtl_nic` firmware patches for many chip versions. r8169 is GPL-2.0, so it can be studied but not copied (licences are David's). | **Not for netboot.** It adds nothing once (a) works. It is only useful for USB/disk boots on a board whose firmware has no network stack. Planned later, if ever. |
| (c) Intel NIC in a PCIe slot | The no-K80 bank-3 has free slots. An Intel card with a UEFI PXE ROM gives the firmware a PXE path plus SNP (used exactly as in (a)). An 82574L is also on BootAI's e1000e list, for non-netboot modes. | ~$10-20 used. Many 82574L desktop cards ship with a legacy-only boot ROM, and the UEFI image is flashed with Intel BootUtil [check the card's ROM before buying]. | **Fallback**, only if §8.2's check shows the BTC-S37 has no UEFI UNDI for the RTL8111. |

### 8.2 Setup-screen checklist

Check these in bank-3's Aptio setup (names vary between builds):

| Setting | Needed value | Why |
|---|---|---|
| Boot mode / CSM | **UEFI only**, CSM off (or at least "Network: UEFI") | A legacy PXE ROM would boot in BIOS mode and can't load an `.efi` |
| Network stack | **Enabled**, **IPv4 PXE** on (IPv6 off) | UEFI PXE (PxeBcDxe) |
| Onboard LAN / "LAN PXE OpROM" | Enabled, **UEFI** policy | The NIC's UEFI UNDI driver must load |
| HTTP Boot | on if offered (optional) | §4.1 |
| Secure Boot | **Off** | `bootai.efi` is unsigned |
| Boot order | UEFI IPv4 network first; disk later (Phase 1b) | |
| Restore on AC power loss | **Power On** | §7.3 |
| Fast Boot | off while bringing up | Some fast-boot modes skip NIC init |
| Wake on LAN | optional | A spare way back from "off" |
| RAM | record the size | decides the largest model (§5.6) |
| **UEFI IPv4 PXE entry for the Realtek** | after enabling the network stack, a boot entry like "UEFI: IPv4 Realtek PCIe GBE Family Controller" appears | **The (a)/(c) test.** If it appears, (a) is confirmed. If it doesn't, with CSM off and the network stack on, it's (c). |
| Security / TPM | record only | EFI_RNG_PROTOCOL availability is probed in software (§6.2) |

**If the Realtek has no UEFI PXE:** option (c) in §8.1. It's a purchase only if the check fails.

## 9. Parts and setup for bank-3 (David)

| Item | Need | Cost [est] |
|---|---|---|
| Ethernet cable, bank-3 to a free G5 port | required | have one / ~$5 |
| Monitor + keyboard | first BIOS setup only | borrow |
| Shelly Plug US Gen4 (or the USB relay alternative) | recommended (§7.3, decision card) | ~$20 (relay ~$5-10) |
| Intel UEFI-PXE NIC | only if the §8.2 Realtek check fails (§8.1 (c)) | ~$10-20 used |
| SATA SSD/HDD | Phase 1b only | a spare |
| No USB stick, no OS disk | — | — |

David's setup steps: set §8.2 in the board's setup; cable it to G5; read its MAC (on the setup screen, or from the dnsmasq log on the
first PXE attempt; the plan's 1.5 reads it from the log for him); plug in the smart plug; add the `bank3` SSH alias.

## 10. Phase 1b: disks and installing to disk (after netboot works)

### 10.1 Where disks stand [fact]

- `install` (`efi/install.c`, about 2,300 lines) wipes the largest internal disk found through **firmware `EFI_BLOCK_IO_PROTOCOL`**. It
  writes a GPT with a 100 MB FAT32 ESP plus a raw BTAI partition (a TOC + contiguous weights), or an MBR with DUET boot0/boot1f32 for
  legacy boards. Then it copies files from the USB, checks CRC32s, and writes `Boot0001`/`BootOrder`.
- BootAI has **no disk driver of its own** (no AHCI or NVMe code). It relies on the firmware's BlockIO.
- On the Dell E6510 the install's data verified bit-for-bit, but **booting from the HD gave a blank screen**. Six layouts were
  tried (`docs/research/hddInstalldebug.md`). Open hypotheses: the firmware can't resolve a device path that has only an HD node (H2),
  or it only finds ESPs during POST (H5). The DUET route was added after that.

### 10.2 What "disk drivers working properly" means here

1. **Enumerate on bank-3:** list BlockIO handles, their media (removable, block size, last LBA), and PCI mass-storage controllers
   (class 01: 0106 AHCI, 0108 NVMe, 0101 IDE). Print which controllers have **no** BlockIO: the firmware has no driver for them.
   New `disks` command (extends `hdinfo`).
2. **Use the firmware's BlockIO when it is there** (most UEFI boards cover AHCI, and 2015+ boards NVMe). That is the cheap path.
3. **Own driver only where the firmware lacks one:** `ba_ahci` (AHCI 1.3: HBA reset, port start, IDENTIFY, READ/WRITE DMA EXT with
   one command slot, polled) and/or `ba_nvme` (admin + one I/O queue pair, polled). Either one publishes a BlockIO on a new handle,
   so `install.c` and `ba_raw_read_entry` work unchanged. Which one is decided by step 1 on bank-3. Neither is built speculatively.
4. **Write safety:** writes only to the disk `install` picked, after the explicit confirmation (or `install --yes` from the API),
   never to the boot device (the existing LoadedImage check). Under netboot there is no boot device, so the rule is "never a disk
   holding a partition table the user hasn't named" (`install --disk N`).

### 10.3 Install over the network

`install` today copies files off the USB (`preread_file`). Under netboot it takes them from the boot server: `bootai.efi` (good),
`vocab.btv` and `model.btw` via `ba_http_fetch` + SHA-256, then writes the same layout. `wifi.conf` on the ESP is replaced by a copy
of `bootai.conf`.

### 10.4 Netboot code, disk weights (the useful hybrid)

With a disk installed, a netbooted BootAI loads weights from the raw BTAI partition (`ba_raw_read_entry`) instead of HTTP, when the
TOC's SHA-256 matches the manifest. The code still comes from G5 on every boot, so builds iterate as fast as before, and big weights
load from local disk. Boot order stays **network first, disk second**. The disk is also the fallback boot when G5 is down (§7.4).
That needs the HD boot to actually work on bank-3's firmware, which is where the Dell's open hypotheses get tested: full device path
from the disk's own `DevicePath` (H2), the removable-media fallback path `\EFI\BOOT\BOOTX64.EFI` with no `Boot####` (H5).

## 11. Later phases (named only)

From `bootai-k80-research.md` §5. Each needs bank-3 with a K80 fitted, which network boot + SSH + the watchdog make cheap to iterate:

- **K0 Probe:** list dies, BARs and bridge windows; PMC_BOOT_0, the POSTed bit, PSTRAPS, PLL clocks; dump the VBIOS to G5 (HTTP PUT or
  the UDP/SSH channel, since there is no disk).
- **K1 Devinit + VRAM**, **K2 MMU + channel + copy engine**, **K3 graphics/compute + vector-add** (the go/no-go), **K4 matvec**,
  **K5 one layer**, **K6 whole model**, **K7 reclock** (optional).
- The research report's open questions (where K0 runs, ECC, the firmware source) are asked when those phases are planned, not now.

## 12. Testing

- **QEMU, headless (no window, fixed timeout):** `test/netboot/qemu_netboot.sh` runs `qemu-system-x86_64 -display none -serial
  file:build/scratch/serial.log` with OVMF built with `NETWORK_ENABLE=TRUE NETWORK_IP4_ENABLE=TRUE NETWORK_HTTP_BOOT_ENABLE=TRUE`
  (stock Homebrew OVMF has no network stack, `docs/architecture/networking.md`). It uses user-mode networking with QEMU's built-in
  TFTP (`-netdev user,tftp=build/netboot/tftp,bootfile=bootai.efi`) and a local busybox-style static server for the HTTP side
  (`guestfwd`, or the host on 10.0.2.2). It passes when the serial log shows the markers `netboot: mode`, `netboot: config ok`,
  `model: sha256 ok` and `serve: 8080`, and `/api/health` answers through `hostfwd`. It is headless, so it doesn't break the "never
  run QEMU interactively" rule. A fixed timeout kills only the QEMU pid it started.
- **Red proofs:** a corrupted model byte must fail the SHA-256 check. A missing `bootai.conf` must leave the API locked. A deliberately
  hanging build must be reset by the watchdog (QEMU's OVMF honours `SetWatchdogTimer` [check]). A `test.efi` that fails `LoadImage`
  must leave the old image serving.
- **OVMF with networking** is built from EDK2 source once, as a `--label cpu` scheduler job on G5/sp7 (`--ops`). The `.fd` files go in
  the repo's ignored `build/ovmf/`, with the exact EDK2 tag and build command recorded here when done.
- **Real board:** bank-3 with David: PXE → serving, the timed model fetch, `reboot`, `reboot test`, watchdog reset, smart-plug cycle.
- **Host unit tests** (`test/host/`, C, built for macOS): `ba_sha256` vectors, the `bootai.conf` parser, the manifest parser, the HTTP
  response header parser (Content-Length, refusing chunked) against truncated and oversized input.

## 13. Numbers to measure (filled in as built)

| What | Target / guess | Measured |
|---|---|---|
| Power-on to PXE request | firmware-bound | — |
| TFTP `bootai.efi` | ~1 s [est] | — |
| Boot to `serve` up (no model) | < 10 s after load [est] | — |
| Model fetch, 0.5B Q8 / 3B Q8 | 20-60 MB/s [est] | — |
| Watchdog reset to serving again | timeout + boot | — |
| Smart-plug cycle to serving again | ~10 s off + POST + boot | — |

## 14. Open (David)

1. **Remote power fallback:** the Shelly Plug US Gen4 (~$20, recommended), a USB relay on the reset header (~$5-10, needs wiring), or
   neither (watchdog only, manual power). Decision card.
2. **Monocypher in BootAI** (`bootai_ssh_spec.md` §11.1): blocks stage B only. Stage A and all of netboot don't need it. Decision card.
3. Board: **resolved**. It is a BTC-S37 like bank-1 (§8). The open item is only the §8.2 Realtek UEFI PXE check at setup.
4. Still open from the ssh spec, not needed for Phase 1: §11.3 (the HTTP API once SSH exists).

## 15. Where it lives

| Component | Repo / place | Public / private |
|---|---|---|
| Netboot mode, `ns_tcp_connect`, `ba_http_fetch`, watchdog, UDP log, `disks`, `ba_ahci`/`ba_nvme` | `dcherrera/bootai` (`efi/`) | public |
| `tools/netboot_deploy.sh`, `tools/bank3.sh`, `tools/netboot/logrecv.c`, `test/netboot/`, `test/host/` | `dcherrera/bootai` | public |
| dnsmasq drop-in, `bootai-http.service`, `bootai-log.service` (templates) | `dcherrera/bootai` `tools/netboot/g5/` | public (no MACs or secrets; the MAC is filled in on G5) |
| `/data/g5store/netboot/` tree, `bootai.conf` (token), plug password | G5 only | private, never committed |
| `config/authorized_keys` | build tree, git-ignored | private |
| `~/.ssh/config` `bank3` alias | David's Mac | private |
