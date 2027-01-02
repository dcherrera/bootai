#!/bin/bash
# gpu_boot.sh — the `gpu` probe commands in headless QEMU, over SSH (K80 Phase 0).
# QEMU has no NVIDIA device model, so this checks the parts a real board needs besides the
# die: the 0xCF8 scan walks behind a PCIe root port and a PCI bridge, firmware handles are
# matched, and every gpu command answers "no GPU" cleanly with BootAI still serving.
# The die itself is covered by test/host/nv (make test-nv).
#
#   test/qemu/gpu_boot.sh
#
# Env: EFI (default all_bootai.efi), TIMEOUT (default 180 s), OUT (default build/qemu),
#      SPORT host port for 22 (default 18432). Starts one QEMU and kills only that pid.
set -u
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-180}
OUT=${OUT:-build/qemu}
SPORT=${SPORT:-18432}
MAC=52:54:00:12:34:58
SEED=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff   # test only

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }

K="$OUT/gpu"
E="$OUT/esp-gpu"
rm -rf "$E" "$K"
mkdir -p "$E/EFI/BOOT" "$K"
ssh-keygen -q -t ed25519 -N '' -C qemu-gpu -f "$K/id" || exit 2
printf 'ssh=1\nssh_host_seed=%s\nssh_key=%s\n' "$SEED" "$(cat "$K/id.pub")" > "$E/wifi.conf"
cp "$EFI" "$E/EFI/BOOT/BOOTX64.EFI"
cp "$vars_src" "$OUT/vars-gpu.fd"
log="$OUT/serial-gpu.log"
fifo="$OUT/in-gpu"
rm -f "$log" "$fifo"
mkfifo "$fifo"
exec 3<>"$fifo"

# root port (bus 1) -> PCIe-to-PCI bridge (bus 2) -> test device at 02:01.0
"$qemu" -nodefaults -machine q35 -cpu max -m 1024 -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars-gpu.fd" \
    -drive format=raw,file=fat:rw:"$E" \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$SPORT-:22 \
    -device "rtl8139,netdev=n0,mac=$MAC,romfile=" \
    -device pcie-root-port,id=rp1,bus=pcie.0,chassis=1,slot=1 \
    -device pcie-pci-bridge,id=br1,bus=rp1 \
    -device pci-testdev,bus=br1,addr=1 \
    -serial stdio <&3 >"$log" 2>"$OUT/qemu-gpu.err" &
pid=$!
cleanup() { if (( pid > 0 )) && kill -0 "$pid" 2>/dev/null; then kill "$pid"; wait "$pid" 2>/dev/null; fi; }
trap cleanup EXIT
trap 'exit 1' INT TERM

have() { tr -d '\r' < "$log" | grep -Eq "$1"; }
wait_for() {   # pattern, seconds
    for (( t = 0; t < $2; t++ )); do
        have "$1" && return 0
        kill -0 "$pid" 2>/dev/null || return 1
        sleep 1
    done
    return 1
}
fails=0
ok()   { echo "ok   (gpu) $1"; }
fail() { echo "FAIL (gpu) $1"; fails=$((fails + 1)); }
S() {   # cmd... ; stdout -> $K/out, sets rc
    ssh -F /dev/null -o UserKnownHostsFile="$K/known_hosts" -o StrictHostKeyChecking=accept-new \
        -o IdentitiesOnly=yes -o IdentityAgent=none -o BatchMode=yes -o ConnectTimeout=20 \
        -o WarnWeakCrypto=no -i "$K/id" -p "$SPORT" bootai@127.0.0.1 "$@" >"$K/out" 2>"$K/err" </dev/null
    rc=$?
    tr -d '\r' < "$K/out" > "$K/out.txt"
}
out_has() { grep -Eq "$1" "$K/out.txt"; }

if ! wait_for "ssh: listening on port 22" "$TIMEOUT"; then
    fail "no 'ssh: listening' in $TIMEOUT s"
else
    sleep 1
    S gpu pci
    sed 's/^/  /' "$K/out.txt"
    [[ $rc == 0 ]] && out_has "00:1f.0 \[8086:2918\]" && ok "pci: q35 LPC found" || fail "pci rc=$rc"
    out_has "bridge bus 01-02" && ok "pci: root port with buses 01-02" || fail "pci: no root port"
    out_has "01:00.0 \[1b36:000e\].*bridge bus 02-02" && ok "pci: PCIe-to-PCI bridge on bus 1" || fail "pci: no bridge on bus 1"
    out_has "02:01.0 \[1b36:0005\]" && ok "pci: test device behind two bridges (bus 2)" || fail "pci: bus 2 not scanned"
    out_has "no handle" && fail "pci: a function without a firmware handle in OVMF" || ok "pci: every function has its OVMF handle"
    S gpu
    [[ $rc == 0 ]] && out_has "0 NVIDIA GPU\(s\)" && ok "gpu: none found" || fail "gpu rc=$rc $(cat "$K/out.txt")"
    S gpu probe
    out_has "no NVIDIA GPU found" && ok "probe: none" || fail "probe: $(cat "$K/out.txt")"
    S gpu vbios
    out_has "no NVIDIA GPU found" && ok "vbios: none" || fail "vbios: $(cat "$K/out.txt")"
    S gpu clocks 0
    out_has "no such die" && ok "clocks 0: no such die" || fail "clocks: $(cat "$K/out.txt")"
    for c in "falcon 0 probe" "falcon 0 ctxctl" "ring 0 start" "gr 0 on" "wr 0 0x200 0" \
             "devinit 0" "devinit 0 parse" "devinit 0 run" "gr 0 pgob" "vram 0" "vram 0 test 1" \
             "mmu 0" "fifo 0" "fifo 0 init" "fifo 0 test" "ce 0 test" "ce 0 vram 8" "gr 0 ctx" "gr 0 compute" "gr 0 kernel" "gr 0 kernel 4" "matvec 0 64 64" "matvec 0 qwen" \
             "qwen 0" "qwen 0 math 64" "qwen 0 load" "qwen 0 load f32" "qwen 0 verify" "qwen 0 layer 2" "qwen 0 check 2" "qwen 0 on" "qwen 0 prof" \
             "pstate 0" "clk 0 measure" "clk 0 boot" "clk 0 set 0x0f" "ram 0" "ram 0 init" "ram 0 plan 2505000" \
             "ram 0 set 2505000" "reclock 0"; do
        S gpu $c
        out_has "no such die" && ok "$c: no such die" || fail "$c: $(cat "$K/out.txt")"
    done
    S gpu frob
    out_has "usage: gpu" && ok "bad verb: usage" || fail "usage: $(cat "$K/out.txt")"
    S meminfo
    [[ $rc == 0 ]] && grep -q "MB" "$K/out.txt" && ok "still serving after the gpu commands" || fail "meminfo rc=$rc"
fi

if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
exec 3>&-
rm -f "$fifo"
if (( fails )); then
    echo "FAIL (gpu): $fails check(s); serial log $log"
    exit 1
fi
echo "PASS (gpu)"
