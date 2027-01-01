#!/bin/bash
# autoserve_boot.sh — headless QEMU: serve=PORT in wifi.conf starts the HTTP
# server at boot with nobody typing (netboot / remote boards).
#
#   test/qemu/autoserve_boot.sh on    # wifi.conf has serve=8080: /health must answer, no key typed
#   test/qemu/autoserve_boot.sh off   # no serve= line: BootAI sits at the REPL, /health must NOT answer
#
# OVMF + an e1000e NIC with no option ROM, so only BootAI's own driver owns it (DHCP from QEMU's user net).
# Env: EFI (default all_bootai.efi), TIMEOUT (default 120), OUT (default build/qemu), HPORT (default 18472).
# Starts one QEMU and kills only that pid.
set -u
mode=${1:-on}
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-120}
OUT=${OUT:-build/qemu}
HPORT=${HPORT:-18472}

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }
case $mode in on|off) ;; *) echo "usage: $0 on|off"; exit 2 ;; esac

esp="$OUT/esp-autoserve"
rm -rf "$esp"
mkdir -p "$esp/EFI/BOOT"
cp "$EFI" "$esp/EFI/BOOT/BOOTX64.EFI"
if [[ $mode == on ]]; then printf 'serve=8080\n' > "$esp/wifi.conf"; else printf '# no serve=\n' > "$esp/wifi.conf"; fi
cp "$vars_src" "$OUT/vars-autoserve.fd"
log="$OUT/serial-autoserve-$mode.log"
rm -f "$log"

"$qemu" -nodefaults -machine q35 -cpu max -m 1024 -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars-autoserve.fd" \
    -drive format=raw,file=fat:rw:"$esp" \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$HPORT-:8080 -device e1000e,netdev=n0,romfile= \
    -serial file:"$log" 2>"$OUT/qemu-autoserve-$mode.err" </dev/null &
pid=$!

answered=0
for (( t = 0; t < TIMEOUT; t++ )); do
    kill -0 "$pid" 2>/dev/null || break
    if grep -q "Commands:\|HTTP server listening" "$log" 2>/dev/null; then
        sleep 3
        for try in 1 2 3; do
            h=$(curl -s --max-time 15 "http://127.0.0.1:$HPORT/health")
            [[ -n $h ]] && { answered=1; break; }
        done
        break
    fi
    sleep 1
done
if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi

ok=0
if [[ $mode == on ]]; then
    grep -q "serve: at boot" "$log" && grep -q "HTTP server listening" "$log" && (( answered )) && ok=1
    (( ok )) && echo "PASS (on): served at boot, GET /health -> $h"
else
    grep -q "Commands:" "$log" && ! grep -q "serve: at boot" "$log" && (( ! answered )) && ok=1
    (( ok )) && echo "PASS (off): REPL, nothing served"
fi
(( ok )) && exit 0
echo "FAIL ($mode): log $log:"
grep -E "serve|HTTP|DHCP|Network|Commands" "$log" | tr -d '\r' | head -12
exit 1
