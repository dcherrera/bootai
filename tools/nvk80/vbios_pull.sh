#!/bin/sh
# vbios_pull.sh — copy a K80 die's VBIOS off a BootAI node over SSH and check it.
# The node reads the PROM (gpu vbios N prom, BAR0 must be mapped: gpu map N ADDR),
# prints its SHA-256, then streams it as hex in 64 KB pieces; the file is rebuilt
# here and kept only if its SHA-256 matches the node's.
#
#   tools/nvk80/vbios_pull.sh SSH_HOST DIE OUT.rom
#
# The image is NVIDIA's: keep it out of the repo (build/ is ignored).
set -eu
[ $# -eq 3 ] || { echo "usage: $0 SSH_HOST DIE OUT.rom" >&2; exit 2; }
host=$1 die=$2 out=$3
tmp="$out.part"
rm -f "$tmp" "$tmp.hex"

sum=$(ssh "$host" "gpu vbios $die prom" | tr -d '\r' | tee /dev/stderr)
len=$(echo "$sum" | sed -n 's/.*chain \([0-9]*\) bytes.*/\1/p')
want=$(echo "$sum" | sed -n 's/^ *sha256 \([0-9a-f]*\)$/\1/p')
[ -n "$len" ] && [ -n "$want" ] || { echo "vbios_pull: no chain length / sha256 from the node" >&2; exit 1; }

off=0
: > "$tmp.hex"
while [ "$off" -lt "$len" ]; do
    n=$((len - off)); [ "$n" -gt 65536 ] && n=65536
    ssh "$host" "gpu vbios $die hex $off $n" | tr -d '\r\n' >> "$tmp.hex"
    off=$((off + n))
done
xxd -r -p "$tmp.hex" "$tmp"
rm -f "$tmp.hex"
got=$(wc -c < "$tmp" | tr -d ' ')
have=$(shasum -a 256 "$tmp" | cut -d' ' -f1)
if [ "$got" != "$len" ] || [ "$have" != "$want" ]; then
    echo "vbios_pull: MISMATCH: $got bytes, sha256 $have (node: $len bytes, $want)" >&2
    exit 1
fi
mv "$tmp" "$out"
echo "vbios_pull: $out $len bytes sha256 $have (matches the node)"
