#!/bin/sh
# qemu_pxe_duet.sh — headless QEMU test of the legacy network boot chain:
#   SeaBIOS -> NIC PXE ROM -> TFTP undionly.kpxe -> embedded script ->
#   bootai.ipxe -> memdisk + DUET image -> DUET -> BootAI
#
# QEMU's user network is the DHCP + TFTP server (10.0.2.2). No window:
# -display none, the monitor is a unix socket in the build dir. Pass = BootAI's
# log ring in guest RAM holds "done (1024 bytes)": BootAI mounted the memdisk
# volume and read its 1024-byte conf slot (the line is composed at run time;
# the binary holds only the pieces).
#
# Usage: test/netboot/qemu_pxe_duet.sh UNDIONLY.kpxe MEMDISK BOOTAI.efi [TIMEOUT_S] [--http]
#   --http  also type "serve" at BootAI's prompt and require GET /health to
#           answer through a QEMU port forward (needs a NIC path under DUET:
#           DUET_BOOT=duet/bootX64-blockio-snp16 for BiosSnp16)
# Env: DUET_BOOT  passed to mkimage.sh (default duet/bootX64-blockio)
# Exit: 0 pass, 1 fail, 2 usage.
set -u

undionly=${1:-}; memdisk=${2:-}; efi=${3:-}; timeout=${4:-90}; http=0
[ "${5:-}" = "--http" ] && http=1
hport=18080
if [ -z "$undionly" ] || [ -z "$memdisk" ] || [ -z "$efi" ]; then
    echo "usage: qemu_pxe_duet.sh UNDIONLY.kpxe MEMDISK BOOTAI.efi [TIMEOUT_S] [--http]" >&2
    exit 2
fi

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
work="$root/build/netboot/qemu"
tftp="$work/tftp"
rm -rf "$work"
mkdir -p "$tftp/good"

cp "$undionly" "$tftp/undionly.kpxe"
cp "$memdisk" "$tftp/memdisk"
sed 's|@BASE@|tftp://${next-server}/|' "$root/tools/netboot/bootai.ipxe.in" > "$tftp/bootai.ipxe"
DUET_BOOT=${DUET_BOOT:-$root/duet/bootX64-blockio} "$root/tools/netboot/mkimage.sh" "$tftp/good/bootai-duet.img.gz" "$efi" >"$work/mkimage.log" 2>&1 || {
    echo "FAIL: mkimage"; cat "$work/mkimage.log"; exit 1; }

mon="$work/mon.sock"
qemu-system-x86_64 -machine pc -cpu Nehalem -m 1G -display none -vga std \
    -boot n -no-reboot \
    -netdev "user,id=n0,tftp=$tftp,bootfile=undionly.kpxe,hostfwd=tcp:127.0.0.1:$hport-:8080" \
    -device rtl8139,netdev=n0 \
    -monitor "unix:$mon,server,nowait" >"$work/qemu.log" 2>&1 &
qpid=$!
[ "$qpid" -gt 0 ] || { echo "FAIL: qemu did not start"; exit 1; }

stop_qemu() {
    if [ "$qpid" -gt 0 ] && kill -0 "$qpid" 2>/dev/null; then
        kill "$qpid" 2>/dev/null
        wait "$qpid" 2>/dev/null
    fi
}
trap stop_qemu EXIT INT TERM

mon_cmd() { printf '%s\n' "$1" | nc -U -w "${2:-3}" "$mon" >/dev/null 2>&1; }

result=1
t=0
while [ "$t" -lt "$timeout" ]; do
    sleep 10
    t=$((t + 10))
    kill -0 "$qpid" 2>/dev/null || { echo "FAIL: qemu exited early"; cat "$work/qemu.log"; break; }
    rm -f "$work/ram.bin"
    mon_cmd "pmemsave 0 0x40000000 \"$work/ram.bin\"" 60   # synchronous: keep the socket open until done
    if [ -f "$work/ram.bin" ] && LC_ALL=C grep -a -q "done (1024 bytes)" "$work/ram.bin"; then
        echo "PASS: BootAI up on the memdisk volume after ~${t}s"
        result=0
        break
    fi
done
[ "$result" -eq 0 ] || echo "FAIL: no BootAI console marker within ${timeout}s"

if [ "$result" -eq 0 ] && [ "$http" -eq 1 ]; then
    sleep 20   # network init + DHCP finish before the REPL reads keys
    for k in s e r v e ret; do mon_cmd "sendkey $k"; done
    result=1
    t=0
    while [ "$t" -lt 60 ]; do
        sleep 5
        t=$((t + 5))
        if curl -s -m 5 -o "$work/health.txt" "http://127.0.0.1:$hport/health" && [ -s "$work/health.txt" ]; then
            echo "PASS: BootAI answered GET /health over the DUET NIC path: $(head -c 80 "$work/health.txt")"
            result=0
            break
        fi
    done
    [ "$result" -eq 0 ] || echo "FAIL: /health did not answer within 60s"
fi
mon_cmd "screendump $work/screen.png -f png"
sleep 1
rm -f "$work/ram.bin"
exit "$result"
