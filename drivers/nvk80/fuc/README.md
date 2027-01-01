# fuc: context-switch microcode for the graphics engine's falcons

FECS (the hub falcon) and GPCCS (one per GPC) save and restore graphics/compute context. This is
the source of the code we load into them; no NVIDIA firmware is used.

Files copied unchanged from Linux `drivers/gpu/drm/nouveau/nvkm/engine/gr/fuc/` at commit
`11a8630917b681ff2f5320938b8d76b354c89d34` (the last change to that directory), under the MIT
notice each file carries:

    com.fuc hub.fuc gpc.fuc macros.fuc os.h   shared sources
    hubgk110.fuc3 gpcgk110.fuc3               the GK110 builds (hub = FECS, gpc = GPCCS)

Build (our own assembler, `../tools/fucasm*`, no envytools needed):

    make nvk80-fuc        build/nvk80/fuc/{hub,gpc}gk110.fuc3.h
    make test-nvk80-fuc   byte-identical to nouveau's generated headers (../tests/ref/)

`cc -E -P -CC -x c` preprocesses: `-CC` keeps the `/* */` comments nouveau's macros use as line
breaks, and fucasm ends a statement at a comment that spans a newline.
