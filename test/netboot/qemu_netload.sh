#!/bin/bash
# qemu_netload.sh — headless QEMU: model weights over HTTP (ns_tcp + ba_http_fetch),
# SHA-256 checked against the manifest, then served on /v1/chat/completions.
#
#   test/netboot/qemu_netload.sh ok        # model= in the config: fetched, checked, chat answers,
#                                          /v1/models names it
#   test/netboot/qemu_netload.sh corrupt   # one byte of model.btw flipped: sha256 mismatch, nothing loaded
#   test/netboot/qemu_netload.sh missing   # model= names a folder the server doesn't have: nothing loaded
#   test/netboot/qemu_netload.sh ingot     # model.safetensors.ingot decoded while it downloads, the
#                                          rebuilt file checked against the original's SHA-256, chat answers
#   test/netboot/qemu_netload.sh ingot-corrupt   # one .ingot byte flipped: its sha256 mismatches, nothing loaded
#   test/netboot/qemu_netload.sh ingot-bad       # the same flip with a manifest made from the flipped file:
#                                          Ingot's own checks fail the decode, nothing loaded
#   test/netboot/qemu_netload.sh stream    # while a /v1 stream generates, /health and /v1/models answer
#                                          (build/test/httpload, 2 clients): all 200, done before the stream
#
# MODEL_DIR holds model.btw + vocab.btv (default build/netboot/models/smollm-135m); for the ingot
# modes INGOT_DIR holds model.safetensors.ingot, config.json, vocab.btv and source.manifest (the
# "<size> <sha256> model.safetensors" line of the original; default build/netboot/models/smollm-135m-ingot). A local static
# server (test/netboot/statichttpd.c) stands in for the boot server; the guest reaches it as 10.0.2.2.
# OVMF + a NIC with no option ROM, so BootAI's own driver and ns_* stack own it.
# Env: EFI (default all_bootai.efi), TIMEOUT (default 240), OUT (default build/qemu),
#      NIC (default e1000e; rtl8139 runs BootAI's rtl8111 driver), HPORT (hostfwd to :8080,
#      and HPORT+1, default 18473), SPORT (static server, default 18476), MEM (guest MB, default 2048),
#      SMP (guest cores, default 2: ingot decodes with its file SHA-256 on the second core).
# Starts one QEMU and one server and kills only those two pids.
set -u
mode=${1:-ok}
EFI=${EFI:-all_bootai.efi}
TIMEOUT=${TIMEOUT:-240}
OUT=${OUT:-build/qemu}
HPORT=${HPORT:-18473}
SPORT=${SPORT:-18476}   # HPORT and HPORT+1 are hostfwd
MODEL_DIR=${MODEL_DIR:-build/netboot/models/smollm-135m}
INGOT_DIR=${INGOT_DIR:-build/netboot/models/smollm-135m-ingot}
case $mode in ok|corrupt|missing|stream|ingot|ingot-corrupt|ingot-bad) ;;
    *) echo "usage: $0 ok|corrupt|missing|stream|ingot|ingot-corrupt|ingot-bad"; exit 2 ;; esac
files="model.btw vocab.btv" flip=model.btw
if [[ $mode == ingot* ]]; then
    MODEL_DIR=$INGOT_DIR files="model.safetensors.ingot config.json vocab.btv" flip=model.safetensors.ingot
    [[ -f $MODEL_DIR/source.manifest ]] || { echo "FAIL: no source.manifest in $MODEL_DIR"; exit 2; }
fi

qemu=$(command -v qemu-system-x86_64) || { echo "FAIL: qemu-system-x86_64 not found"; exit 2; }
share="$(dirname "$qemu")/../share/qemu"
code="$share/edk2-x86_64-code.fd"
vars_src="$share/edk2-i386-vars.fd"
[[ -f $code && -f $vars_src ]] || { echo "FAIL: OVMF not found in $share"; exit 2; }
[[ -f $EFI ]] || { echo "FAIL: $EFI missing (make efi)"; exit 2; }
for f in $files; do [[ -f $MODEL_DIR/$f ]] || { echo "FAIL: no $f in $MODEL_DIR"; exit 2; }; done

mkdir -p build/test "$OUT"
cc -std=c11 -Wall -Wextra -Werror -O2 -D_DEFAULT_SOURCE -o build/test/statichttpd test/netboot/statichttpd.c || exit 2
cc -std=c11 -Wall -Wextra -Werror -O2 -o build/test/httpload test/net/httpload.c || exit 2

# The store: manifest from the real files; "corrupt" serves a copy with one byte flipped
store="$OUT/netload-store"
rm -rf "$store"
mkdir -p "$store/models/m"
# The flip lands in the middle of the file (for the .ingot: inside the tensor payloads)
for f in $files; do
    [[ $mode == ingot-bad && $f == "$flip" ]] ||
        printf '%s %s %s\n' "$(wc -c < "$MODEL_DIR/$f" | tr -d ' ')" \
            "$(shasum -a 256 "$MODEL_DIR/$f" | cut -d' ' -f1)" "$f" >> "$store/models/m/manifest"
    if [[ $mode == corrupt || $mode == ingot-corrupt || $mode == ingot-bad ]] && [[ $f == "$flip" ]]; then
        cp "$MODEL_DIR/$f" "$store/models/m/$f"
        at=4096; [[ $mode == ingot* ]] && at=$(( $(wc -c < "$MODEL_DIR/$f") / 2 ))
        b=$(dd if="$store/models/m/$f" bs=1 skip=$at count=1 2>/dev/null | od -An -tu1 | tr -d ' ')
        printf "$(printf '\\%03o' $(( (b ^ 1) & 255 )))" | dd of="$store/models/m/$f" bs=1 seek=$at conv=notrunc 2>/dev/null
        [[ $mode == ingot-bad ]] && printf '%s %s %s\n' "$(wc -c < "$store/models/m/$f" | tr -d ' ')" \
            "$(shasum -a 256 "$store/models/m/$f" | cut -d' ' -f1)" "$f" >> "$store/models/m/manifest"
    else
        ln -s "$(cd "$MODEL_DIR" && pwd)/$f" "$store/models/m/$f"
    fi
done
[[ $mode == ingot* ]] && cat "$MODEL_DIR/source.manifest" >> "$store/models/m/manifest"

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
"$qemu" -nodefaults -machine q35 -cpu Nehalem -smp "${SMP:-2}" -m "${MEM:-2048}" -display none -monitor none \
    -drive if=pflash,format=raw,readonly=on,file="$code" \
    -drive if=pflash,format=raw,file="$OUT/vars-netload.fd" \
    -drive format=raw,file=fat:rw:"$esp" \
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:$HPORT-:8080,hostfwd=tcp:127.0.0.1:$((HPORT + 1))-:8080 -device "${NIC:-e1000e}",netdev=n0,romfile= \
    -serial file:"$log" 2>"$OUT/qemu-netload-$mode.err" </dev/null &
pid=$!

reply= models= running=0 lrc=1 wall_ms=0
for (( t = 0; t < TIMEOUT; t++ )); do
    kill -0 "$pid" 2>/dev/null || break
    if grep -q "HTTP server listening" "$log" 2>/dev/null; then
        sleep 2
        models=$(curl -s --max-time 15 "http://127.0.0.1:$HPORT/v1/models")
        if [[ $mode == stream ]]; then
            # a long stream; once its first token is out, load the other routes beside it
            curl -s -N --max-time 600 -H 'Content-Type: application/json' \
                -d '{"messages":[{"role":"user","content":"Count from 1 to 200, one number per line."}],"max_tokens":96,"stream":true}' \
                "http://127.0.0.1:$HPORT/v1/chat/completions" >"$OUT/stream.txt" 2>&1 &
            cpid=$!
            for (( w = 0; w < 300; w++ )); do grep -q '"content"' "$OUT/stream.txt" && break; sleep 1; done
            build/test/httpload 127.0.0.1 "$HPORT" -c 2 -P 2 -n 40 -p /health -t 60000 >"$OUT/stream-load.txt" 2>&1
            lrc=$?
            build/test/httpload 127.0.0.1 "$HPORT" -c 2 -P 2 -n 10 -p /v1/models -t 60000 >>"$OUT/stream-load.txt" 2>&1
            lrc=$(( lrc | $? ))
            running=0; kill -0 "$cpid" 2>/dev/null && running=1
            (( cpid > 0 )) && wait "$cpid"
            reply=$(cat "$OUT/stream.txt")
            break
        fi
        reply=$(curl -s --max-time 120 -w '\n%{time_total}' -H 'Content-Type: application/json' \
            -d '{"messages":[{"role":"user","content":"Say hello."}],"max_tokens":8}' \
            "http://127.0.0.1:$HPORT/v1/chat/completions")
        # the request's wall time (curl), against the inference_ms the node reports
        wall_ms=$(printf '%s\n' "$reply" | tail -1 | awk '{ printf "%d", $1 * 1000 }')
        reply=$(printf '%s\n' "$reply" | sed '$d')
        break
    fi
    sleep 1
done
if (( pid > 0 )); then kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; fi
if (( spid > 0 )); then kill "$spid" 2>/dev/null; wait "$spid" 2>/dev/null; fi

# The node's own clock (calibrated TSC): the inference_ms it reports lies inside the request's
# wall time and covers most of it (the forward is nearly all of a request). A fixed-GHz guess
# misses by the host/guest clock ratio.
timing_ok() {
    local inf
    inf=$(printf '%s' "$reply" | sed -n 's/.*"inference_ms":\([0-9]*\).*/\1/p')
    echo "  timing: inference_ms ${inf:-none}, wall ${wall_ms} ms"
    [[ -n $inf ]] && (( inf > 0 && inf <= wall_ms && inf * 2 >= wall_ms ))
}

ok=0
case $mode in
ok)
    grep -q "model: sha256 ok" "$log" && grep -q "netload: loaded" "$log" &&
        [[ $reply == *'"content"'* && $models == *'"id":"bootai-m"'* ]] &&
        timing_ok && ok=1 ;;
corrupt)
    grep -q "sha256 MISMATCH on model.btw" "$log" && ! grep -q "netload: loaded" "$log" &&
        grep -q "HTTP server listening" "$log" && ok=1 ;;
missing)
    grep -q "netload: manifest: HTTP status not 200" "$log" && ! grep -q "netload: loaded" "$log" &&
        grep -q "HTTP server listening" "$log" && ok=1 ;;
ingot)
    cores=$(( ${SMP:-2} > 1 ? 2 : 1 ))
    grep -q "ingot: $cores core" "$log" &&
    grep -q "rebuilt model.safetensors = original" "$log" && grep -q "netload: loaded .* from .ingot" "$log" &&
        [[ $reply == *'"content"'* && $models == *'"id":"bootai-m"'* ]] && ok=1 ;;
ingot-corrupt)
    grep -q "sha256 MISMATCH on model.safetensors.ingot" "$log" && ! grep -q "netload: loaded" "$log" &&
        grep -q "HTTP server listening" "$log" && ok=1 ;;
ingot-bad)
    grep -q "ingot: decode failed" "$log" && ! grep -q "netload: loaded" "$log" &&
        grep -q "HTTP server listening" "$log" && ok=1 ;;
stream)
    cat "$OUT/stream-load.txt" | sed 's/^/  /'
    echo "  stream: $(grep -c '"content"' "$OUT/stream.txt") chunks, still running when the load ended: $running"
    grep -q 'data: \[DONE\]' "$OUT/stream.txt" && (( lrc == 0 && running == 1 )) && ok=1 ;;
esac
grep -E "fetch: [0-9]+ bytes in|ingot: decoded|ingot: bf16|from .ingot in" "$log" | tr -d '\r' | sed 's/^/  /'
(( ok )) && { echo "PASS ($mode)${reply:+: ${reply:0:160}}"; exit 0; }
echo "FAIL ($mode): log $log, server log $slog, reply: ${reply:0:200}"
grep -E "netload|model:|fetch|ingot|DHCP|HTTP server|ERROR" "$log" | tr -d '\r' | head -20
exit 1
