#!/bin/bash
# rtl8139_boot.sh — headless QEMU boot of BootAI with a Realtek rtl8139 (C+ mode)
#
#   test/qemu/rtl8139_boot.sh probe   # no option ROM: BootAI's rtl8111 driver must take the NIC
#   test/qemu/rtl8139_boot.sh owned   # QEMU's iPXE ROM binds the NIC: the driver must skip it
#   test/qemu/rtl8139_boot.sh arp     # types "rtl8111 arp" on the console; the frame must be on the wire
#   test/qemu/rtl8139_boot.sh reset   # "rtl8111 reset", then "rtl8111 arp": frames still flow after a re-init
#   test/qemu/rtl8139_boot.sh http    # DHCP over the rtl8111 stack, "serve 8080", HTTP + mgmt API via hostfwd
#   test/qemu/rtl8139_boot.sh latelink # link down at probe, up once the probe gave up: net waits, then DHCP
#   test/qemu/rtl8139_boot.sh load    # "serve 8080", then build/test/httpload: parallel clients, 0 failures,
#                                     # server first byte (pcap: request in -> first reply byte out) p99 <= FIRST_MS
#                                     # (LOAD="-c 8 -P 8 -n 10000 -p /health", FIRST_MS=5)
#   test/qemu/rtl8139_boot.sh e1000e  # regression: an e1000e NIC still gets its lease; rtl8111 stays out
#   test/qemu/rtl8139_boot.sh relocs  # efi/reloc.c applied the relocations at entry; "memmap" prints its
#                                     # type names (a table of string pointers: blank when unrelocated)
#
# Env: EFI (default all_bootai.efi), TIMEOUT seconds (default 120), OUT dir (default build/qemu),
#      HPORT host port for hostfwd (default 18471), API=open when the build has DEBUG_REMOTE=1,
#      SOAK=N (http mode, API=open): also run test/net/rtl8111_check.sh with an N-second soak.
# Passes when every expected marker is in the serial log and no forbidden one is.
# Starts one QEMU and kills only that pid.
set -u
mode=${1:-probe}
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-120}
OUT=${OUT:-build/qemu}
MAC=52:54:00:12:34:56
HPORT=${HPORT:-18471}
API=${API:-locked}
nic=rtl8139
mon=none   # QEMU monitor; latelink drives set_link through a unix socket
linkup=""  # latelink: the log line that brings the link up

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }

rom="romfile="
cmds=()    # console commands, typed in order
gates=()   # the log line each one waits for
deny=("owned by a firmware driver")
case $mode in
    probe) want=("rtl8111: \[10ec:8139\]" "rtl8111: RTL8139C\+ XID 748" "rtl8111: MAC $MAC"
                 "rtl8111: RX/TX rings ready" "rtl8111: waiting for link UP 100 Mbps") ;;
    owned) rom=""
           want=("rtl8111: \[10ec:8139\].*owned by a firmware driver, skipped")
           deny=("rtl8111: reset OK") ;;
    arp)   cmds=("rtl8111 arp"); gates=("Commands:")
           want=("rtl8111: ARP sent \(28 bytes, src=$MAC\)") ;;
    reset) cmds=("rtl8111 reset" "rtl8111 arp"); gates=("Commands:" "rtl8111: up again")
           want=("rtl8111: up again" "rtl8111: ARP sent \(28 bytes, src=$MAC\)") ;;
    http)  cmds=("serve 8080"); gates=("Commands:")
           want=("using rtl8111 custom stack" "DHCP: ACK .*IP 10\.0\.2\.15" "HTTP server listening") ;;
    latelink) mon="unix:$OUT/mon-$mode.sock,server=on,wait=off"; linkup="NO LINK"
           want=("rtl8111: waiting for link.*NO LINK" "rtl8111: waiting for link.*UP 100" "using rtl8111 custom stack"
                 "DHCP: ACK .*IP 10\.0\.2\.15")
           deny=("Custom DHCP failed") ;;
    load)  cmds=("serve 8080"); gates=("Commands:")
           want=("using ${NIC:-rtl8111} custom stack" "DHCP: ACK .*IP 10\.0\.2\.15" "HTTP server listening")
           [[ ${NIC:-rtl8111} == e1000e ]] && nic=e1000e ;;
    relocs) cmds=("memmap"); gates=("Commands:")
           want=("relocations: [0-9]+ applied" "  LoaderCode " "  Free       ")
           deny=("relocations not applied") ;;
    e1000e) nic=e1000e
           want=("using e1000e custom stack" "DHCP: ACK .*IP 10\.0\.2\.15")
           deny=("rtl8111: \[" "using rtl8111") ;;
    *) echo "usage: $0 probe|owned|arp|reset|http|latelink|load|e1000e|relocs"; exit 2 ;;
esac

rm -rf "$OUT/esp"
mkdir -p "$OUT/esp/EFI/BOOT"
cp "$EFI" "$OUT/esp/EFI/BOOT/BOOTX64.EFI"
cp "$vars_src" "$OUT/vars.fd"
log="$OUT/serial-$mode.log"
pcap="$OUT/net-$mode.pcap"
fifo="$OUT/in-$mode"
rm -f "$log" "$pcap" "$fifo"
mkfifo "$fifo"
exec 3<>"$fifo"          # console input; held open so QEMU never sees EOF

dev="$nic,netdev=n0,mac=$MAC"
# load: one host port per client (HPORT..HPORT+7): slirp's hostfwd listens with a backlog of 1
fwd=",hostfwd=tcp:127.0.0.1:$HPORT-:8080"
if [[ $mode == load ]]; then for i in 1 2 3 4 5 6 7; do fwd="$fwd,hostfwd=tcp:127.0.0.1:$((HPORT + i))-:8080"; done; fi
[[ -n $rom ]] && dev="$dev,$rom"

"$qemu" -nodefaults -machine q35 -cpu max -m 1024 -display none -monitor "$mon" \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars.fd" \
    -drive format=raw,file=fat:rw:"$OUT/esp" \
    -netdev "user,id=n0$fwd" -device "$dev" \
    -object filter-dump,id=fd0,netdev=n0,file="$pcap" \
    -serial stdio <&3 >"$log" 2>"$OUT/qemu-$mode.err" &
pid=$!
monitor() { echo "$1" | nc -U -w 1 "$OUT/mon-$mode.sock" >/dev/null 2>&1; }
if [[ -n $linkup ]]; then
    for (( w = 0; w < 50; w++ )); do [[ -S $OUT/mon-$mode.sock ]] && break; sleep 0.1; done
    monitor "set_link n0 off"
fi

have() { grep -Eq "$1" "$log"; }
done_markers() {
    for m in "${want[@]}"; do have "$m" || return 1; done
    return 0
}

ok=0
typed=0
for (( t = 0; t < TIMEOUT; t++ )); do
    if (( typed < ${#cmds[@]} )) && have "${gates[$typed]}"; then
        sleep 1
        printf '%s\r' "${cmds[$typed]}" >&3
        typed=$((typed + 1))
    fi
    if [[ -n $linkup ]] && have "$linkup"; then monitor "set_link n0 on"; linkup=""; fi
    if done_markers; then ok=1; break; fi
    kill -0 "$pid" 2>/dev/null || break
    (( ${#cmds[@]} == 0 )) && have "Commands:" && ! done_markers && break   # REPL reached without the markers
    sleep 1
done
sleep 2   # let a forbidden line after the markers land

if [[ $mode == http && $ok == 1 ]]; then
    # through the driver: the HTTP server, then the management API
    h=$(curl -s --max-time 15 "http://127.0.0.1:$HPORT/health")
    echo "  GET /health -> $h"
    [[ $h == *'"status"'* || $h == *'"ok"'* ]] || { echo "FAIL ($mode): /health"; ok=0; }
    code=$(curl -s --max-time 15 -o "$OUT/api-health.json" -w '%{http_code}' "http://127.0.0.1:$HPORT/api/health")
    echo "  GET /api/health -> $code $(cat "$OUT/api-health.json" 2>/dev/null | cut -c1-120)"
    if [[ $API == open ]]; then
        [[ $code == 200 ]] || { echo "FAIL ($mode): /api/health not 200"; ok=0; }
        m=$(curl -s --max-time 15 -d '{"cmd":"meminfo"}' "http://127.0.0.1:$HPORT/api/cmd")
        echo "  POST /api/cmd meminfo -> $(echo "$m" | cut -c1-120)"
        [[ $m == *'"ok":true'* ]] || { echo "FAIL ($mode): /api/cmd"; ok=0; }
    else
        [[ $code == 403 ]] || { echo "FAIL ($mode): /api/health should be 403 without a token"; ok=0; }
    fi
    if [[ $API == open && -n ${SOAK:-} ]]; then
        # the board check the hardware runs, against the emulated chip
        XID=748 LINK="100 Mbps half-duplex" bash test/net/rtl8111_check.sh "http://127.0.0.1:$HPORT" "$SOAK" \
            | sed 's/^/  /'
        [[ ${PIPESTATUS[0]} == 0 ]] || ok=0
    fi
fi
if [[ $mode == load && $ok == 1 ]]; then
    # parallel clients through the stack: every request a whole 200, first byte fast
    load=${LOAD:--c 8 -P 8 -n 10000 -p /health}
    # shellcheck disable=SC2086
    build/test/httpload 127.0.0.1 "$HPORT" $load >"$OUT/load.txt" 2>&1
    rc=$?
    cat "$OUT/load.txt"
    (( rc == 0 )) || { echo "FAIL ($mode): httpload exit $rc"; ok=0; }
    if [[ $API == open ]]; then
        # the management API still answers after the load (its output comes back through the log buffer)
        m=$(curl -s --max-time 15 -d '{"cmd":"meminfo"}' "http://127.0.0.1:$HPORT/api/cmd")
        echo "  after the load, POST /api/cmd meminfo -> $(echo "$m" | cut -c1-100)"
        [[ $m == *'"ok":true'* && $m != *'"output":""'* ]] || { echo "FAIL ($mode): /api/cmd answers empty after the load"; ok=0; }
    fi
fi
if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
exec 3>&-
rm -f "$fifo"

for m in "${deny[@]}"; do
    if have "$m"; then echo "FAIL ($mode): forbidden line: $m"; ok=0; fi
done
if [[ ($mode == arp || $mode == reset) && $ok == 1 ]]; then
    # the frame must really have left the NIC: broadcast ARP from our MAC, padded to 60
    wire=$(tcpdump -nn -e -r "$pcap" 2>/dev/null | grep -E "$MAC > ff:ff:ff:ff:ff:ff, ethertype ARP .*length 60")
    if [[ -z $wire ]]; then echo "FAIL ($mode): no 60-byte ARP from $MAC in $pcap"; ok=0
    else echo "  wire: $wire"; fi
fi
if [[ $mode == load && -s $pcap ]]; then
    # on the guest's wire (slirp adds ms of its own before the request reaches it):
    # no RST from BootAI, and the time from a request's first segment to the first reply byte
    rst=$(tcpdump -nn -r "$pcap" 'src host 10.0.2.15 and tcp[tcpflags] & tcp-rst != 0' 2>/dev/null | wc -l | tr -d ' ')
    fb=$(tcpdump -nn -tt -r "$pcap" 'tcp port 8080' 2>/dev/null | awk '
        { split($3, s, "."); split($5, d, "."); sp = s[5]; dp = d[5]; sub(":", "", dp)
          len = $NF; if ($0 ~ /length [0-9]+/) { match($0, /length [0-9]+/); len = substr($0, RSTART + 7, RLENGTH - 7) + 0 } else len = 0 }
        dp == 8080 && /Flags \[S\]/ { delete req[sp]; delete got[sp]; next }
        dp == 8080 && len > 0 && !(sp in req) { req[sp] = $1; next }
        sp == 8080 && len > 0 && (dp in req) && !(dp in got) { got[dp] = 1; print ($1 - req[dp]) * 1000 }' | sort -n)
    n=$(echo "$fb" | grep -c .)
    p50=$(echo "$fb" | awk -v n="$n" 'NR == int(n * 0.5 + 0.5) { print; exit }')
    p99=$(echo "$fb" | awk -v n="$n" 'NR == int(n * 0.99 + 0.5) { print; exit }')
    max=$(echo "$fb" | tail -1)
    echo "  wire: $rst RST from BootAI; server first byte ms over $n requests: p50 $p50 p99 $p99 max $max"
    (( rst == 0 )) || { echo "FAIL ($mode): BootAI sent $rst RSTs"; ok=0; }
    awk -v p="${p99:-1e9}" -v m="${FIRST_MS:-5}" 'BEGIN { exit !(p <= m) }' ||
        { echo "FAIL ($mode): server first byte p99 ${p99:-none} ms > ${FIRST_MS:-5} ms"; ok=0; }
fi
if (( ok )); then
    echo "PASS ($mode): $(grep -E 'rtl8111:' "$log" | tr -d '\r' | paste -sd '|' -)"
    exit 0
fi
echo "FAIL ($mode): markers missing after ${TIMEOUT}s; log $log:"
grep -E 'rtl8111|e1000e|Network' "$log" | tr -d '\r' | head -20
exit 1
