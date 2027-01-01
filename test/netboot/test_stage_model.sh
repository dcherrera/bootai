#!/bin/sh
# test_stage_model.sh — boot-server test (Linux coreutils: the boot server's
# tools use sha256sum, install and mv -T): server/stage-model.sh and the
# model.conf part of server/place.sh, in a throwaway ROOT under WORKDIR.
#   1. the manifest lists model.btw + vocab.btv with their real sizes and sha256
#   2. a restage replaces the files and the manifest; no temp folders are left
#   3. a bad name and a missing file are refused
#   4. place.sh injects conf/<mac>.conf AND conf/<mac>.model.conf into the node image
#   5. the .ingot layout: .ingot, config.json, vocab.btv + the original's source.manifest line;
#      a bad or missing source.manifest is refused
# Usage: test_stage_model.sh SERVER_TOOLS_DIR IMAGE.img.gz WORKDIR     Exit: 0 pass, 1 fail.
set -u

tools=${1:?usage: test_stage_model.sh SERVER_TOOLS_DIR IMAGE.img.gz WORKDIR}
img=${2:?image}
w=${3:?workdir}/test_stage_model
rm -rf "$w"; mkdir -p "$w/src" "$w/root/http" "$w/root/conf"
fail=0
check() { if [ "$1" -eq 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fail=1; fi; }

head -c 300000 /dev/urandom > "$w/src/model.btw"
head -c 1234 /dev/urandom > "$w/src/vocab.btv"
sh "$tools/stage-model.sh" "$w/root" tiny "$w/src" >/dev/null
m="$w/root/http/models/tiny/manifest"
want=$(for f in model.btw vocab.btv; do
    printf '%s %s %s\n' "$(wc -c < "$w/src/$f" | tr -d ' ')" "$(sha256sum "$w/src/$f" | cut -d' ' -f1)" "$f"; done)
[ "$(cat "$m" 2>/dev/null)" = "$want" ]; check $? "manifest has real sizes + sha256"
cmp -s "$w/src/model.btw" "$w/root/http/models/tiny/model.btw"; check $? "model.btw staged"

head -c 5000 /dev/urandom > "$w/src/vocab.btv"
sh "$tools/stage-model.sh" "$w/root" tiny "$w/src" >/dev/null
grep -q "^5000 $(sha256sum "$w/src/vocab.btv" | cut -d' ' -f1) vocab.btv$" "$m"; check $? "restage updates the manifest"
[ -z "$(ls -A "$w/root/http/models" | grep -v '^tiny$')" ]; check $? "no temp folders left"

sh "$tools/stage-model.sh" "$w/root" ../x "$w/src" >/dev/null 2>&1
[ $? -ne 0 ]; check $? "bad name refused"
rm "$w/src/vocab.btv"
sh "$tools/stage-model.sh" "$w/root" other "$w/src" >/dev/null 2>&1
[ $? -ne 0 ] && [ ! -d "$w/root/http/models/other" ]; check $? "missing file refused, nothing staged"

mac=aa-bb-cc-dd-ee-ff
printf 'serve=8080\n' > "$w/root/conf/$mac.conf"
printf 'model_store=http://192.0.2.1:1/models\nmodel=tiny' > "$w/root/conf/$mac.model.conf"   # no final newline
sh "$tools/place.sh" "$w/root" "$img" "$mac" >/dev/null
gzip -dc "$w/root/http/nodes/$mac/bootai-duet.img.gz" > "$w/node.img"
grep -aq 'serve=8080$' "$w/node.img" && grep -aq '^model_store=http://192.0.2.1:1/models$' "$w/node.img" &&
    grep -aq '^model=tiny$' "$w/node.img"; check $? "place.sh injects conf + model.conf"
[ -z "$(ls -A "$w/root/conf" | grep '^\.inject')" ]; check $? "no combined conf left behind"

mkdir -p "$w/ing"
head -c 200000 /dev/urandom > "$w/ing/model.safetensors.ingot"
printf '{"model_type": "qwen2"}\n' > "$w/ing/config.json"
head -c 1234 /dev/urandom > "$w/ing/vocab.btv"
src_line="300000 $(printf '%064d' 7) model.safetensors"
printf '%s\n' "$src_line" > "$w/ing/source.manifest"
sh "$tools/stage-model.sh" "$w/root" ing "$w/ing" >/dev/null
m="$w/root/http/models/ing/manifest"
want=$(for f in model.safetensors.ingot config.json vocab.btv; do
    printf '%s %s %s\n' "$(wc -c < "$w/ing/$f" | tr -d ' ')" "$(sha256sum "$w/ing/$f" | cut -d' ' -f1)" "$f"; done
    echo "$src_line")
[ "$(cat "$m" 2>/dev/null)" = "$want" ]; check $? ".ingot manifest: three files + the original's line"
[ ! -e "$w/root/http/models/ing/model.safetensors" ] && [ ! -e "$w/root/http/models/ing/source.manifest" ]
check $? ".ingot: the original is not served"
printf '1 abc model.safetensors\n' > "$w/ing/source.manifest"
sh "$tools/stage-model.sh" "$w/root" ing2 "$w/ing" >/dev/null 2>&1
[ $? -ne 0 ] && [ ! -d "$w/root/http/models/ing2" ]; check $? ".ingot: a bad source.manifest is refused"
rm "$w/ing/source.manifest"
sh "$tools/stage-model.sh" "$w/root" ing2 "$w/ing" >/dev/null 2>&1
[ $? -ne 0 ] && [ ! -d "$w/root/http/models/ing2" ]; check $? ".ingot: no source.manifest is refused"

rm -rf "$w"
[ $fail -eq 0 ] && echo "all passed"
exit $fail
