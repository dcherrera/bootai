#!/bin/bash
# check_relocs_red.sh — check_relocs passes the real image and fails each deliberate bad one
#
#   OBJS="<image objects>" CC=... CFLAGS=... LD=... OBJCOPY=... test/host/relocs/check_relocs_red.sh
#
# Links the real objects again (as the Makefile does) plus one bad object per case, and requires
# check_relocs to fail with that case's reason. Work files in build/test/relocs.
set -u
out=build/test/relocs
chk=build/tools/check_relocs
mkdir -p "$out"
[[ -x $chk ]] || { echo "FAIL: $chk missing"; exit 2; }
fails=0

# link <name> <extra ld args/objects> ; then objcopy <name> [drop .rela]
link() {
    local name=$1; shift
    # shellcheck disable=SC2086
    $LD -T "${LDS:-efi/uefi.lds}" -nostdlib -shared -Bsymbolic -o "$out/$name.so" $OBJS "$@" || return 1
}
topa() {
    local name=$1 rela="-j .rela"
    [[ ${2:-} == norela ]] && rela=""
    # shellcheck disable=SC2086
    $OBJCOPY -j .text -j .data -j .bss -j .dynamic -j .dynsym -j .rel $rela -j .reloc \
             -O pei-x86-64 --subsystem efi-app "$out/$name.so" "$out/$name.efi"
}
# expect <name> pass|<reason regex>
expect() {
    local name=$1 want=$2 got rc
    # shellcheck disable=SC2086
    got=$("$chk" "$out/$name.so" "$out/$name.efi" $OBJS 2>&1); rc=$?
    if [[ $want == pass ]]; then
        if (( rc == 0 )); then echo "  ok   $name: passes"; else echo "  FAIL $name: should pass: $got"; fails=$((fails + 1)); fi
    elif (( rc == 1 )) && grep -Eq "FAIL: .*$want" <<<"$got"; then
        echo "  ok   $name: fails ($(grep -E "FAIL: .*$want" <<<"$got" | head -1 | sed 's/^check-relocs: FAIL: //'))"
    else
        echo "  FAIL $name: should fail with /$want/ (rc $rc): $got"; fails=$((fails + 1))
    fi
}

link good && topa good && expect good pass
for v in SYM TEXT CALL; do
    # shellcheck disable=SC2086
    $CC $CFLAGS -DBAD_$v -c -o "$out/bad_$v.o" test/host/relocs/bad_relocs.c || { echo "FAIL: cc BAD_$v"; exit 1; }
    link "bad_$v" "$out/bad_$v.o" && topa "bad_$v"
done
expect bad_SYM "relocation BootAI doesn't apply"
expect bad_TEXT "TEXTREL|outside writable data"
expect bad_CALL "PLT relocations"
topa good norela && mv "$out/good.efi" "$out/norela.efi" && cp "$out/good.so" "$out/norela.so" && expect norela "RELA table not in the PE image"
link entry -e efi_main && topa entry && expect entry "entry is not ba_efi_start"
# the linker script before this check: .rela discarded, so no pointer was ever relocated
awk '/^    \.rela : \{/ { skip = 1 } skip { if (/^    \}/) skip = 0; next }
     { print } /\/DISCARD\/ : \{/ { print "        *(.rela .rela.*)" }' efi/uefi.lds > "$out/discard.lds"
LDS="$out/discard.lds" link discard && topa discard && expect discard "dropped"

if (( fails )); then echo "FAIL: check_relocs_red: $fails case(s)"; exit 1; fi
echo "PASS: check_relocs_red: the real image passes, 6 bad images fail for their reason"
