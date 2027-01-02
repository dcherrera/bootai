#!/bin/sh
# ram_oracle.sh VBIOS REGS [FROM_KHZ TO_KHZ]: check the memory reclock's port (drivers/nvk80/nv_ram*.c) against
# nouveau's own fb/ramgk104.c (MIT), fetched at a pinned tag into build/ (never into the repo or the image).
# Both plan the switch FROM -> TO (default 324000 -> 2505000) on the same VBIOS and register snapshot, then
# the way back on the registers the first script leaves; every script must be the same op for op.
#   VBIOS: a die's ROM (tools/nvk80/vbios_pull.sh); REGS: "addr value" hex lines (gpu rd over PFB 0x10f000..,
#   0x132000.., 0x1373xx, 0x1007xx, 0x0224xx/0x0225xx, 0x110200.., 0x110900.., 0x00d6xx, 0x101000, and each
#   partition's 0x11p204). Run from the repo root.
set -eu
vbios=${1:?usage: ram_oracle.sh VBIOS REGS [FROM_KHZ TO_KHZ]}
regs=${2:?usage: ram_oracle.sh VBIOS REGS [FROM_KHZ TO_KHZ]}
from=${3:-324000} to=${4:-2505000}
tag=v6.12
out=build/nvk80/oracle
nv=https://raw.githubusercontent.com/torvalds/linux/$tag/drivers/gpu/drm/nouveau
mkdir -p "$out/nouveau" "$out/src"
strip() {   # nouveau's header guard and includes off; keep inner #if/#endif
    awk 'BEGIN{g=0} /^#include/ {next} /^#ifndef __NV/ && !g {g=1; next} /^#define __NV/ && g==1 {g=2; next}
         {line[NR]=$0; n=NR} END{last=0; for(i=n;i>0;i--) if(line[i] ~ /^#endif/) {last=i; break}
         for(i=1;i<=n;i++) if(i!=last && (i in line)) print line[i]}' "$1"
}
for f in fb/ramgk104.c fb/gddr5.c fb/ramfuc.h bios/rammap.c bios/timing.c bios/M0205.c bios/M0209.c bios/M0203.c \
         bios/ramcfg.c bios/pll.c clk/pllgt215.c; do
    [ -s "$out/nouveau/$(basename $f)" ] || curl -sfL -o "$out/nouveau/$(basename $f)" "$nv/nvkm/subdev/$f"
done
for h in ramcfg rammap timing M0205 M0209 M0203 pll; do
    [ -s "$out/nouveau/$h.h" ] || curl -sfL -o "$out/nouveau/$h.h" "$nv/include/nvkm/subdev/bios/$h.h"
    strip "$out/nouveau/$h.h" > "$out/src/h_$h.h"
done
strip "$out/nouveau/ramfuc.h" > "$out/src/h_ramfuc.h"
for c in ramgk104 gddr5 rammap timing M0205 M0209 M0203 ramcfg pll pllgt215; do
    grep -v '^#include' "$out/nouveau/$c.c" > "$out/src/$c.c"
done
cc -std=gnu11 -w -O0 -include tools/nvk80/ram_oracle/shim.h -I "$out" -o "$out/oracle" tools/nvk80/ram_oracle/oracle_main.c \
   "$out"/src/*.c
cc -std=c11 -w -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o "$out/ourplan" tools/nvk80/ram_oracle/ourplan.c \
   drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c \
   drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c drivers/nvk80/nv_*.c -lm
run() {   # $1 regs, $2 from, $3 to, $4 tag: both plans, their script ops compared
    ORACLE_CUR=$2 "$out/oracle" "$vbios" "$1" "$3" > "$out/$4.nouveau" 2>&1
    "$out/ourplan" "$vbios" "$1" "$2" "$3" > "$out/$4.ours"
    grep '^M' "$out/$4.nouveau" > "$out/$4.n" || true
    grep '^M' "$out/$4.ours" > "$out/$4.o" || true
    [ -s "$out/$4.n" ] || { echo "$4: nouveau planned nothing"; cat "$out/$4.nouveau"; exit 1; }
    cmp -s "$out/$4.n" "$out/$4.o" || { echo "$4: DIFFERENT (diff $out/$4.n $out/$4.o)"; exit 1; }
    echo "$4: $(grep -c . "$out/$4.n") ops, $(grep -c 'memx script' "$out/$4.nouveau") script(s): the same"
}
run "$regs" "$from" "$to" up
{ cat "$regs"; grep '^M  wr\|^H  wr' "$out/up.nouveau" | awk '{print $3, $4}'; } > "$out/regs-after"
run "$out/regs-after" "$to" "$from" down
