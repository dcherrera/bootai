#!/bin/sh
# inject-conf.sh — put a node's config (api_token=, serve=, ...) into a DUET
# image on the boot server, so secrets never leave the server.
#
# mkimage.sh reserves \wifi.conf as a fixed 1024-byte slot that starts with
# the marker line below and is padded with newlines. This overwrites the slot
# in place (same size, same clusters), so no FAT tools are needed here.
#
# Usage: inject-conf.sh IMAGE.img.gz CONF OUT.img.gz
set -eu

MARK='#BOOTAI_CONF_SLOT_V1'
SLOT=1024

[ $# -eq 3 ] || { echo "usage: inject-conf.sh IMAGE.img.gz CONF OUT.img.gz" >&2; exit 2; }
in=$1 conf=$2 out=$3
size=$(wc -c < "$conf")
[ "$size" -lt "$SLOT" ] || { echo "inject-conf.sh: $conf is $size bytes, slot is $SLOT" >&2; exit 1; }

tmp=$(mktemp "$out.XXXXXX")
trap 'rm -f "$tmp"' EXIT
gzip -dc "$in" > "$tmp"
offs=$(grep -obUaF "$MARK" "$tmp" | cut -d: -f1)
[ "$(echo "$offs" | grep -c .)" -eq 1 ] || { echo "inject-conf.sh: need exactly one conf slot in $in" >&2; exit 1; }
# the slot must still be the untouched placeholder: marker line + newlines
[ "$(dd if="$tmp" bs=1 skip=$((offs + ${#MARK} + 1)) count=$((SLOT - ${#MARK} - 1)) 2>/dev/null | tr -d '\n' | wc -c)" -eq 0 ] ||
    { echo "inject-conf.sh: conf slot is not a clean placeholder" >&2; exit 1; }

{ cat "$conf"; head -c $((SLOT - size)) /dev/zero | tr '\0' '\n'; } |
    dd of="$tmp" bs=1 seek="$offs" conv=notrunc 2>/dev/null
gzip -9 -n -c "$tmp" > "$out.new"
chmod 0640 "$out.new"   # holds the node's token; the HTTP server runs as the owner
mv "$out.new" "$out"
echo "conf injected ($size bytes)"
