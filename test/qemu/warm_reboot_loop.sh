#!/bin/bash
# warm_reboot_loop.sh — headless QEMU: N warm reboots over the management API
# (POST /api/cmd reboot = ResetSystem(EfiResetWarm)); every boot must answer /health within LIMIT s.
#
#   make efi DEBUG_REMOTE=1 && test/qemu/warm_reboot_loop.sh
#   make efi DEBUG_REMOTE=1 NET_FAULT_DROP_TX=1 && FAULT=1 test/qemu/warm_reboot_loop.sh
#
# FAULT=1 expects a NET_FAULT_DROP_TX=1 build: every boot loses its first frame (the DHCP DISCOVER), as
# when the peer's port does not forward yet after our link reset; each boot must still get its lease
# (DHCP retransmission) and say so ("DISCOVER again").
# Env: EFI (default all_bootai.efi), N reboots (default 5), LIMIT s per boot (default 45), NIC (default
#      rtl8139: BootAI's rtl8111 driver; e1000e), OUT (default build/qemu), HPORT (default 18491).
# Starts one QEMU and kills only that pid.
set -u
EFI=${EFI:-all_bootai.efi}
N=${N:-5}
LIMIT=${LIMIT:-45}
NIC=${NIC:-rtl8139}
OUT=${OUT:-build/qemu}
HPORT=${HPORT:-18491}
FAULT=${FAULT:-0}

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi DEBUG_REMOTE=1)"; exit 2; }

esp="$OUT/esp-warmloop"
rm -rf "$esp"
mkdir -p "$esp/EFI/BOOT"
cp "$EFI" "$esp/EFI/BOOT/BOOTX64.EFI"
printf 'serve=8080\n' > "$esp/wifi.conf"
cp "$vars_src" "$OUT/vars-warmloop.fd"
log="$OUT/serial-warmloop.log"
rm -f "$log"

"$qemu" -nodefaults -machine q35 -cpu max -m 1024 -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars-warmloop.fd" \
    -drive format=raw,file=fat:rw:"$esp" \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$HPORT-:8080 -device "$NIC,netdev=n0,romfile=" \
    -serial file:"$log" 2>"$OUT/qemu-warmloop.err" </dev/null &
pid=$!

boots() { local n; n=$(grep -c "DHCP: starting" "$log" 2>/dev/null); echo "${n:-0}"; }

# Wait for boot number $1 (1-based) to answer /health; prints the seconds it took
wait_up() {
    local want=$1 t0=$SECONDS
    while (( SECONDS - t0 < LIMIT )); do
        kill -0 "$pid" 2>/dev/null || return 1
        if (( $(boots) >= want )) && curl -s --max-time 2 "http://127.0.0.1:$HPORT/health" | grep -q ok; then
            echo $(( SECONDS - t0 ))
            return 0
        fi
        sleep 1
    done
    return 1
}

ok=1
for (( i = 1; i <= N + 1; i++ )); do
    if s=$(wait_up "$i"); then
        echo "  boot $i: /health answered ${s}s after the reboot"
    else
        echo "FAIL: boot $i did not answer /health within ${LIMIT}s"
        ok=0
        break
    fi
    (( i <= N )) || break
    curl -s --max-time 5 -d '{"cmd":"reboot"}' "http://127.0.0.1:$HPORT/api/cmd" >/dev/null
done
if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi

acks=$(grep -c "DHCP: ACK" "$log")
fails=$(grep -c "Custom DHCP failed" "$log")
retries=$(grep -c "DHCP: DISCOVER again" "$log")
faulted=$(grep -c "TEST BUILD drops the first TX frames" "$log")
echo "  serial: $(boots) boots, $acks leases, $fails DHCP failures, $retries DISCOVER retransmissions"
(( ok )) && (( acks == N + 1 && fails == 0 )) || ok=0
if (( FAULT )); then
    (( faulted == N + 1 && retries >= N + 1 )) || { echo "FAIL: FAULT=1 needs a NET_FAULT_DROP_TX build, a retransmission per boot"; ok=0; }
else
    (( faulted == 0 )) || { echo "FAIL: fault build without FAULT=1"; ok=0; }
fi
if (( ok )); then echo "PASS (warmloop $NIC, $N warm reboots$( (( FAULT )) && echo ', first DISCOVER lost every boot'))"; exit 0; fi
echo "FAIL (warmloop $NIC); log $log:"
grep -E "rtl8111|DHCP|Network|Rebooting" "$log" | tr -d '\r' | tail -25
exit 1
