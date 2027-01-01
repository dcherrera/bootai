#!/bin/sh
# stage-model.sh — on the boot server: publish a model for BootAI's netload
# (model= / model_store= in the node config) under ROOT/http/models/NAME/,
# with a manifest of "<size> <sha256> <file>" lines. Two layouts:
#   .ingot (the library):  model.safetensors.ingot, config.json, vocab.btv, and
#                          source.manifest: the "<size> <sha256> model.safetensors"
#                          line of the original, which BootAI checks the rebuilt
#                          file against (it is not served)
#   raw (smoke test only): model.btw, vocab.btv
# Files are written next to the old ones and swapped in by rename, so a node
# fetching during an update gets either the old set or the new one.
#
# Usage: stage-model.sh ROOT NAME DIR
set -eu

[ $# -eq 3 ] || { echo "usage: stage-model.sh ROOT NAME DIR" >&2; exit 2; }
root=$1 name=$2 src=$3
echo "$name" | grep -Eq '^[A-Za-z0-9][A-Za-z0-9._-]*$' || { echo "stage-model.sh: bad name $name" >&2; exit 2; }
if [ -e "$src/model.safetensors.ingot" ]; then
    files="model.safetensors.ingot config.json vocab.btv"
    [ -r "$src/source.manifest" ] || { echo "stage-model.sh: no $src/source.manifest" >&2; exit 2; }
    grep -Eq '^[0-9]+ [0-9a-f]{64} model\.safetensors$' "$src/source.manifest" &&
        [ "$(grep -c . "$src/source.manifest")" -eq 1 ] ||
        { echo "stage-model.sh: source.manifest must be one '<size> <sha256> model.safetensors' line" >&2; exit 2; }
else
    files="model.btw vocab.btv"
fi
for f in $files; do
    [ -r "$src/$f" ] || { echo "stage-model.sh: no $src/$f" >&2; exit 2; }
done

dir="$root/http/models/$name"
new="$root/http/models/.$name.new"
rm -rf "$new"
mkdir -p "$new"
for f in $files; do
    install -m 0644 "$src/$f" "$new/$f"
    printf '%s %s %s\n' "$(wc -c < "$new/$f" | tr -d ' ')" "$(sha256sum "$new/$f" | cut -d' ' -f1)" "$f" >> "$new/manifest"
done
[ -e "$src/model.safetensors.ingot" ] && cat "$src/source.manifest" >> "$new/manifest"
chmod 0644 "$new/manifest"
chmod 0755 "$new"

if [ -d "$dir" ]; then
    mv -T "$dir" "$root/http/models/.$name.old"
    mv -T "$new" "$dir"
    rm -rf "$root/http/models/.$name.old"
else
    mv -T "$new" "$dir"
fi
echo "model $name:"
sed 's/^/  /' "$dir/manifest"
