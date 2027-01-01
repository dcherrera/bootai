#!/bin/bash
# ssh_boot.sh — BootAI's SSH server in headless QEMU (ssh plan 4.3), stock OpenSSH from the host.
# The NIC is an rtl8139 with no option ROM, so BootAI's own stack (rtl8111 driver, ns_*) runs it.
#
#   test/qemu/ssh_boot.sh repl    # ssh=1, REPL: exec, exit codes, log, rng (OVMF has RDRAND RNG), shell,
#                                 # wrong key refused, then reboot over SSH: same pinned host key after
#   test/qemu/ssh_boot.sh serve   # ssh=1 + serve=8080: SSH and HTTP at the same time
#   test/qemu/ssh_boot.sh rng     # a virtio-rng device: the firmware RNG is used as well
#   test/qemu/ssh_boot.sh jitter  # -cpu Nehalem (no RDRAND, no RNG protocol, like DUET): jitter alone;
#                                 # reports its health numbers; SSH must either run or refuse, never run unseeded
#   test/qemu/ssh_boot.sh off     # ssh=0 (the kill switch): nothing listens on 22
#   test/qemu/ssh_boot.sh nokeys  # ssh=1 without ssh_key=: refuses to start, says why
#
# Env: EFI (default all_bootai.efi), TIMEOUT (default 180 s), OUT (default build/qemu),
#      SPORT / HPORT host ports for 22 / 8080 (default 18422 / 18480).
# Starts one QEMU and kills only that pid.
set -u
mode=${1:-repl}
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-180}
OUT=${OUT:-build/qemu}
SPORT=${SPORT:-18422}
HPORT=${HPORT:-18480}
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
    off)      printf 'ssh=0\nssh_host_seed=%s\nssh_key=%s\n' "$SEED" "$(cat "$K/id_good.pub")" > "$conf" ;;
    nokeys)   printf 'ssh=1\nssh_host_seed=%s\n' "$SEED" > "$conf" ;;
    *) echo "usage: $0 repl|serve|rng|jitter|off|nokeys"; exit 2 ;;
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
cleanup() { if (( pid > 0 )) && kill -0 "$pid" 2>/dev/null; then kill "$pid"; wait "$pid" 2>/dev/null; fi; }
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

if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
exec 3>&-
rm -f "$fifo"
if (( fails )); then
    echo "FAIL ($mode): $fails check(s); serial log $log"
    tr -d '\r' < "$log" | grep -E "ssh|rng|Network|DHCP" | head -20
    exit 1
fi
echo "PASS ($mode)"
