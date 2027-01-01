#!/bin/bash
# rtl8139_boot.sh — headless QEMU boot of BootAI with a Realtek rtl8139 (C+ mode)
#
#   test/qemu/rtl8139_boot.sh probe   # no option ROM: BootAI's rtl8111 driver must take the NIC
#   test/qemu/rtl8139_boot.sh owned   # QEMU's iPXE ROM binds the NIC: the driver must skip it
#
# Env: EFI (default all_bootai.efi), TIMEOUT seconds (default 120), OUT dir (default build/qemu).
# Passes when every expected marker is in the serial log and no forbidden one is.
# Starts one QEMU and kills only that pid.
set -u
mode=${1:-probe}
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-120}
OUT=${OUT:-build/qemu}

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }

case $mode in
    probe) rom="romfile="
           want=("rtl8111: \[10ec:8139\]" "rtl8111: RTL8139C\+ XID 748" "rtl8111: MAC 52:54:00:12:34:56" "rtl8111: reset OK")
           deny=("owned by a firmware driver") ;;
    owned) rom=""
           want=("rtl8111: \[10ec:8139\].*owned by a firmware driver, skipped")
           deny=("rtl8111: reset OK") ;;
    *) echo "usage: $0 probe|owned"; exit 2 ;;
esac

rm -rf "$OUT/esp"
mkdir -p "$OUT/esp/EFI/BOOT"
cp "$EFI" "$OUT/esp/EFI/BOOT/BOOTX64.EFI"
cp "$vars_src" "$OUT/vars.fd"
log="$OUT/serial-$mode.log"
: > "$log"

dev="rtl8139,netdev=n0,mac=52:54:00:12:34:56"
[[ -n $rom ]] && dev="$dev,$rom"

"$qemu" -nodefaults -machine q35 -cpu max -m 1024 -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars.fd" \
    -drive format=raw,file=fat:rw:"$OUT/esp" \
    -netdev user,id=n0 -device "$dev" \
    -serial file:"$log" </dev/null >"$OUT/qemu-$mode.out" 2>&1 &
pid=$!

done_markers() {
    for m in "${want[@]}"; do grep -Eq "$m" "$log" || return 1; done
    return 0
}

ok=0
for (( t = 0; t < TIMEOUT; t++ )); do
    if done_markers; then ok=1; break; fi
    kill -0 "$pid" 2>/dev/null || break
    grep -q "Commands:" "$log" && break   # boot reached the REPL without the markers
    sleep 1
done
sleep 2   # let a forbidden line after the markers land
if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi

for m in "${deny[@]}"; do
    if grep -Eq "$m" "$log"; then echo "FAIL ($mode): forbidden line: $m"; ok=0; fi
done
if (( ok )); then
    echo "PASS ($mode): $(grep -E 'rtl8111:' "$log" | tr -d '\r' | paste -sd '|' -)"
    exit 0
fi
echo "FAIL ($mode): markers missing after ${TIMEOUT}s; log $log:"
grep -E 'rtl8111|e1000e|Network' "$log" | tr -d '\r' | head -20
exit 1
