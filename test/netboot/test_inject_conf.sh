#!/bin/sh
# test_inject_conf.sh — host test: mkimage.sh's conf slot + server/inject-conf.sh.
#   1. a conf injected into the slot reads back from the FAT file unchanged
#   2. an image with no slot (FILE=wifi.conf given) is refused
#   3. a conf bigger than the slot is refused
#   4. injecting twice is refused (the slot is no longer a clean placeholder)
# Usage: test/netboot/test_inject_conf.sh BOOTAI.efi      Exit: 0 pass, 1 fail.
set -u

efi=${1:?usage: test_inject_conf.sh BOOTAI.efi}
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
w="$root/build/netboot/test_inject"
rm -rf "$w"; mkdir -p "$w"
fail=0
check() { if [ "$1" -eq 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fail=1; fi; }

"$root/tools/netboot/mkimage.sh" "$w/img.gz" "$efi" >/dev/null || { echo "FAIL mkimage"; exit 1; }
printf 'api_token=test-token-123\nserve=8080\n' > "$w/node.conf"

sh "$root/tools/netboot/server/inject-conf.sh" "$w/img.gz" "$w/node.conf" "$w/out.gz" >/dev/null 2>&1
check $? "inject into a fresh image"
gzip -dc "$w/out.gz" > "$w/out.img"
mtype -i "$w/out.img@@1048576" ::wifi.conf > "$w/readback" 2>/dev/null
head -c "$(wc -c < "$w/node.conf")" "$w/readback" | cmp -s - "$w/node.conf"
check $? "conf reads back from \\wifi.conf"
[ "$(tail -c +$(( $(wc -c < "$w/node.conf") + 1 )) "$w/readback" | tr -d '\n' | wc -c)" -eq 0 ]
check $? "rest of the slot is newlines only"

printf 'api_token=x\n' > "$w/other.conf"
"$root/tools/netboot/mkimage.sh" "$w/noslot.gz" "$efi" -- "$w/other.conf=wifi.conf" >/dev/null
sh "$root/tools/netboot/server/inject-conf.sh" "$w/noslot.gz" "$w/node.conf" "$w/x.gz" >/dev/null 2>&1
[ $? -ne 0 ]; check $? "image without a slot is refused"

head -c 1100 /dev/zero | tr '\0' 'a' > "$w/big.conf"
sh "$root/tools/netboot/server/inject-conf.sh" "$w/img.gz" "$w/big.conf" "$w/x.gz" >/dev/null 2>&1
[ $? -ne 0 ]; check $? "conf bigger than the slot is refused"

sh "$root/tools/netboot/server/inject-conf.sh" "$w/out.gz" "$w/node.conf" "$w/x.gz" >/dev/null 2>&1
[ $? -ne 0 ]; check $? "second injection into a filled slot is refused"

rm -rf "$w"
[ "$fail" -eq 0 ] && echo "PASS" || echo "FAIL"
exit "$fail"
