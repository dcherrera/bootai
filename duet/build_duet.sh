#!/bin/sh
# build_duet.sh — rebuild DUET's loader (bootX64-blockio) from OpenCorePkg
# source with BootAI's patches (duet/patches/*.patch), for the netboot image.
# About 25 min on a first run (it clones audk and its submodules), 2 min after.
#
# Why: stock DUET takes all base memory below the EBDA and ignores the BIOS
# base-memory size at 40:13, so it overwrites code a PXE ROM, iPXE or memdisk
# parked there (memdisk chains INT 15h into it; the next call crashes).
# Patch 0001 keeps that memory reserved.
# Patch 0002 caps INT 13h transfers at 4 blocks: on an AMI Aptio board a 64-block
# read of memdisk's RAM disk from DUET's thunk never returns (1-4 blocks work).
#
# Usage: duet/build_duet.sh [OUTDIR]     (default build/duet)
#        SNP16=1 duet/build_duet.sh      also put BiosSnp16 (duet/BiosSnp16Dxe: SNP over
#                                        the NIC option ROM's UNDI) into the firmware volume
# macOS: needs the Command Line Tools and nasm; mtoc and iasl are fetched into
# OUTDIR/tools (never installed system-wide). Linux: needs nasm, iasl, uuid-dev.
# Output: OUTDIR/bootX64-blockio (or -snp16); copy it to duet/ after testing.
set -eu

OC_REPO=https://github.com/acidanthera/OpenCorePkg.git
# OpenCorePkg's build clones audk (its EDK2) at master, so OpenCorePkg must be a
# matching master commit: the 1.0.6 tag's host tools no longer link against it.
OC_COMMIT=f88f1704b6690ee544f0182ebfc9a957895f1b5d   # master, 2026-12-31
MTOC_ZIP=https://github.com/acidanthera/ocmtoc/releases/download/1.0.3/ocmtoc-1.0.3-RELEASE.zip
IASL_PTR=https://github.com/acidanthera/ocbuild/raw/master/external/iasl-macosx.zip

here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/../build/duet}
mkdir -p "$out"
out=$(cd "$out" && pwd)
src="$out/OpenCorePkg"

if [ "$(uname)" = "Darwin" ]; then
    tools="$out/tools/bin"
    mkdir -p "$tools"
    if [ ! -x "$tools/mtoc" ]; then
        (cd "$out/tools" && curl -sSfLO -g "$MTOC_ZIP" && unzip -o -q ocmtoc-*-RELEASE.zip mtoc -d bin)
    fi
    if [ ! -x "$tools/iasl" ]; then
        (cd "$out/tools" && curl -sSfLO "$IASL_PTR" && z=$(cat iasl-macosx.zip) &&
         curl -sSfLO -g "https://github.com/acidanthera/ocbuild/raw/master/external/$z" &&
         unzip -o -q "$z" iasl -d bin)
    fi
    PATH="$tools:$PATH"
    export PATH
fi

if [ ! -d "$src/.git" ]; then
    git init -q "$src"
    git -C "$src" remote add origin "$OC_REPO"
fi
git -C "$src" fetch -q --depth 1 origin "$OC_COMMIT"
git -C "$src" checkout -q -f "$OC_COMMIT"
for p in "$here"/patches/*.patch; do
    git -C "$src" apply "$p"
done
name=bootX64-blockio
if [ "${SNP16:-0}" = "1" ]; then
    rm -rf "$src/Legacy/BootPlatform/BiosSnp16Dxe"
    cp -R "$here/BiosSnp16Dxe" "$src/Legacy/BootPlatform/BiosSnp16Dxe"
    for p in "$here"/patches-snp16/*.patch; do
        git -C "$src" apply "$p"
    done
    name=bootX64-blockio-snp16
fi

(cd "$src" && TARGETS=RELEASE ARCHS=X64 ./build_duet.tool)
cp "$src/UDK/Build/OpenDuetPkg/RELEASE_XCODE5/X64/boot-blockio" "$out/$name" 2>/dev/null ||
    cp "$src"/UDK/Build/OpenDuetPkg/RELEASE_*/X64/boot-blockio "$out/$name"
shasum -a 256 "$out/$name" 2>/dev/null || sha256sum "$out/$name"
