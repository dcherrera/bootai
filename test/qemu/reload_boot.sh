#!/bin/bash
# reload_boot.sh — push + hot reload over SSH in headless QEMU (ssh plan 5.5), stock OpenSSH.
# One boot (ssh=1, serve=8080, rtl8139 on BootAI's own stack), then:
#   cycles    CYCLES (default 10) tools/dev_push.sh rounds: each new image logs "reloaded from",
#             `version` shows the pushed hash and the reload count, same host key, HTTP serves;
#             one round runs under HTTP traffic
#   refused   a wrong hash and a wrong size stage nothing; garbage (not PE) and a truncated image
#             (LoadImage fails) are refused by reload: the running image carries on, count unchanged
#   install   a different image (the build + 16 bytes) is reloaded, then `reload --install` writes it
#             over the ESP's BOOTX64.EFI
#   return    an image whose entry returns at once: the old image reboots; the installed build
#             comes back (cold: no reload count, the installed hash)
#   hang      an image whose entry spins, `reload --watchdog 15`: the firmware watchdog resets the
#             board into the installed build
#
# Env: EFI (default all_bootai.efi), TIMEOUT (boot, default 180 s), OUT (default build/qemu),
#      SPORT / HPORT host ports (default 18522 / 18580), CYCLES.
# Starts one QEMU and kills only that pid (and its own curl loop).
set -u
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-180}
OUT=${OUT:-build/qemu}
SPORT=${SPORT:-18522}
HPORT=${HPORT:-18580}
CYCLES=${CYCLES:-10}
MAC=52:54:00:12:34:58
SEED=00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff   # test only

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }
patch=build/test/pe_entry_patch
[[ -x $patch ]] || { echo "FAIL: $patch missing (make test-qemu-reload builds it)"; exit 2; }

command -v mformat >/dev/null && command -v mcopy >/dev/null || { echo "FAIL: mtools (mformat, mcopy) needed"; exit 2; }
K="$OUT/reload"
rm -rf "$K"
mkdir -p "$K"
ssh-keygen -q -t ed25519 -N '' -C qemu-reload -f "$K/id" || exit 2
printf 'serve=8080\nssh=1\nssh_host_seed=%s\nssh_key=%s\n' "$SEED" "$(cat "$K/id.pub")" > "$K/wifi.conf"
# a real FAT image (QEMU's fat:rw: doesn't reliably write back, and install writes the ESP)
E="$K/esp.img"
dd if=/dev/zero of="$E" bs=1048576 count=64 2>/dev/null
mformat -i "$E" :: && mmd -i "$E" ::/EFI ::/EFI/BOOT && mcopy -i "$E" "$EFI" ::/EFI/BOOT/BOOTX64.EFI &&
    mcopy -i "$E" "$K/wifi.conf" ::/wifi.conf || { echo "FAIL: building the ESP image"; exit 2; }
esp_sha() { mcopy -n -i "$E" ::/EFI/BOOT/BOOTX64.EFI "$K/esp-now.efi" 2>/dev/null && sha "$K/esp-now.efi"; }
cp "$vars_src" "$K/vars.fd"

# test images
cp "$EFI" "$K/a.efi"
{ cat "$EFI"; printf 'install-test-16b'; } > "$K/b.efi"                  # loadable, another hash
head -c 65536 "$EFI" > "$K/trunc.efi"                                       # headers ok, sections cut
yes 'not an image' | head -c 200000 > "$K/garbage.efi"
$patch "$EFI" "$K/ret.efi" return >/dev/null || exit 2
$patch "$EFI" "$K/hang.efi" hang >/dev/null || exit 2
sha() { (shasum -a 256 "$1" 2>/dev/null || sha256sum "$1") | cut -d' ' -f1; }

log="$K/serial.log"
fifo="$K/in"
mkfifo "$fifo"
exec 3<>"$fifo"
"$qemu" -nodefaults -machine q35 -cpu max -m 1024 -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$K/vars.fd" \
    -drive format=raw,file="$E" \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$SPORT-:22,hostfwd=tcp:127.0.0.1:$HPORT-:8080 \
    -device "rtl8139,netdev=n0,mac=$MAC,romfile=" \
    -serial stdio <&3 >"$log" 2>"$K/qemu.err" &
pid=$!
tpid=0
cleanup() {
    if (( tpid > 0 )) && kill -0 "$tpid" 2>/dev/null; then kill "$tpid"; wait "$tpid" 2>/dev/null; fi
    if (( pid > 0 )) && kill -0 "$pid" 2>/dev/null; then kill "$pid"; wait "$pid" 2>/dev/null; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM

count() { tr -d '\r' < "$log" | grep -Ec "$1"; }
wait_count() {   # pattern, n, seconds
    for (( t = 0; t < $3; t++ )); do
        (( $(count "$1") >= $2 )) && return 0
        kill -0 "$pid" 2>/dev/null || return 1
        sleep 1
    done
    return 1
}
fails=0
ok()   { echo "ok   (reload) $1"; }
fail() { echo "FAIL (reload) $1"; fails=$((fails + 1)); }
OPTS="-F /dev/null -o UserKnownHostsFile=$K/known_hosts -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes -o IdentityAgent=none -o WarnWeakCrypto=no -i $K/id -p $SPORT"
S() { ssh -o BatchMode=yes -o ConnectTimeout=20 $OPTS bootai@127.0.0.1 "$@" >"$K/out" 2>"$K/err"; rc=$?; }
push() {  # file [sha] [size]
    ssh -o BatchMode=yes -o ConnectTimeout=20 $OPTS bootai@127.0.0.1 "push ${3:-$(wc -c < "$1" | tr -d ' ')} ${2:-$(sha "$1")}" \
        <"$1" >"$K/out" 2>"$K/err"
    rc=$?
}
version_has() { S version </dev/null; [[ $rc == 0 ]] && tr -d '\r' < "$K/out" | grep -q "$1"; }
dev_push() { NODE_SSH_OPTS="$OPTS" WAIT=120 tools/dev_push.sh bootai@127.0.0.1 "$1" >"$K/dp.out" 2>"$K/dp.err"; rc=$?; }

wait_count "ssh: listening on port 22" 1 "$TIMEOUT" || { fail "no 'ssh: listening' in $TIMEOUT s"; exit 1; }
wait_count "HTTP server listening" 1 60 || fail "not serving"
sleep 1
ssh -o BatchMode=yes -o StrictHostKeyChecking=accept-new $OPTS bootai@127.0.0.1 version \
    </dev/null >"$K/out" 2>&1
grep -q "image sha256 $(sha "$EFI")" "$K/out" && ok "cold boot: version names the image's own hash (read from its file)" ||
    fail "cold version: $(cat "$K/out")"

# ---- cycles ----
A=$(sha "$K/a.efi")
good=0
for (( i = 1; i <= CYCLES; i++ )); do
    if (( i == 3 )); then
        ( while :; do curl -s --max-time 2 "http://127.0.0.1:$HPORT/health" >/dev/null; done ) &
        tpid=$!
    fi
    dev_push "$K/a.efi"
    if (( i == 3 )); then kill "$tpid" 2>/dev/null; wait "$tpid" 2>/dev/null; tpid=0; fi
    if [[ $rc == 0 ]] && grep -q "reloads since boot: $i" "$K/dp.out" && grep -q "image sha256 $A (hot-reloaded)" "$K/dp.out"; then
        good=$((good + 1))
        (( i == 1 )) && sed 's/^/    /' "$K/dp.out"
    else
        fail "cycle $i rc=$rc: $(tail -3 "$K/dp.err") $(tail -3 "$K/dp.out")"
        break
    fi
done
(( good == CYCLES )) && ok "$CYCLES push/reload cycles, each back over SSH with the same host key (one under HTTP traffic)"
(( $(count "reloaded from $A") >= CYCLES )) && ok "each new image logged 'reloaded from <hash>'" || fail "reloaded-from lines: $(count "reloaded from")"
(( $(count "reload: healthy, watchdog off") >= CYCLES )) && ok "each new image disarmed the watchdog once SSH listened" || fail "watchdog-off lines: $(count "watchdog off")"
h=$(curl -s --max-time 10 "http://127.0.0.1:$HPORT/health")
[[ $h == *'"status"'* ]] && ok "HTTP serves after the reloads" || fail "HTTP after reloads: $h"

# ---- refused: the running image carries on ----
n=$CYCLES
push "$K/a.efi" 0000000000000000000000000000000000000000000000000000000000000000
[[ $rc == 1 ]] && grep -q "sha256 mismatch" "$K/out" && ok "wrong hash: push refused, nothing staged" || fail "wrong hash rc=$rc $(cat "$K/out")"
S reload </dev/null
[[ $rc == 1 ]] && grep -q "nothing staged" "$K/out" && ok "reload after a refused push: nothing staged" || fail "reload after bad hash rc=$rc $(cat "$K/out")"
push "$K/a.efi" "" $(( $(wc -c < "$K/a.efi") + 1 ))
[[ $rc == 1 ]] && grep -q "size mismatch" "$K/out" && ok "wrong size: push refused" || fail "wrong size rc=$rc $(cat "$K/out")"
push "$K/garbage.efi"
[[ $rc == 0 ]] && S reload </dev/null
[[ $rc == 1 ]] && grep -q "not a PE image" "$K/out" && ok "garbage staged, reload refuses it (not PE)" || fail "garbage reload rc=$rc $(cat "$K/out")"
push "$K/trunc.efi"
[[ $rc == 0 ]] && S reload </dev/null
[[ $rc == 1 ]] && grep -q "LoadImage failed" "$K/out" && grep -q "still running this image" "$K/out" &&
    ok "a truncated image fails LoadImage: refused, still running" || fail "truncated reload rc=$rc $(cat "$K/out")"
version_has "reloads since boot: $n" && ok "the running image carried on (reload count still $n)" || fail "after refusals: $(cat "$K/out")"

# ---- install ----
B=$(sha "$K/b.efi")
dev_push "$K/b.efi"
[[ $rc == 0 ]] && grep -q "image sha256 $B" "$K/dp.out" && ok "another image (b) reloaded" || fail "b reload rc=$rc $(tail -3 "$K/dp.err")"
S "reload --install" </dev/null
[[ $rc == 0 ]] && grep -q "installed $B" "$K/out" && ok "reload --install wrote it" || fail "install rc=$rc $(cat "$K/out")"
sleep 2
[[ $(esp_sha) == "$B" ]] && ok "the ESP's BOOTX64.EFI is now image b" || fail "ESP file $(esp_sha)"

# ---- return: reboot into the installed build ----
boots=$(count "ssh: listening on port 22")
push "$K/ret.efi"
[[ $rc == 0 ]] && S reload </dev/null
[[ $rc == 0 ]] && ok "an image that returns at once: LoadImage takes it" || fail "ret reload rc=$rc $(cat "$K/out")"
wait_count "the new image returned" 1 60 && ok "StartImage came back: the old image reboots" || fail "no 'new image returned' line"
if wait_count "ssh: listening on port 22" $((boots + 1)) "$TIMEOUT"; then
    sleep 2
    version_has "image sha256 $B$" && ! grep -q "reloads since boot" "$K/out" &&
        ok "back cold on the installed build (b), same host key" || fail "after return: $(cat "$K/out") $(cat "$K/err")"
else
    fail "did not come back after the returning image"
fi

# ---- hang: the watchdog resets ----
boots=$(count "ssh: listening on port 22")
push "$K/hang.efi"
[[ $rc == 0 ]] && S "reload --watchdog 15" </dev/null
[[ $rc == 0 ]] && ok "an image that hangs: LoadImage takes it" || fail "hang reload rc=$rc $(cat "$K/out")"
t0=$(date +%s)
if wait_count "ssh: listening on port 22" $((boots + 1)) $((TIMEOUT + 30)); then
    sleep 2
    version_has "image sha256 $B$" && ok "the watchdog reset it into the installed build ($(( $(date +%s) - t0 )) s)" ||
        fail "after hang: $(cat "$K/out")"
else
    fail "no reset after the hanging image"
fi

cleanup
exec 3>&-
if (( fails )); then
    echo "FAIL (reload): $fails check(s); serial log $log"
    tr -d '\r' < "$log" | grep -E "reload|ssh: (listening|NOT)|returned" | tail -20
    exit 1
fi
echo "PASS (reload)"
