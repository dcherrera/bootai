#!/bin/sh
# build_ipxe.sh — build iPXE's undionly.kpxe (legacy BIOS PXE -> iPXE) with
# BootAI's chain script embedded. Runs on Linux (iPXE's host tools need
# <elf.h>); needs git, gcc, make, liblzma headers.
#
# iPXE is GPLv2. It is built and served as its own binary; nothing of it is
# linked into BootAI.
#
# Usage: tools/netboot/build_ipxe.sh OUTDIR
# Output: OUTDIR/undionly.kpxe, OUTDIR/undionly.kpxe.sha256, OUTDIR/ipxe.version
set -eu

IPXE_REPO=https://github.com/ipxe/ipxe.git
IPXE_TAG=v2.0.0
IPXE_COMMIT=12798ec29aa8a64d8675c4378b99f5fe28447afb

out=${1:?usage: build_ipxe.sh OUTDIR}
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out"
out=$(cd "$out" && pwd)
src="$out/ipxe-src"

if [ ! -d "$src/.git" ]; then
    git clone -q "$IPXE_REPO" "$src"
fi
git -C "$src" checkout -q "$IPXE_COMMIT"
test "$(git -C "$src" rev-parse HEAD)" = "$IPXE_COMMIT"

make -C "$src/src" -j2 bin/undionly.kpxe EMBED="$here/embed.ipxe"
cp "$src/src/bin/undionly.kpxe" "$out/undionly.kpxe"
(cd "$out" && sha256sum undionly.kpxe > undionly.kpxe.sha256)
echo "ipxe $IPXE_TAG $IPXE_COMMIT embed=$(sha256sum "$here/embed.ipxe" | cut -c1-16)" \
    > "$out/ipxe.version"
cat "$out/ipxe.version" "$out/undionly.kpxe.sha256"
