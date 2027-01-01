#!/bin/sh
# openssh_interop.sh — BootAI's SSH core (host build) against the stock OpenSSH client.
# ssh plan 2.4 / 3.4: auth, exec, exit status, blocked commands, big output, the shell,
# and refusals: a wrong key, a wrong cipher / kex / host key algorithm, a changed host key.
# Key exchange: stock settings negotiate mlkem768x25519-sha256 with no post-quantum warning; a
# client limited to curve25519-sha256 still connects. (OpenSSH warns only when KexAlgorithms is not set
# and the server offers no post-quantum kex, so the first run keeps the defaults.)
#
#   test/host/ssh/openssh_interop.sh build/test/ssh_host_server
#
# Keys are made fresh in build/test/ssh/ (git-ignored). Port: SSH_TEST_PORT (default 22722).
set -u
SRV="$1"
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
D="$ROOT/build/test/ssh"
PORT="${SSH_TEST_PORT:-22722}"
mkdir -p "$D"
rm -f "${D:?}"/id_good "${D:?}"/id_good.pub "${D:?}"/id_bad "${D:?}"/id_bad.pub \
      "${D:?}"/known_hosts "${D:?}"/known_hosts.old "${D:?}"/authorized_keys "${D:?}"/host_seed \
      "${D:?}"/server.log "${D:?}"/out "${D:?}"/err

fails=0
ok()   { echo "ok   $1"; }
fail() { echo "FAIL $1"; fails=$((fails + 1)); }

ssh-keygen -q -t ed25519 -N '' -C test-good -f "$D/id_good" || exit 2
ssh-keygen -q -t ed25519 -N '' -C test-bad -f "$D/id_bad" || exit 2
cp "$D/id_good.pub" "$D/authorized_keys"

SRV_PID=0
start_server() {   # $1 = connections to serve before exiting
    "$SRV" "$PORT" "$D/authorized_keys" "$D/host_seed" "$1" 2>>"$D/server.log" &
    SRV_PID=$!
    i=0
    while [ $i -lt 50 ] && ! grep -q "listening on" "$D/server.log" 2>/dev/null; do
        sleep 0.1; i=$((i + 1))
    done
}
stop_server() {
    if [ "$SRV_PID" -gt 0 ] && kill -0 "$SRV_PID" 2>/dev/null; then kill "$SRV_PID"; fi
    [ "$SRV_PID" -gt 0 ] && wait "$SRV_PID" 2>/dev/null
    SRV_PID=0
}

# WARN: ssh's WarnWeakCrypto option; the first runs leave it at the default to catch the warning.
WARN=no
# run KEY STRICT [ssh options...] -- command ; stdout -> $D/out, stderr -> $D/err, sets rc
run() {
    key="$1"; strict="$2"; shift 2
    ssh -F /dev/null -o UserKnownHostsFile="$D/known_hosts" -o StrictHostKeyChecking="$strict" \
        -o IdentitiesOnly=yes -o IdentityAgent=none -o BatchMode=yes -o ConnectTimeout=10 \
        -o WarnWeakCrypto="$WARN" -i "$D/$key" -p "$PORT" "$@" >"$D/out" 2>"$D/err" </dev/null
    rc=$?
}

start_server 14

WARN=yes
run id_good accept-new -vvv bootai@127.0.0.1 meminfo
if [ $rc -eq 0 ] && grep -q "Memory: 8192 MB" "$D/out"; then ok "exec meminfo (exit 0, output)"; else fail "exec meminfo rc=$rc"; cat "$D/err" | tail -20; fi
grep -q "kex: algorithm: mlkem768x25519-sha256" "$D/err" && ok "negotiated mlkem768x25519-sha256 (OpenSSH defaults)" || fail "kex algorithm"
grep -q "store now, decrypt later" "$D/err" && fail "OpenSSH warned: not post-quantum" || ok "no post-quantum warning"
grep -q "ssh: keys set (mlkem768x25519-sha256" "$D/server.log" && ok "server logged the hybrid kex" || fail "server kex log"
grep -q "host key algorithm: ssh-ed25519" "$D/err" && ok "negotiated ssh-ed25519 host key" || fail "host key algorithm"
grep -q "cipher: chacha20-poly1305@openssh.com" "$D/err" && ok "negotiated chacha20-poly1305@openssh.com" || fail "cipher"
grep -qi "strict KEX" "$D/err" && ok "strict KEX in use" || fail "strict KEX"

run id_good yes -vvv -o KexAlgorithms=curve25519-sha256 bootai@127.0.0.1 meminfo
[ $rc -eq 0 ] && grep -q "kex: algorithm: curve25519-sha256" "$D/err" && ok "curve25519-sha256 still works for older clients" || fail "curve25519 fallback rc=$rc"
WARN=no

run id_good yes bootai@127.0.0.1 echo hello over ssh
[ $rc -eq 0 ] && grep -q "hello over ssh" "$D/out" && ok "exec echo, host key pinned (StrictHostKeyChecking=yes)" || fail "exec echo rc=$rc"

run id_good yes bootai@127.0.0.1 fail
[ $rc -eq 3 ] && ok "non-zero exit status passed through (3)" || fail "exit status rc=$rc"

run id_good yes bootai@127.0.0.1 chat
[ $rc -ne 0 ] && grep -q "command blocked" "$D/out" && ok "interactive command refused, exit $rc" || fail "blocked rc=$rc"

run id_good yes bootai@127.0.0.1 big 200000
n=$(wc -c <"$D/out" | tr -d ' ')
[ $rc -eq 0 ] && [ "$n" = 200000 ] && ok "200000-byte output intact" || fail "big output rc=$rc bytes=$n"

printf 'meminfo\necho second line\nexit\n' >"$D/in"
ssh -F /dev/null -o UserKnownHostsFile="$D/known_hosts" -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes \
    -o IdentityAgent=none -o BatchMode=yes -o WarnWeakCrypto=no -i "$D/id_good" -p "$PORT" -T bootai@127.0.0.1 \
    <"$D/in" >"$D/out" 2>"$D/err"
rc=$?
[ $rc -eq 0 ] && grep -q "Memory: 8192" "$D/out" && grep -q "second line" "$D/out" && ok "shell (no pty): two commands then exit" || fail "shell rc=$rc"

printf 'memin\177\177\177\177\177meminfo\rexit\r' >"$D/in"
ssh -F /dev/null -o UserKnownHostsFile="$D/known_hosts" -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes \
    -o IdentityAgent=none -o BatchMode=yes -o WarnWeakCrypto=no -i "$D/id_good" -p "$PORT" -tt bootai@127.0.0.1 \
    <"$D/in" >"$D/out" 2>"$D/err"
rc=$?
[ $rc -eq 0 ] && grep -q "Memory: 8192" "$D/out" && grep -q "bootai> " "$D/out" && ok "shell with a pty: prompt, backspace, CR line ends" || fail "pty shell rc=$rc"

run id_bad yes bootai@127.0.0.1 meminfo
[ $rc -eq 255 ] && grep -q "Permission denied" "$D/err" && ok "wrong key refused" || fail "wrong key rc=$rc"
grep -q "key not authorized" "$D/server.log" && ok "server logged the refused key" || fail "refused key not logged"

run id_good yes -o Ciphers=aes128-ctr bootai@127.0.0.1 meminfo
[ $rc -eq 255 ] && grep -qi "no matching cipher" "$D/err" && ok "other cipher refused" || fail "cipher rc=$rc"

run id_good yes -o KexAlgorithms=ecdh-sha2-nistp256,sntrup761x25519-sha512 bootai@127.0.0.1 meminfo
[ $rc -eq 255 ] && grep -qi "no matching key exchange" "$D/err" && ok "other kex refused" || fail "kex rc=$rc"

run id_good no -o HostKeyAlgorithms=ecdsa-sha2-nistp256 bootai@127.0.0.1 meminfo
[ $rc -eq 255 ] && grep -qi "no matching host key" "$D/err" && ok "other host key algorithm refused" || fail "host key alg rc=$rc"

run id_good yes -o PreferredAuthentications=password,keyboard-interactive bootai@127.0.0.1 meminfo
[ $rc -eq 255 ] && ok "no password / keyboard-interactive login" || fail "password auth rc=$rc"

stop_server

# a new host key must trip the pinned known_hosts entry
rm -f "${D:?}/host_seed"
start_server 1
run id_good yes bootai@127.0.0.1 meminfo
[ $rc -eq 255 ] && grep -qi "host key verification failed\|IDENTIFICATION HAS CHANGED" "$D/err" && ok "changed host key refused by the pin" || fail "host key change rc=$rc"
stop_server

if grep -q "runtime error\|AddressSanitizer" "$D/server.log"; then fail "sanitizer report in server.log"; fi
if [ $fails -ne 0 ]; then echo "$fails FAILED (server log: $D/server.log)"; exit 1; fi
echo "all ok"
