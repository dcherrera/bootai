#!/bin/bash
# ssh_boot.sh — BootAI's SSH server in headless QEMU (ssh plan 4.3), stock OpenSSH from the host.
# The NIC is an rtl8139 with no option ROM, so BootAI's own stack (rtl8111 driver, ns_*) runs it.
#
#   test/qemu/ssh_boot.sh repl    # ssh=1, REPL: exec, exit codes, log, rng (OVMF has RDRAND RNG), shell,
#                                 # wrong key refused, then reboot over SSH: same pinned host key after
#   test/qemu/ssh_boot.sh serve   # ssh=1 + serve=8080: SSH and HTTP at the same time; /health and
#                                 # /v1/models over direct-tcpip (ssh -W, ssh -L), other targets
#                                 # refused, commands still run while an ssh -L is held open
#   test/qemu/ssh_boot.sh tunnel  # mgmt_api=1; lines typed at the REPL grow the log, then serve 8080:
#                                 # a large /api/log (several channel packets) through ssh -W matches its
#                                 # Content-Length and plain HTTP byte for byte; /api/cmd through it
#   test/qemu/ssh_boot.sh rng     # a virtio-rng device: the firmware RNG is used as well
#   test/qemu/ssh_boot.sh jitter  # -cpu Nehalem (no RDRAND, no RNG protocol, like DUET): jitter alone;
#                                 # reports its health numbers; SSH must either run or refuse, never run unseeded
#   test/qemu/ssh_boot.sh off     # ssh=0 (the kill switch): nothing listens on 22
#   test/qemu/ssh_boot.sh nokeys  # ssh=1 without ssh_key=: refuses to start, says why
#
# Env: EFI (default all_bootai.efi), TIMEOUT (default 180 s), OUT (default build/qemu),
#      SPORT / HPORT host ports for 22 / 8080 (default 18422 / 18480), LPORT the ssh -L port (18481).
# Starts one QEMU (and, in serve mode, one ssh -L) and kills only those pids.
set -u
mode=${1:-repl}
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-180}
OUT=${OUT:-build/qemu}
SPORT=${SPORT:-18422}
HPORT=${HPORT:-18480}
LPORT=${LPORT:-18481}
MAC=52:54:00:12:34:57
SEED=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff   # test only

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }

K="$OUT/ssh-$mode"
rm -rf "$OUT/esp" "$K"
mkdir -p "$OUT/esp/EFI/BOOT" "$K"
ssh-keygen -q -t ed25519 -N '' -C qemu-good -f "$K/id_good" || exit 2
ssh-keygen -q -t ed25519 -N '' -C qemu-bad -f "$K/id_bad" || exit 2

conf="$OUT/esp/wifi.conf"
case $mode in
    repl|rng|jitter) printf 'ssh=1\nssh_host_seed=%s\nssh_key=%s\n' "$SEED" "$(cat "$K/id_good.pub")" > "$conf" ;;
    serve)    printf 'serve=8080\nssh=1\nssh_host_seed=%s\nssh_key=%s\n' "$SEED" "$(cat "$K/id_good.pub")" > "$conf" ;;
    tunnel)   printf 'ssh=1\nmgmt_api=1\napi_token=qemu-test-token\nssh_host_seed=%s\nssh_key=%s\n' "$SEED" "$(cat "$K/id_good.pub")" > "$conf" ;;
    off)      printf 'ssh=0\nssh_host_seed=%s\nssh_key=%s\n' "$SEED" "$(cat "$K/id_good.pub")" > "$conf" ;;
    nokeys)   printf 'ssh=1\nssh_host_seed=%s\n' "$SEED" > "$conf" ;;
    *) echo "usage: $0 repl|serve|tunnel|rng|jitter|off|nokeys"; exit 2 ;;
esac
extra=()
[[ $mode == rng ]] && extra=(-device virtio-rng-pci)
cpu=max
[[ $mode == jitter ]] && cpu=Nehalem

cp "$EFI" "$OUT/esp/EFI/BOOT/BOOTX64.EFI"
cp "$vars_src" "$OUT/vars.fd"
log="$OUT/serial-ssh-$mode.log"
fifo="$OUT/in-ssh-$mode"
rm -f "$log" "$fifo"
mkfifo "$fifo"
exec 3<>"$fifo"

"$qemu" -nodefaults -machine q35 -cpu "$cpu" -m 1024 -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars.fd" \
    -drive format=raw,file=fat:rw:"$OUT/esp" \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$SPORT-:22,hostfwd=tcp:127.0.0.1:$HPORT-:8080 \
    -device "rtl8139,netdev=n0,mac=$MAC,romfile=" ${extra[@]+"${extra[@]}"} \
    -serial stdio <&3 >"$log" 2>"$OUT/qemu-ssh-$mode.err" &
pid=$!
lpid=0
cleanup() {
    if (( lpid > 0 )) && kill -0 "$lpid" 2>/dev/null; then kill "$lpid"; wait "$lpid" 2>/dev/null; fi
    if (( pid > 0 )) && kill -0 "$pid" 2>/dev/null; then kill "$pid"; wait "$pid" 2>/dev/null; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM

have() { tr -d '\r' < "$log" | grep -Eq "$1"; }
count() { tr -d '\r' < "$log" | grep -Ec "$1"; }
wait_for() {   # pattern, seconds
    for (( t = 0; t < $2; t++ )); do
        have "$1" && return 0
        kill -0 "$pid" 2>/dev/null || return 1
        sleep 1
    done
    return 1
}
fails=0
ok()   { echo "ok   ($mode) $1"; }
fail() { echo "FAIL ($mode) $1"; fails=$((fails + 1)); }
S() {   # key strict cmd... ; stdout -> $K/out, stderr -> $K/err, sets rc
    key=$1 strict=$2; shift 2
    ssh -F /dev/null -o UserKnownHostsFile="$K/known_hosts" -o StrictHostKeyChecking="$strict" \
        -o IdentitiesOnly=yes -o IdentityAgent=none -o BatchMode=yes -o ConnectTimeout=20 \
        -o WarnWeakCrypto=no -i "$K/$key" -p "$SPORT" bootai@127.0.0.1 "$@" >"$K/out" 2>"$K/err" </dev/null
    rc=$?
}
SSHO=(-F /dev/null -o UserKnownHostsFile="$K/known_hosts" -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes
      -o IdentityAgent=none -o BatchMode=yes -o ConnectTimeout=20 -o WarnWeakCrypto=no -i "$K/id_good" -p "$SPORT")
W() {   # host:port request ; one HTTP request over ssh -W (a direct-tcpip channel) -> $K/out, sets rc
    printf '%b' "$2" | ssh "${SSHO[@]}" -W "$1" bootai@127.0.0.1 >"$K/out" 2>"$K/err"
    rc=$?
}

case $mode in
repl|serve|rng)
    if ! wait_for "ssh: listening on port 22" "$TIMEOUT"; then
        fail "no 'ssh: listening' in $TIMEOUT s"
    else
        [[ $mode == serve ]] && { wait_for "HTTP server listening|serving" 60 || true; }
        sleep 1
        S id_good accept-new meminfo
        [[ $rc == 0 ]] && grep -q "MB" "$K/out" && ok "exec meminfo" || { fail "exec meminfo rc=$rc"; tail -5 "$K/err"; }
        # OpenSSH defaults (KexAlgorithms unset, WarnWeakCrypto on): the hybrid kex and no warning
        ssh -F /dev/null -o UserKnownHostsFile="$K/known_hosts" -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes \
            -o IdentityAgent=none -o BatchMode=yes -o ConnectTimeout=20 -v -i "$K/id_good" -p "$SPORT" \
            bootai@127.0.0.1 version >"$K/out" 2>"$K/err" </dev/null
        rc=$?
        [[ $rc == 0 ]] && grep -q "kex: algorithm: mlkem768x25519-sha256" "$K/err" && ok "kex mlkem768x25519-sha256" ||
            fail "kex rc=$rc $(grep 'kex: algorithm' "$K/err")"
        grep -q "store now, decrypt later" "$K/err" && fail "OpenSSH warned: not post-quantum" || ok "no post-quantum warning"
        wait_for "ssh: keys set \(mlkem768x25519-sha256" 5 && ok "BootAI logged the hybrid kex" || fail "no hybrid kex in the serial log"
        ssh -F /dev/null -o UserKnownHostsFile="$K/known_hosts" -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes \
            -o IdentityAgent=none -o BatchMode=yes -o ConnectTimeout=20 -o KexAlgorithms=curve25519-sha256 \
            -i "$K/id_good" -p "$SPORT" bootai@127.0.0.1 meminfo >"$K/out" 2>"$K/err" </dev/null
        rc=$?
        [[ $rc == 0 ]] && grep -q "MB" "$K/out" && wait_for "ssh: keys set \(curve25519-sha256" 5 &&
            ok "curve25519-sha256 still works for older clients" || fail "curve25519 rc=$rc"
        S id_good yes log 0
        [[ $rc == 0 ]] && grep -q "ssh: listening on port 22" "$K/out" && ok "log 0 returns the boot log" || fail "log rc=$rc"
        S id_good yes chat
        [[ $rc != 0 ]] && grep -q "blocked" "$K/out" && ok "interactive command refused (exit $rc)" || fail "blocked rc=$rc"
        S id_good yes rng
        grep -q "EFI_RNG_PROTOCOL yes" "$K/out" && grep -q "DRBG seeded" "$K/out" && ok "firmware RNG used" || fail "rng: $(cat "$K/out")"
        sed 's/^/  /' "$K/out"
        S id_bad yes meminfo
        [[ $rc == 255 ]] && grep -q "Permission denied" "$K/err" && ok "wrong key refused" || fail "wrong key rc=$rc"
        sleep 2   # the failed source backs off 1 s
        printf 'version\nexit\n' | ssh -F /dev/null -o UserKnownHostsFile="$K/known_hosts" -o StrictHostKeyChecking=yes \
            -o IdentitiesOnly=yes -o IdentityAgent=none -o BatchMode=yes -o WarnWeakCrypto=no -i "$K/id_good" \
            -p "$SPORT" -T bootai@127.0.0.1 >"$K/out" 2>"$K/err"
        rc=$?
        [[ $rc == 0 ]] && grep -q "BootAI, built" "$K/out" && ok "shell session" || fail "shell rc=$rc"
        if [[ $mode == serve ]]; then
            h=$(curl -s --max-time 15 "http://127.0.0.1:$HPORT/health")
            [[ $h == *'"status"'* || $h == *'"ok"'* ]] && ok "HTTP serves alongside SSH" || fail "HTTP /health: $h"
            m=$(curl -s --max-time 15 -d '{"cmd":"meminfo"}' "http://127.0.0.1:$HPORT/api/cmd")
            [[ $m == *'management API off while SSH is on'* ]] && ok "/api/cmd off while ssh=1" || fail "/api/cmd: $m"
            m=$(curl -s --max-time 15 "http://127.0.0.1:$HPORT/api/log?offset=0")
            [[ $m == *'management API off while SSH is on'* ]] && ok "/api/log off while ssh=1" || fail "/api/log: $(echo "$m" | cut -c1-80)"
            # plan 4.7: /v1 and /health inside SSH (direct-tcpip)
            W 127.0.0.1:8080 'GET /health HTTP/1.0\r\n\r\n'
            [[ $rc == 0 ]] && grep -q '^HTTP/1.0 200' "$K/out" && grep -q '"status"' "$K/out" &&
                ok "ssh -W 127.0.0.1:8080: GET /health over the channel" || fail "-W /health rc=$rc $(head -c 200 "$K/out") $(tail -2 "$K/err")"
            W localhost:8080 'GET /v1/models HTTP/1.0\r\n\r\n'
            [[ $rc == 0 ]] && grep -q '^HTTP/1.0 200' "$K/out" && ok "ssh -W localhost:8080: GET /v1/models" || fail "-W /v1/models rc=$rc $(head -c 200 "$K/out")"
            W 10.0.2.15:8080 'GET /health HTTP/1.0\r\n\r\n'
            [[ $rc == 0 ]] && grep -q '^HTTP/1.0 200' "$K/out" && ok "ssh -W <node ip>:8080" || fail "-W node ip rc=$rc $(tail -2 "$K/err")"
            W 127.0.0.1:9999 'GET / HTTP/1.0\r\n\r\n'
            [[ $rc != 0 ]] && grep -qi "open failed" "$K/err" && ok "a port other than the served one is refused" || fail "-W :9999 rc=$rc $(tail -2 "$K/err")"
            W 10.0.2.2:8080 'GET /health HTTP/1.0\r\n\r\n'
            [[ $rc != 0 ]] && grep -qi "open failed" "$K/err" && ok "another host is refused (no forwarding out)" || fail "-W 10.0.2.2 rc=$rc $(tail -2 "$K/err")"
            W 127.0.0.1:8080 'POST /api/cmd HTTP/1.0\r\nContent-Length: 17\r\n\r\n{"cmd":"meminfo"}'
            grep -q 'management API off while SSH is on' "$K/out" && ok "the 4.6 gate holds inside the tunnel too" || fail "tunnel /api/cmd: $(head -c 200 "$K/out")"
            # tools/node.sh, the management tool over SSH (plan 4.6)
            N() { NODE_SSH_OPTS="${SSHO[*]}" tools/node.sh bootai@127.0.0.1 "$@" >"$K/out" 2>"$K/err" </dev/null; rc=$?; }
            N health
            [[ $rc == 0 ]] && grep -q '"status"' "$K/out" && ok "node.sh health (over ssh -W)" || fail "node.sh health rc=$rc $(cat "$K/err")"
            N get /v1/models
            [[ $rc == 0 ]] && grep -q '^HTTP/1.0 200' "$K/out" && ok "node.sh get /v1/models" || fail "node.sh get rc=$rc"
            N cmd meminfo
            [[ $rc == 0 ]] && grep -q 'MB' "$K/out" && ok "node.sh cmd meminfo" || fail "node.sh cmd rc=$rc"
            N cmd chat
            [[ $rc == 126 ]] && ok "node.sh cmd passes the exit status through (126)" || fail "node.sh cmd chat rc=$rc"
            N log 0
            [[ $rc == 0 ]] && grep -q 'ssh: listening' "$K/out" && ok "node.sh log 0" || fail "node.sh log rc=$rc"
            ssh "${SSHO[@]}" -N -L "127.0.0.1:$LPORT:127.0.0.1:8080" bootai@127.0.0.1 >"$K/fwd.out" 2>"$K/fwd.err" </dev/null &
            lpid=$!
            for (( t = 0; t < 20; t++ )); do curl -s --max-time 2 "http://127.0.0.1:$LPORT/health" >/dev/null && break; sleep 1; done
            good=0
            for i in 1 2 3 4 5; do
                h=$(curl -s --max-time 15 "http://127.0.0.1:$LPORT/health")
                [[ $h == *'"status"'* ]] && good=$((good + 1))
            done
            (( good == 5 )) && ok "ssh -L: five requests in a row" || fail "ssh -L: $good/5 answered"
            cpids=()
            for i in 1 2 3; do curl -s --max-time 20 "http://127.0.0.1:$LPORT/v1/models" >"$K/par$i" & cpids+=($!); done
            for j in "${cpids[@]}"; do wait "$j"; done
            good=0
            for i in 1 2 3; do grep -q '"data"\|"object"' "$K/par$i" && good=$((good + 1)); done
            (( good == 3 )) && ok "ssh -L: three requests at once" || fail "ssh -L parallel: $good/3 ($(head -c 100 "$K/par1"))"
            S id_good yes version
            [[ $rc == 0 ]] && grep -q "BootAI" "$K/out" && ok "a command runs while the ssh -L session is held" || fail "exec beside -L rc=$rc $(tail -2 "$K/err")"
            kill "$lpid" 2>/dev/null; wait "$lpid" 2>/dev/null; lpid=0
        fi
        if [[ $mode == repl ]]; then
            S id_good yes reboot
            [[ $rc == 0 ]] && ok "reboot over SSH returns cleanly" || fail "reboot rc=$rc"
            for (( t = 0; t < TIMEOUT; t++ )); do (( $(count "ssh: listening on port 22") >= 2 )) && break; sleep 1; done
            if (( $(count "ssh: listening on port 22") >= 2 )); then
                sleep 1
                S id_good yes meminfo
                [[ $rc == 0 ]] && ok "back after reboot, same host key (StrictHostKeyChecking=yes)" || fail "after reboot rc=$rc $(tail -2 "$K/err")"
            else
                fail "did not come back after reboot"
            fi
        fi
    fi ;;
tunnel)
    wait_for "Commands:" "$TIMEOUT" || fail "no REPL"
    filler=$(printf 'x%.0s' {1..400})
    for (( i = 0; i < 60; i++ )); do printf 'line%02d-%s\r' "$i" "$filler" >&3; sleep 0.2; done   # echoed into the log
    sleep 2
    wait_for "bootai> $" 5 || true
    printf 'serve 8080\r' >&3
    wait_for "HTTP server listening" 120 || fail "not serving"
    sleep 1
    S id_good accept-new version
    auth='Authorization: Bearer qemu-test-token'
    curl -s --max-time 15 -H "$auth" "http://127.0.0.1:$HPORT/api/log?offset=0" -o "$K/plain.body"
    W 127.0.0.1:8080 "GET /api/log?offset=0 HTTP/1.0\r\n$auth\r\n\r\n"
    hl=$(awk 'BEGIN{RS="\r\n\r\n"} NR==1{print length($0)+4; exit}' "$K/out")
    tail -c +$((hl + 1)) "$K/out" > "$K/tun.body"
    cl=$(tr -d '\r' < "$K/out" | sed -n 's/^Content-Length: //p' | head -1)
    tn=$(wc -c < "$K/tun.body" | tr -d ' ')
    [[ $rc == 0 && -n $cl && $cl == "$tn" ]] && (( tn > 20000 )) &&
        ok "ssh -W: /api/log $tn bytes, all of its Content-Length" || fail "tunnel /api/log rc=$rc cl=$cl got=$tn"
    # {"pos":N,"data":"<log>"}: the log from 0 is a prefix of the later one
    sed 's/^{"pos":[0-9]*,"data":"//' "$K/plain.body" > "$K/plain.data"
    sed 's/^{"pos":[0-9]*,"data":"//' "$K/tun.body" > "$K/tun.data"
    pn=$(( $(wc -c < "$K/plain.data") - 3 ))   # '"}' and sed's newline
    (( pn > 20000 )) && cmp -s <(head -c "$pn" "$K/tun.data") <(head -c "$pn" "$K/plain.data") &&
        ok "ssh -W: the same log bytes as plain HTTP (first $pn)" || fail "tunnel log differs from plain HTTP (pn=$pn)"
    W 127.0.0.1:8080 "POST /api/cmd HTTP/1.0\r\n$auth\r\nContent-Length: 17\r\n\r\n{\"cmd\":\"meminfo\"}"
    grep -q 'MB' "$K/out" && ok "ssh -W: /api/cmd with mgmt_api=1" || fail "tunnel /api/cmd: $(head -c 200 "$K/out")" ;;
jitter)
    wait_for "ssh: listening on port 22|ssh: NOT started" "$TIMEOUT" || fail "neither listening nor a refusal"
    if have "ssh: listening on port 22"; then
        S id_good accept-new rng
        [[ $rc == 0 ]] && grep -q "EFI_RNG_PROTOCOL no, cpu jitter ok" "$K/out" && ok "jitter alone seeds the DRBG" || fail "rng rc=$rc"
        sed 's/^/  /' "$K/out"
    else
        have "ssh: NOT started: no working entropy source" && ok "jitter failed its health tests: SSH refused (no weak fallback)" ||
            fail "refused for another reason"
        tr -d '\r' < "$log" | grep "rng:" | sed 's/^/  /'
    fi ;;
off)
    wait_for "Commands:" "$TIMEOUT" || fail "no REPL"
    S id_good accept-new meminfo
    [[ $rc == 255 ]] && ok "ssh=0: nothing listens" || fail "ssh=0 rc=$rc"
    have "ssh: listening" && fail "ssh=0 but the log says listening" ;;
nokeys)
    wait_for "ssh: NOT started: no ssh_key=" "$TIMEOUT" && ok "no keys: refuses to start, says why" || fail "no 'NOT started' line" ;;
esac

cleanup
exec 3>&-
rm -f "$fifo"
if (( fails )); then
    echo "FAIL ($mode): $fails check(s); serial log $log"
    tr -d '\r' < "$log" | grep -E "ssh|rng|Network|DHCP" | head -20
    exit 1
fi
echo "PASS ($mode)"
