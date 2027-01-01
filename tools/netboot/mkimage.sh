#!/bin/sh
# mkimage.sh — build the DUET netboot image: a FAT32 disk image that memdisk
# serves from RAM on a legacy-BIOS board (see bootai.ipxe.in).
#
# Usage: tools/netboot/mkimage.sh OUT.img.gz BOOTAI.efi [SIZE_MB] [-- FILE=DEST ...]
#   SIZE_MB  image size (default 48; FAT32 needs >= 40). The image is mostly
#            empty and gzip makes it ~1 MB on the wire; memdisk unpacks it.
#   FILE=DEST extra files, e.g. drivers/x.efi=drivers/x.efi
# Env: DUET_BOOT  DUET loader to use (default duet/bootX64-blockio)
#
# \wifi.conf is a 1024-byte slot (marker line + newlines) that the boot
# server fills per node with server/inject-conf.sh, so tokens stay there.
# Passing FILE=wifi.conf instead puts that file in and leaves no slot.
# Needs: cc, mtools (mformat, mmd, mcopy), gzip.
set -eu

out=${1:?usage: mkimage.sh OUT.img.gz BOOTAI.efi [SIZE_MB] [-- FILE=DEST ...]}
efi=${2:?usage: mkimage.sh OUT.img.gz BOOTAI.efi [SIZE_MB] [-- FILE=DEST ...]}
shift 2
size=48
if [ $# -gt 0 ] && [ "$1" != "--" ]; then size=$1; shift; fi
if [ $# -gt 0 ] && [ "$1" = "--" ]; then shift; fi

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
duet="$root/duet"
bld="$root/build/netboot"
mkdir -p "$bld"

tool="$bld/duetimg"
if [ ! -x "$tool" ] || [ "$here/duetimg.c" -nt "$tool" ]; then
    cc -O2 -Wall -Wextra -Werror -std=c11 -D_DEFAULT_SOURCE -o "$tool" "$here/duetimg.c"
fi

img="$bld/bootai-duet.img"
sectors=$("$tool" mbr "$img" "$duet/boot0" "$size")
clus=$("$tool" clus "$size")
fs="$img@@1048576"
mformat -i "$fs" -F -v BOOTAI -c "$clus" -T "$sectors" -h 255 -s 63 ::
"$tool" pbr "$img" "$duet/boot1f32"

mmd -i "$fs" ::EFI ::EFI/BOOT ::EFI/OC ::drivers ::rwkvos ::workspace
# the -blockio DUET reads disks through BIOS INT 13h, so it sees memdisk's RAM disk
mcopy -i "$fs" "${DUET_BOOT:-$duet/bootX64-blockio}" ::boot
mcopy -i "$fs" "$efi" ::EFI/BOOT/BOOTX64.EFI
mcopy -i "$fs" "$efi" ::EFI/OC/OpenCore.efi    # DUET's BDS starts this path

# the conf slot, unless a wifi.conf is passed (writing the slot first would
# leave its marker in freed clusters, where inject-conf.sh would find it)
has_conf=0
for pair in "$@"; do [ "${pair#*=}" = "wifi.conf" ] && has_conf=1; done
if [ "$has_conf" -eq 0 ]; then
    slot="$bld/conf-slot"
    { echo '#BOOTAI_CONF_SLOT_V1'; head -c 1003 /dev/zero | tr '\0' '\n'; } > "$slot"
    mcopy -i "$fs" "$slot" ::wifi.conf
fi

for pair in "$@"; do
    src=${pair%%=*}
    dst=${pair#*=}
    [ "$src" != "$pair" ] || { echo "mkimage: expected FILE=DEST, got $pair" >&2; exit 2; }
    mcopy -o -i "$fs" "$src" "::$dst"
done

gzip -9 -n -c "$img" > "$out.tmp"
mv "$out.tmp" "$out"
rm -f "$img"
echo "$out: $(wc -c < "$out" | tr -d ' ') bytes (image $size MB, $clus sector clusters)"
