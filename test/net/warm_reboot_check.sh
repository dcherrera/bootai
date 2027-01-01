#!/bin/bash
# warm_reboot_check.sh — warm-reboot a running BootAI board N times; every boot must answer /health in time
#
#   test/net/warm_reboot_check.sh BASE_URL [N] [LIMIT_SECONDS]
#     e.g. test/net/warm_reboot_check.sh http://127.0.0.1:18471 20 60
#
# Needs the HTTP server up at boot (serve=PORT) and the management API open (DEBUG_REMOTE=1 build, or
# REBOOT_CMD set). Each round: reboot, wait until /health stops answering, then until it answers again
# (LIMIT s from the reboot), then read the new boot's log: DHCP retransmissions ("DISCOVER again") and the
# NIC state the driver found at probe.
# Env: REBOOT_CMD: a command that reboots the board instead of POST /api/cmd reboot
#      (e.g. "ssh -J boot-server bootai@node reboot").
# Passes when all N boots answered within LIMIT.
set -u
base=${1:?usage: $0 BASE_URL [N] [LIMIT_SECONDS]}
n=${2:-20}
limit=${3:-60}
up() { curl -s --max-time 2 "$base/health" 2>/dev/null | grep -q ok; }
lines() { sed 's/\\r\\n/\n/g' | grep -E "$1" | sed 's/^ *//'; }

up || { echo "FAIL: $base/health does not answer before the first reboot"; exit 1; }
ok=0 slowest=0 retried=0
for (( i = 1; i <= n; i++ )); do
    t0=$(date +%s)
    if [[ -n ${REBOOT_CMD:-} ]]; then bash -c "$REBOOT_CMD" >/dev/null 2>&1
    else curl -s --max-time 5 -d '{"cmd":"reboot"}' "$base/api/cmd" >/dev/null; fi
    while up && (( $(date +%s) - t0 < 20 )); do sleep 0.5; done
    if up; then echo "FAIL: round $i: still answering 20 s after the reboot (did it reboot?)"; break; fi
    while ! up && (( $(date +%s) - t0 < limit )); do sleep 1; done
    dt=$(( $(date +%s) - t0 ))
    if ! up; then echo "FAIL: round $i: no /health within ${limit}s of the reboot"; break; fi
    (( dt > slowest )) && slowest=$dt
    log=$(curl -s --max-time 15 "$base/api/log?offset=0")
    again=$(echo "$log" | lines 'DHCP: (DISCOVER|REQUEST) again' | wc -l | tr -d ' ')
    (( again > 0 )) && retried=$((retried + 1))
    found=$(echo "$log" | lines 'rtl8111: found CMD' | head -1)
    echo "  round $i: up in ${dt}s, DHCP retransmissions $again; ${found:-no rtl8111 probe line}"
    ok=$((ok + 1))
done
echo "  $ok of $n warm reboots answered; slowest ${slowest}s; $retried boots needed a DHCP retransmission"
(( ok == n )) && { echo "PASS"; exit 0; }
exit 1
