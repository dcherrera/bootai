#!/bin/sh
# kepas_check.sh ENVYAS: check kepas against envytools' envyas (MIT; built from source, never in the
# repo or the image). Regenerates nothing: it compares.
#   1. the corpus: envyas's words must equal drivers/nvk80/tests/ref/kepas_corpus.envyas
#   2. every kernel in drivers/nvk80/kernels: envyas on kepas's listing (-l) must give kepas's words (-w)
# Run from the repo root after `make nvk80-kepas`. ENVYAS: path to the envyas binary (envytools f102b823).
set -eu
envyas=${1:?usage: kepas_check.sh PATH/TO/envyas}
out=build/nvk80/check
mkdir -p "$out"
"$envyas" -m gk110 -w drivers/nvk80/tests/ref/kepas_corpus.kas > "$out/corpus.envyas"
cmp "$out/corpus.envyas" drivers/nvk80/tests/ref/kepas_corpus.envyas
echo "corpus: envyas gives the committed words"
for k in drivers/nvk80/kernels/*.kas; do
  n=$(basename "$k" .kas)
  build/nvk80/kepas -w "$out/$n.kepas" -l "$out/$n.lst" "$k"
  "$envyas" -m gk110 -w "$out/$n.lst" > "$out/$n.envyas"
  cmp "$out/$n.kepas" "$out/$n.envyas"
  echo "$n: envyas on kepas's listing gives kepas's words ($(grep -c , "$out/$n.kepas") words of 32 bits)"
done
