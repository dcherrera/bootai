#!/bin/bash
# qemu_netload.sh — headless QEMU: model weights over HTTP (ns_tcp + ba_http_fetch),
# SHA-256 checked against the manifest, then served on /v1/chat/completions.
#
#   test/netboot/qemu_netload.sh ok        # model= in the config: fetched, checked, chat answers,
#                                          /v1/models names it
#   test/netboot/qemu_netload.sh corrupt   # one byte of model.btw flipped: sha256 mismatch, nothing loaded
#   test/netboot/qemu_netload.sh missing   # model= names a folder the server doesn't have: nothing loaded
#
# MODEL_DIR holds model.btw + vocab.btv (default build/netboot/models/smollm-135m). A local static
# server (test/netboot/statichttpd.c) stands in for the boot server; the guest reaches it as 10.0.2.2.
# OVMF + a NIC with no option ROM, so BootAI's own driver and ns_* stack own it.
# Env: EFI (default all_bootai.efi), TIMEOUT (default 240), OUT (default build/qemu),
#      NIC (default e1000e; rtl8139 runs BootAI's rtl8111 driver), HPORT (hostfwd to :8080,
#      default 18473), SPORT (static server, default 18474), MEM (guest MB, default 2048).
# Starts one QEMU and one server and kills only those two pids.
set -u
mode=${1:-ok}
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-240}
OUT=${OUT:-build/qemu}
HPORT=${HPORT:-18473}
SPORT=${SPORT:-18474}
MODEL_DIR=${MODEL_DIR:-build/netboot/models/smollm-135m}
case $mode in ok|corrupt|missing) ;; *) echo "usage: $0 ok|corrupt|missing"; exit 2 ;; esac

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }
[[ -f $MODEL_DIR/model.btw && -f $MODEL_DIR/vocab.btv ]] || { echo "FAIL: no model.btw + vocab.btv in $MODEL_DIR"; exit 2; }

mkdir -p build/test "$OUT"
cc -std=c11 -Wall -Wextra -Werror -O2 -D_DEFAULT_SOURCE -o build/test/statichttpd test/netboot/statichttpd.c || exit 2

# The store: manifest from the real files; "corrupt" serves a copy with one byte flipped
store="$OUT/netload-store"
rm -rf "$store"
mkdir -p "$store/models/m"
for f in model.btw vocab.btv; do
    printf '%s %s %s\n' "$(wc -c < "$MODEL_DIR/$f" | tr -d ' ')" \
        "$(shasum -a 256 "$MODEL_DIR/$f" | cut -d' ' -f1)" "$f" >> "$store/models/m/manifest"
    if [[ $mode == corrupt && $f == model.btw ]]; then
        cp "$MODEL_DIR/$f" "$store/models/m/$f"
        b=$(dd if="$store/models/m/$f" bs=1 skip=4096 count=1 2>/dev/null | od -An -tu1 | tr -d ' ')
        printf "$(printf '\\%03o' $(( (b ^ 1) & 255 )))" | dd of="$store/models/m/$f" bs=1 seek=4096 conv=notrunc 2>/dev/null
    else
        ln -s "$(cd "$MODEL_DIR" && pwd)/$f" "$store/models/m/$f"
    fi
done

esp="$OUT/esp-netload"
rm -rf "$esp"
mkdir -p "$esp/EFI/BOOT"
cp "$EFI" "$esp/EFI/BOOT/BOOTX64.EFI"
name=m; [[ $mode == missing ]] && name=nosuch
printf 'serve=8080\nmodel_store=http://10.0.2.2:%s/models\nmodel=%s\n' "$SPORT" "$name" > "$esp/wifi.conf"
cp "$vars_src" "$OUT/vars-netload.fd"
log="$OUT/serial-netload-$mode.log"
slog="$OUT/httpd-netload-$mode.log"
rm -f "$log"

build/test/statichttpd "$store" "$SPORT" 2>"$slog" &
spid=$!
"$qemu" -nodefaults -machine q35 -cpu Nehalem -m "${MEM:-2048}" -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars-netload.fd" \
    -drive format=raw,file=fat:rw:"$esp" \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$HPORT-:8080 -device "${NIC:-e1000e}",netdev=n0,romfile= \
    -serial file:"$log" 2>"$OUT/qemu-netload-$mode.err" </dev/null &
pid=$!

reply= models=
for (( t = 0; t < TIMEOUT; t++ )); do
    kill -0 "$pid" 2>/dev/null || break
    if grep -q "HTTP server listening" "$log" 2>/dev/null; then
        sleep 2
        models=$(curl -s --max-time 15 "http://127.0.0.1:$HPORT/v1/models")
        reply=$(curl -s --max-time 120 -H 'Content-Type: application/json' \
            -d '{"messages":[{"role":"user","content":"Say hello."}],"max_tokens":8}' \
            "http://127.0.0.1:$HPORT/v1/chat/completions")
        break
    fi
    sleep 1
done
if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
if (( spid > 0 )); then kill "$spid" 2>/dev/null; wait "$spid" 2>/dev/null; fi

ok=0
case $mode in
ok)
    grep -q "model: sha256 ok" "$log" && grep -q "netload: loaded" "$log" &&
        [[ $reply == *'"content"'* && $models == *'"id":"bootai-m"'* ]] && ok=1 ;;
corrupt)
    grep -q "sha256 MISMATCH on model.btw" "$log" && ! grep -q "netload: loaded" "$log" &&
        grep -q "HTTP server listening" "$log" && ok=1 ;;
missing)
    grep -q "netload: manifest: HTTP status not 200" "$log" && ! grep -q "netload: loaded" "$log" &&
        grep -q "HTTP server listening" "$log" && ok=1 ;;
esac
grep -E "fetch: [0-9]+ bytes in" "$log" | tr -d '\r' | sed 's/^/  /'
(( ok )) && { echo "PASS ($mode)${reply:+: ${reply:0:160}}"; exit 0; }
echo "FAIL ($mode): log $log, server log $slog, reply: ${reply:0:200}"
grep -E "netload|model:|fetch|DHCP|HTTP server|ERROR" "$log" | tr -d '\r' | head -20
exit 1
