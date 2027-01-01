#!/bin/sh
# reboot-node.sh — on the boot server: ask a running BootAI node to reboot
# through its management API (POST /api/cmd {"cmd":"reboot"}). The token is
# read from the node's conf file here and never printed.
#
# Usage: reboot-node.sh CONF HOST[:PORT]     (PORT default 8080)
# Exit: 0 the node accepted the reboot, 1 it did not answer / refused.
set -eu

[ $# -eq 2 ] || { echo "usage: reboot-node.sh CONF HOST[:PORT]" >&2; exit 2; }
conf=$1 target=$2
case $target in *:*) ;; *) target=$target:8080 ;; esac

tok=$(sed -n 's/^api_token=//p' "$conf" | head -1 | tr -d '\r')
[ -n "$tok" ] || { echo "reboot-node.sh: no api_token= in $conf" >&2; exit 1; }

code=$(printf 'header = "Authorization: Bearer %s"\n' "$tok" |
    curl -s -o /dev/null -w '%{http_code}' -m 10 -K - \
         -H 'Content-Type: application/json' -d '{"cmd":"reboot"}' \
         "http://$target/api/cmd" || true)
case $code in
    2*) echo "reboot sent to $target" ;;
    000) echo "reboot-node.sh: $target did not answer (not serving? use the power button)" >&2; exit 1 ;;
    *) echo "reboot-node.sh: $target answered HTTP $code" >&2; exit 1 ;;
esac
