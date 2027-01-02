#!/bin/sh
# kepas_check.sh ENVYAS: check kepas against envytools' envyas (MIT; built from source, never in the
# repo or the image). Regenerates nothing: it compares.
#   1. the corpus: envyas's words must equal drivers/nvk80/tests/ref/kepas_corpus.envyas
#   2. every kernel in drivers/nvk80/kernels: envyas on kepas's listing (-l) must give kepas's words (-w);
#      the one known difference is bar sync with numbers, where envyas reads 0x0 as $r255 and kepas takes
#      the immediate (Mesa's encoding): a differing word passes only if envydis reads both the same
# Run from the repo root after `make nvk80-kepas`. ENVYAS: path to the envyas binary (envytools f102b823).
set -eu
envyas=${1:?usage: kepas_check.sh PATH/TO/envyas}
envydis=$(dirname "$envyas")/envydis
# one 64-bit word per line (high word first), as envydis -W reads them
pairs() { tr -d ' \n' < "$1" | tr ',' '\n' | grep . | paste - - | awk '{printf "%s%s\n", $2, substr($1, 3)}'; }
out=build/nvk80/check
mkdir -p "$out"
"$envyas" -m gk110 -w drivers/nvk80/tests/ref/kepas_corpus.kas > "$out/corpus.envyas"
cmp "$out/corpus.envyas" drivers/nvk80/tests/ref/kepas_corpus.envyas
echo "corpus: envyas gives the committed words"
for k in drivers/nvk80/kernels/*.kas; do
  n=$(basename "$k" .kas)
  build/nvk80/kepas -w "$out/$n.kepas" -l "$out/$n.lst" "$k"
  "$envyas" -m gk110 -w "$out/$n.lst" > "$out/$n.envyas"
  if ! cmp -s "$out/$n.kepas" "$out/$n.envyas"; then
    pairs "$out/$n.kepas" > "$out/$n.k64"
    pairs "$out/$n.envyas" > "$out/$n.e64"
    paste -d' ' "$out/$n.k64" "$out/$n.e64" | awk '$1 != $2' > "$out/$n.diff"
    while read -r k e; do
      dk=$(echo "$k" | "$envydis" -m gk110 -W | sed 's/\x1b\[[0-9;]*m//g; s/^[^:]*: *[0-9a-f]* [0-9a-f]* *//')
      de=$(echo "$e" | "$envydis" -m gk110 -W | sed 's/\x1b\[[0-9;]*m//g; s/^[^:]*: *[0-9a-f]* [0-9a-f]* *//')
      case "$dk" in "bar sync"*) ;; *) echo "$n: $k vs envyas $e: not a bar" >&2; exit 1 ;; esac
      [ "$dk" = "$de" ] || { echo "$n: $k reads \"$dk\", envyas's $e \"$de\"" >&2; exit 1; }
    done < "$out/$n.diff"
    echo "$n: $(wc -l < "$out/$n.diff" | tr -d ' ') bar word(s) in the immediate form envyas does not pick; envydis reads them the same"
  fi
  echo "$n: envyas on kepas's listing gives kepas's words otherwise ($(grep -c , "$out/$n.kepas") words of 32 bits)"
done
