#!/bin/sh
# deploy.sh — "boot it": build a DUET netboot image from a BootAI .efi, put it
# on the boot server as what one node boots next, and (optionally) reboot the
# node into it through BootAI's management API.
#
# Usage:
#   tools/netboot/deploy.sh --ssh HOST --root DIR (--node MAC | --good)
#                           [--efi FILE] [--snp16] [--reboot NODE[:PORT]]
#   --ssh     boot server, as ssh reaches it (must have run server/stage.sh)
#   --root    boot tree on the server (as given to server/install.sh)
#   --node    node MAC: it boots this build next (per-node slot, conf injected)
#   --good    make it the default image for every node instead
#   --efi     BootAI binary (default ./all_bootai.efi)
#   --snp16   DUET with BiosSnp16 (SNP over the NIC's PXE ROM); default: without
#   --reboot  node address: ask the running node to reboot now, over SSH (through the boot
#             server) when the node runs SSH, else its management API (token stays on
#             the server); without it, the new build runs at the next power-on
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root_dir=$(cd "$here/../.." && pwd)
ssh_host= root= node= good=0 efi=./all_bootai.efi duet=bootX64-blockio reboot=
while [ $# -gt 0 ]; do
    case $1 in
        --ssh) ssh_host=$2; shift 2 ;;
        --root) root=$2; shift 2 ;;
        --node) node=$2; shift 2 ;;
        --good) good=1; shift ;;
        --efi) efi=$2; shift 2 ;;
        --snp16) duet=bootX64-blockio-snp16; shift ;;
        --reboot) reboot=$2; shift 2 ;;
        *) echo "deploy.sh: unknown argument $1" >&2; exit 2 ;;
    esac
done
[ -n "$ssh_host" ] && [ -n "$root" ] || { echo "deploy.sh: --ssh and --root are required" >&2; exit 2; }
[ -n "$node" ] || [ "$good" -eq 1 ] || { echo "deploy.sh: --node MAC or --good" >&2; exit 2; }
[ -r "$efi" ] || { echo "deploy.sh: no $efi (make efi first)" >&2; exit 2; }
[ -r "$root_dir/duet/$duet" ] || { echo "deploy.sh: no duet/$duet" >&2; exit 2; }

out="$root_dir/build/netboot/deploy"
mkdir -p "$out"
img="$out/bootai-duet.img.gz"
DUET_BOOT="$root_dir/duet/$duet" "$here/mkimage.sh" "$img" "$efi"

name="bootai-duet-$(date +%Y%m%d-%H%M%S).img.gz"
ssh "$ssh_host" "mkdir -p '$root/incoming'"
scp -q "$img" "$ssh_host:$root/incoming/$name"
if [ "$good" -eq 1 ]; then
    ssh "$ssh_host" "sh '$root/src/server/place.sh' '$root' '$root/incoming/$name' --good && rm -f '$root/incoming/$name'"
else
    ssh "$ssh_host" "sh '$root/src/server/place.sh' '$root' '$root/incoming/$name' '$node' && rm -f '$root/incoming/$name'"
fi

if [ -n "$reboot" ]; then
    mac=$(echo "$node" | tr 'A-F:' 'a-f-')
    # A node running with ssh=1 has the plaintext management API off: reboot it over SSH, through
    # the boot server (your key must be one of the node's ssh_key= lines). Else the API.
    if ssh -J "$ssh_host" -o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new \
           "bootai@${reboot%%:*}" reboot 2>/dev/null; then
        echo "reboot sent to ${reboot%%:*} over SSH"
    else
        ssh "$ssh_host" "sh '$root/src/server/reboot-node.sh' '$root/conf/$mac.conf' '$reboot'"
    fi
fi
