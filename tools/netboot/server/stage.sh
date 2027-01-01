#!/bin/sh
# stage.sh — fill the boot tree on the boot server (no root needed).
#
# Usage: stage.sh ROOT BASE_URL UNDIONLY.kpxe MEMDISK BOOTAI.ipxe.in IMAGE.img.gz
#   BASE_URL  what bootai.ipxe fetches from, e.g. http://<server-ip>:<port>/
#
# Tree:
#   ROOT/tftp/undionly.kpxe  ROOT/tftp/bootai.ipxe
#   ROOT/http/memdisk        ROOT/http/builds/<sha>/bootai-duet.img.gz
#   ROOT/http/good -> builds/<sha>   (every node boots this unless pinned)
#   ROOT/http/nodes/<mac>/ -> builds/<sha>   (per-node test slot: deploy.sh)
set -eu

[ $# -eq 6 ] || { echo "usage: stage.sh ROOT BASE_URL UNDIONLY.kpxe MEMDISK BOOTAI.ipxe.in IMAGE.img.gz" >&2; exit 2; }
root=$1 base=$2 undionly=$3 memdisk=$4 script=$5 image=$6
case $base in */) ;; *) echo "stage.sh: BASE_URL must end in /" >&2; exit 2 ;; esac

mkdir -p "$root/tftp" "$root/http/builds" "$root/http/nodes" "$root/log"
install -m 0644 "$undionly" "$root/tftp/undionly.kpxe"
sed "s|@BASE@|$base|" "$script" > "$root/tftp/bootai.ipxe.new"
chmod 0644 "$root/tftp/bootai.ipxe.new"
mv "$root/tftp/bootai.ipxe.new" "$root/tftp/bootai.ipxe"
install -m 0644 "$memdisk" "$root/http/memdisk"

sha=$(sha256sum "$image" | cut -c1-12)
mkdir -p "$root/http/builds/$sha"
install -m 0644 "$image" "$root/http/builds/$sha/bootai-duet.img.gz"
ln -sfn "builds/$sha" "$root/http/good.new"
mv -T "$root/http/good.new" "$root/http/good"
chmod 0755 "$root" "$root/tftp" "$root/http" "$root/http/builds" "$root/http/builds/$sha" "$root/http/nodes"
echo "staged: good -> builds/$sha"
