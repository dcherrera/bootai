#!/bin/bash
# ssh_node_check.sh — SSH, direct-tcpip and push + hot reload on a real BootAI node (ssh plan 4.7,
# 5.x, 6.x). Nothing here reboots the node unless --return is given.
#
# Usage: test/hw/ssh_node_check.sh HOST [--cycles N] [--return] [EFI]
#   HOST       what ssh reaches (user@address, or a Host from ~/.ssh/config); the node serves HTTP
#   --cycles   hot reloads of EFI (default 3); one runs while /v1 requests stream over the tunnel
#   --return   also push an image whose entry returns at once: the node must reboot and come back
#              (needs build/test/pe_entry_patch)
#   EFI        image to push (default all_bootai.efi)
# Env: NODE_SSH_OPTS, HTTP_PORT (8080), WAIT (s for SSH after a reload/reboot, default 240).
# Writes its files under build/hw/.
set -u
host=${1:?usage: ssh_node_check.sh HOST [--cycles N] [--return] [EFI]}
shift
cycles=3 ret=0 EFI=all_bootai.efi
while [ $# -gt 0 ]; do
    case $1 in
        --cycles) cycles=$2; shift 2 ;;
        --return) ret=1; shift ;;
        *) EFI=$1; shift ;;
    esac
done
port=${HTTP_PORT:-8080}
WAIT=${WAIT:-240}
K=build/hw
mkdir -p "$K"
[[ -f $EFI ]] || { echo "FAIL: $EFI missing"; exit 2; }
sha() { (shasum -a 256 "$1" 2>/dev/null || sha256sum "$1") | cut -d' ' -f1; }
S() { ssh -o BatchMode=yes -o ConnectTimeout=20 ${NODE_SSH_OPTS:-} "$host" "$@" >"$K/out" 2>"$K/err"; rc=$?; }
W() { printf '%b' "$1" | ssh -o BatchMode=yes -o ConnectTimeout=20 ${NODE_SSH_OPTS:-} -W "127.0.0.1:$port" "$host" >"$K/out" 2>"$K/err"; rc=$?; }
push() {  # file [sha] [size]
    ssh -o BatchMode=yes -o ConnectTimeout=20 ${NODE_SSH_OPTS:-} "$host" \
        "push ${3:-$(wc -c < "$1" | tr -d ' ')} ${2:-$(sha "$1")}" <"$1" >"$K/out" 2>"$K/err"
    rc=$?
}
reloads() { S version </dev/null; tr -d '\r' < "$K/out" | sed -n 's/.*reloads since boot: //p'; }
fails=0
ok()   { echo "ok   $1"; }
fail() { echo "FAIL $1"; fails=$((fails + 1)); }

S version </dev/null
[[ $rc == 0 ]] && ok "ssh version: $(tr -d '\r' < "$K/out" | head -1 | sed 's/^ *//')" || { fail "no SSH (rc=$rc) $(tail -2 "$K/err")"; exit 1; }
W 'GET /health HTTP/1.0\r\n\r\n'
[[ $rc == 0 ]] && grep -q '^HTTP/1.0 200' "$K/out" && ok "/health over ssh -W" || fail "/health over -W rc=$rc $(tail -2 "$K/err")"
W 'GET /v1/models HTTP/1.0\r\n\r\n'
[[ $rc == 0 ]] && grep -q '^HTTP/1.0 200' "$K/out" && ok "/v1/models over ssh -W: $(tr -d '\r' < "$K/out" | tail -1 | cut -c1-100)" ||
    fail "/v1/models over -W rc=$rc"
model=$(tr -d '\r' < "$K/out" | tail -1 | sed -n 's/.*"id":"\([^"]*\)".*/\1/p')
[[ $model == no-model-loaded ]] && model=
stream() {   # one streamed completion over the tunnel -> $K/stream, sets n_data
    local body="{\"model\":\"$model\",\"stream\":true,\"max_tokens\":24,\"messages\":[{\"role\":\"user\",\"content\":\"Count to ten.\"}]}"
    printf 'POST /v1/chat/completions HTTP/1.0\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n%s' "${#body}" "$body" |
        ssh -o BatchMode=yes -o ConnectTimeout=20 ${NODE_SSH_OPTS:-} -W "127.0.0.1:$port" "$host" >"$K/stream" 2>"$K/stream.err"
    n_data=$(grep -c '^data: ' "$K/stream")
}
if [[ -n $model ]]; then
    t0=$(date +%s)
    stream
    (( n_data > 2 )) && grep -q 'data: \[DONE\]' "$K/stream" &&
        ok "streamed /v1/chat/completions over ssh -W: $n_data events in $(( $(date +%s) - t0 )) s" || fail "stream over -W: $n_data events"
else
    echo "  (no model loaded: no streaming check)"
fi

# ---- hot reload cycles ----
A=$(sha "$EFI")
base=$(reloads)
base=${base:-0}
for (( i = 1; i <= cycles; i++ )); do
    tpid=0
    if (( i == 2 )) && [[ -n $model ]]; then
        ( for k in 1 2 3; do stream; done ) &
        tpid=$!
        sleep 2
    fi
    t0=$(date +%s)
    NODE_SSH_OPTS="${NODE_SSH_OPTS:-}" WAIT=$WAIT tools/dev_push.sh "$host" "$EFI" >"$K/dp.out" 2>"$K/dp.err"
    rc=$?
    (( tpid > 0 )) && { wait "$tpid" 2>/dev/null; }
    want=$((base + i))
    if [[ $rc == 0 ]] && grep -q "reloads since boot: $want" "$K/dp.out"; then
        ok "reload $i: $(grep 'SSH back' "$K/dp.out" | sed 's/^ *dev_push: //') (total $(( $(date +%s) - t0 )) s)$( (( tpid > 0 )) && echo ', under /v1 traffic')"
    else
        fail "reload $i rc=$rc $(tail -2 "$K/dp.err") $(grep -c . "$K/dp.out") lines"
        break
    fi
done
grep -q "image sha256 $A (hot-reloaded)" "$K/dp.out" && ok "version names the pushed hash" || fail "version hash"
TIMEFORMAT=%R
secs=$( { time push "$EFI"; } 2>&1 )
grep -q "push: staged" "$K/out" && pushed=1 || pushed=0
hs=$( { time S version </dev/null; } 2>&1 )
(( pushed )) && ok "push $(wc -c < "$EFI" | tr -d ' ') bytes: $secs s; a bare session (kex+auth+exec) $hs s" || fail "timed push: $(cat "$K/err")"
W 'GET /health HTTP/1.0\r\n\r\n'
[[ $rc == 0 ]] && grep -q '^HTTP/1.0 200' "$K/out" && ok "/health over ssh -W after the reloads" || fail "/health after reloads rc=$rc"

# ---- refusals: the running image carries on ----
n=$(reloads)
push "$EFI" 0000000000000000000000000000000000000000000000000000000000000000
[[ $rc == 1 ]] && grep -q "sha256 mismatch" "$K/out" && ok "wrong hash: refused, nothing staged" || fail "wrong hash rc=$rc $(cat "$K/out")"
S reload </dev/null
[[ $rc == 1 ]] && grep -q "nothing staged" "$K/out" && ok "reload after it: nothing staged" || fail "reload after bad hash rc=$rc"
push "$EFI" "" $(( $(wc -c < "$EFI") + 1 ))
[[ $rc == 1 ]] && grep -q "size mismatch" "$K/out" && ok "wrong size: refused" || fail "wrong size rc=$rc $(cat "$K/out")"
yes 'not an image' | head -c 200000 > "$K/garbage.efi"
push "$K/garbage.efi"
[[ $rc == 0 ]] && S reload </dev/null
[[ $rc == 1 ]] && grep -q "not a PE image" "$K/out" && ok "garbage: reload refuses it" || fail "garbage rc=$rc $(cat "$K/out")"
head -c 65536 "$EFI" > "$K/trunc.efi"
push "$K/trunc.efi"
[[ $rc == 0 ]] && S reload </dev/null
[[ $rc == 1 ]] && grep -q "LoadImage failed" "$K/out" && ok "truncated image: LoadImage fails, refused" || fail "truncated rc=$rc $(cat "$K/out")"
[[ $(reloads) == "$n" ]] && ok "still the same image (reloads since boot: $n)" || fail "after refusals: $(cat "$K/out")"

if (( ret )); then
    [[ -x build/test/pe_entry_patch ]] || { fail "build/test/pe_entry_patch missing"; exit 1; }
    build/test/pe_entry_patch "$EFI" "$K/ret.efi" return >/dev/null
    push "$K/ret.efi"
    [[ $rc == 0 ]] && S reload </dev/null
    [[ $rc == 0 ]] && ok "returning image loaded; the node reboots" || fail "return reload rc=$rc"
    sleep 10
    t0=$(date +%s)
    until S version </dev/null && [[ $rc == 0 ]]; do
        (( $(date +%s) - t0 > WAIT )) && break
        sleep 3
    done
    [[ $rc == 0 ]] && ! grep -q "reloads since boot" "$K/out" && ok "back cold after the reboot ($(( $(date +%s) - t0 + 10 )) s)" ||
        fail "not back cold within $WAIT s"
fi

(( fails )) && { echo "FAIL: $fails check(s)"; exit 1; }
echo PASS
