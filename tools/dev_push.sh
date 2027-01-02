#!/bin/sh
# dev_push.sh — the dev loop over SSH (ssh plan 5.4): build, push, hot-reload, wait for SSH to come
# back, show the new image's log. No reboot, no USB stick.
#
# Usage: tools/dev_push.sh HOST [EFI]
#   HOST  what ssh reaches (user@address, or a Host from ~/.ssh/config)
#   EFI   the image to push; without it `make efi` builds all_bootai.efi first
# Env: NODE_SSH_OPTS (extra ssh options, word-split), WAIT (s for SSH to return, default 180),
#      RELOAD_ARGS (e.g. "--watchdog 60").
# Exit: 0 = the new image answers with the pushed hash; 1 = push/reload refused (the old image
# still runs) or it did not come back within WAIT.
set -eu
[ $# -ge 1 ] || { sed -n '5,12p' "$0" >&2; exit 2; }
host=$1
efi=${2:-}
root=$(cd "$(dirname "$0")/.." && pwd)
if [ -z "$efi" ]; then
    make -C "$root" efi >/dev/null
    efi=$root/all_bootai.efi
fi
[ -f "$efi" ] || { echo "dev_push.sh: $efi missing" >&2; exit 2; }
size=$(wc -c < "$efi" | tr -d ' ')
sha=$( (shasum -a 256 "$efi" 2>/dev/null || sha256sum "$efi") | cut -d' ' -f1)
# shellcheck disable=SC2086
s() { ssh -o BatchMode=yes -o ConnectTimeout=10 ${NODE_SSH_OPTS:-} "$@"; }

s "$host" "push $size $sha" < "$efi" || { echo "dev_push.sh: push refused" >&2; exit 1; }
s "$host" "reload ${RELOAD_ARGS:-}" </dev/null || { echo "dev_push.sh: reload refused; the old image still runs" >&2; exit 1; }
t0=$(date +%s)
sleep 2
wait=${WAIT:-180}
while :; do
    if out=$(s "$host" version </dev/null 2>/dev/null); then
        case $out in
            *"$sha"*) break ;;
            *) echo "dev_push.sh: back, but running another image:" >&2; echo "$out" >&2; exit 1 ;;
        esac
    fi
    [ $(( $(date +%s) - t0 )) -lt "$wait" ] || { echo "dev_push.sh: no SSH within ${wait}s" >&2; exit 1; }
    sleep 2
done
echo "$out"
echo "  dev_push: SSH back $(( $(date +%s) - t0 ))s after reload"
s "$host" "log 0" </dev/null | tr -d '\r' | grep -E "reloaded from|reload:|ssh: listening|Network:|serve" | tail -8
