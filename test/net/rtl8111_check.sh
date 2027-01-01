#!/bin/bash
# rtl8111_check.sh — check a running BootAI board that took its NIC with the rtl8111 driver, over HTTP only
#
#   test/net/rtl8111_check.sh BASE_URL [SOAK_SECONDS]
#     e.g. test/net/rtl8111_check.sh http://127.0.0.1:18471 600
#
# Needs a build with DEBUG_REMOTE=1 (the management API without a token) and the HTTP server up (serve=PORT).
# Env: XID (default 2c9) and LINK (default "1000 Mbps full-duplex"): what the probe and status lines must say.
# Checks: /health, /api/health IP, the boot log's probe + DHCP lines, link, "rtl8111 arp", then a soak of
# back-to-back GET /api/log (the whole boot log) that must not drop a request or wait over 1 s for its
# first byte; prints requests/s and MB/s.
# Passes when every check holds, the soak has 0 failures and the driver counts 0 TX failures.
set -u
base=${1:?usage: $0 BASE_URL [SOAK_SECONDS]}
soak=${2:-60}
XID=${XID:-2c9}
LINK=${LINK:-1000 Mbps full-duplex}
ok=1
fail() { echo "FAIL: $*"; ok=0; }
cmd() { curl -s --max-time 15 -d "{\"cmd\":\"$1\"}" "$base/api/cmd"; }
lines() { sed 's/\\r\\n/\n/g' | grep -E "$1" | sed 's/^ *//'; }

h=$(curl -s --max-time 10 "$base/health")
[[ $h == *'"ok"'* ]] || fail "/health -> '$h'"
ah=$(curl -s --max-time 10 "$base/api/health")
ip=$(echo "$ah" | sed -n 's/.*"ip":"\([0-9.]*\)".*/\1/p')
[[ -n $ip && $ip != 0.0.0.0 ]] || fail "/api/health has no IP: '$ah'"
echo "  /api/health: $ah"

log=$(curl -s --max-time 15 "$base/api/log?offset=0")
for m in "rtl8111: \[10ec:" "rtl8111: .* XID $XID" "rtl8111: MAC " "rtl8111: reset OK" "rtl8111: RX/TX rings ready" \
         "using rtl8111 custom stack" "DHCP: ACK"; do
    echo "$log" | grep -Eq "$m" || fail "boot log has no '$m'"
done
echo "$log" | lines 'rtl8111:|custom stack|DHCP: ACK|link' | head -12 | sed 's/^/  log: /'

st=$(cmd rtl8111)
echo "$st" | grep -q "Link: $LINK" || fail "status link is not '$LINK'"
echo "$st" | lines 'rtl8111:|Link:|RX:|IP:' | sed 's/^/  status: /'
a=$(cmd "rtl8111 arp")
echo "$a" | grep -q "ARP sent (28 bytes" || fail "rtl8111 arp -> '$a'"
cmd "rtl8111 dump" | lines '=' | sed 's/^/  dump: /'

n=0 bad=0 bytes=0 slow=0
t0=$(date +%s)
while (( $(date +%s) - t0 < soak )); do
    r=$(curl -s --max-time 10 -o /dev/null -w '%{http_code} %{size_download} %{time_starttransfer} %{time_total}' "$base/api/log?offset=0")
    rc=$?
    set -- $r
    if [[ $1 == 200 ]]; then bytes=$((bytes + $2)); else
        bad=$((bad + 1))
        (( bad <= 5 )) && echo "  failed request $n: curl exit $rc, code $1, $2 bytes, first byte $3 s, total $4 s"
    fi
    (( n < 3 )) && echo "  request $n: code $1, $2 bytes, first byte $3 s, total $4 s"
    awk "BEGIN{exit !($3 > 1.0)}" && slow=$((slow + 1))   # a zero TCP window shows as ~5 s
    n=$((n + 1))
done
dt=$(( $(date +%s) - t0 ))
(( dt > 0 )) || dt=1
echo "  soak: ${dt}s, $n requests, $bad failed, $bytes bytes," \
     "$(( n / dt )) req/s, $(awk "BEGIN{printf \"%.2f\", $bytes/$dt/1048576}") MB/s"
(( bad == 0 )) || fail "soak: $bad of $n requests failed"
(( slow == 0 )) || fail "soak: $slow of $n requests waited over 1 s for the first byte"

st=$(cmd rtl8111)
echo "$st" | lines 'RX:' | sed 's/^/  after: /'
echo "$st" | grep -q ' 0 failed' || fail "driver counts TX failures after the soak"
(( ok )) && { echo "PASS: rtl8111 board check ($base)"; exit 0; }
exit 1
