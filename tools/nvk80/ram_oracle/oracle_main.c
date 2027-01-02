/* ram_oracle: nouveau's gk104 ram reclock (fb/ramgk104.c) on a VBIOS file + a register snapshot: prints the
 * memx script(s) and the host writes. Built by tools/nvk80/ram_oracle.sh against nouveau fetched into build/. */
#include "shim.h"

static struct nvkm_bios g_bios;
#define NREG 8192
static u32 g_ra[NREG], g_rv[NREG];
static int g_nr;
static int g_trace_reads;

static int rfind(u32 a) { for (int i = 0; i < g_nr; i++) if (g_ra[i] == a) return i; return -1; }
u32 nvkm_rd32(struct nvkm_device *d, u32 a) {
    (void)d;
    int i = rfind(a);
    u32 v = i >= 0 ? g_rv[i] : 0;
    if (g_trace_reads) printf("    rd %06x = %08x%s\n", a, v, i < 0 ? " (not in snapshot)" : "");
    return v;
}
static void rset(u32 a, u32 v) { int i = rfind(a); if (i < 0 && g_nr < NREG) { i = g_nr++; g_ra[i] = a; } if (i >= 0) g_rv[i] = v; }
void nvkm_wr32(struct nvkm_device *d, u32 a, u32 v) { (void)d; printf("H  wr %06x %08x\n", a, v); rset(a, v); }
u32 nvkm_mask(struct nvkm_device *d, u32 a, u32 m, u32 v) { u32 o = nvkm_rd32(d, a); nvkm_wr32(d, a, (o & ~m) | v); return o; }

static bool addr_ok(struct nvkm_bios *b, u32 *a, u8 n) {
    if (*a >= b->image0_size && b->imaged_addr) { *a -= b->image0_size; *a += b->imaged_addr; }
    return *a + n <= b->size;
}
u8 nvbios_rd08(struct nvkm_bios *b, u32 a) { return addr_ok(b, &a, 1) ? b->data[a] : 0; }
u16 nvbios_rd16(struct nvkm_bios *b, u32 a) { return addr_ok(b, &a, 2) ? get_unaligned_le16(&b->data[a]) : 0; }
u32 nvbios_rd32(struct nvkm_bios *b, u32 a) { return addr_ok(b, &a, 4) ? get_unaligned_le32(&b->data[a]) : 0; }
int bit_entry(struct nvkm_bios *b, u8 id, struct bit_entry *e) {
    u8 n = nvbios_rd08(b, b->bit_offset + 10);
    u32 at = b->bit_offset + 12;
    while (n--) {
        if (nvbios_rd08(b, at) == id) {
            e->id = id; e->version = nvbios_rd08(b, at + 1); e->length = nvbios_rd16(b, at + 2); e->offset = nvbios_rd16(b, at + 4);
            return 0;
        }
        at += nvbios_rd08(b, b->bit_offset + 9);
    }
    return -ENOENT;
}
static int g_cur = 324000;
int nvkm_clk_read(struct nvkm_clk *c, enum nv_clk_src s) { (void)c; (void)s; return g_cur; }

/* DCB GPIO v0x41 */
int nvkm_gpio_find(struct nvkm_gpio *g, int idx, u8 tag, u8 line, struct dcb_gpio_func *f) {
    (void)g; (void)idx;
    u16 dcb = nvbios_rd16(&g_bios, 0x36), t = nvbios_rd16(&g_bios, dcb + 0x0a);
    u8 hdr = nvbios_rd08(&g_bios, t + 1), cnt = nvbios_rd08(&g_bios, t + 2), len = nvbios_rd08(&g_bios, t + 3);
    for (int i = 0; i < cnt; i++) {
        u32 e = t + hdr + i * len, info = nvbios_rd32(&g_bios, e);
        u8 i1 = nvbios_rd08(&g_bios, e + 4);
        struct dcb_gpio_func x = { .line = info & 0x3f, .func = (info >> 8) & 0xff, .log = { (i1 >> 4) & 3, (i1 >> 6) & 3 }, .param = !!(info & 0x80000000u) };
        if ((line == 0xff || line == x.line) && (tag == 0xff || tag == x.func)) { *f = x; return 0; }
    }
    return -ENOENT;
}

struct nvkm_memx { int n; };
static struct nvkm_memx g_memx;
#define NOPS 4096
static struct { int op; u32 a, b, c, d; } g_ops[NOPS];
static int g_nops;
enum { OP_WR, OP_WAIT, OP_NSEC, OP_ENTER, OP_LEAVE, OP_VBLANK, OP_TRAIN };
static void op(int o, u32 a, u32 b, u32 c, u32 d) { if (g_nops < NOPS) { g_ops[g_nops].op = o; g_ops[g_nops].a = a; g_ops[g_nops].b = b; g_ops[g_nops].c = c; g_ops[g_nops].d = d; g_nops++; } }
int nvkm_memx_init(struct nvkm_pmu *p, struct nvkm_memx **m) { (void)p; *m = &g_memx; g_nops = 0; return 0; }
void nvkm_memx_wr32(struct nvkm_memx *m, u32 a, u32 d) { (void)m; op(OP_WR, a, d, 0, 0); }
void nvkm_memx_wait(struct nvkm_memx *m, u32 a, u32 mk, u32 d, u32 ns) { (void)m; op(OP_WAIT, a, mk, d, ns); }
void nvkm_memx_nsec(struct nvkm_memx *m, u32 ns) { (void)m; op(OP_NSEC, ns, 0, 0, 0); }
void nvkm_memx_wait_vblank(struct nvkm_memx *m) { (void)m; op(OP_VBLANK, 0, 0, 0, 0); }
void nvkm_memx_train(struct nvkm_memx *m) { (void)m; op(OP_TRAIN, 0, 0, 0, 0); }
int nvkm_memx_train_result(struct nvkm_pmu *p, u32 *r, int n) { (void)p; (void)r; (void)n; return -ENOSYS; }
void nvkm_memx_block(struct nvkm_memx *m) { (void)m; op(OP_ENTER, 0, 0, 0, 0); }
void nvkm_memx_unblock(struct nvkm_memx *m) { (void)m; op(OP_LEAVE, 0, 0, 0, 0); }
int nvkm_memx_fini(struct nvkm_memx **m, bool exec) {
    (void)m;
    printf("== memx script, %d ops, %s\n", g_nops, exec ? "EXEC" : "discarded");
    for (int i = 0; i < g_nops; i++) {
        switch (g_ops[i].op) {
        case OP_WR: printf("M  wr %06x %08x\n", g_ops[i].a, g_ops[i].b); if (exec) rset(g_ops[i].a, g_ops[i].b); break;
        case OP_WAIT: printf("M  wait %06x & %08x == %08x, %u ns\n", g_ops[i].a, g_ops[i].b, g_ops[i].c, g_ops[i].d); break;
        case OP_NSEC: printf("M  nsec %u\n", g_ops[i].a); break;
        case OP_ENTER: printf("M  enter\n"); break;
        case OP_LEAVE: printf("M  leave\n"); break;
        case OP_VBLANK: printf("M  vblank\n"); break;
        default: printf("M  train\n"); break;
        }
    }
    g_nops = 0;
    return 0;
}

int gf100_ram_ctor(const struct nvkm_ram_func *f, struct nvkm_fb *fb, struct nvkm_ram *r) { r->func = f; r->fb = fb; r->type = NVKM_RAM_TYPE_GDDR5; return 0; }
u32 gf100_ram_probe_fbp(const struct nvkm_ram_func *f, struct nvkm_device *d, int a, int *b) { (void)f; (void)d; (void)a; (void)b; return 0; }
u32 gf108_ram_probe_fbp_amount(const struct nvkm_ram_func *f, u32 x, struct nvkm_device *d, int a, int *b) { (void)f; (void)x; (void)d; (void)a; (void)b; return 0; }
u32 gf100_ram_probe_fbpa_amount(struct nvkm_device *d, int a) { (void)d; (void)a; return 0; }
int nvbios_init(struct nvkm_subdev *s, u32 a) { (void)s; printf("H  init script 0x%04x\n", a); return 0; }
int nvkm_sddr3_calc(struct nvkm_ram *r) { (void)r; return -ENOSYS; }
int gk104_ram_new_(const struct nvkm_ram_func *, struct nvkm_fb *, struct nvkm_ram **);
int gk104_ram_calc(struct nvkm_ram *, u32);
int gk104_ram_prog(struct nvkm_ram *);
void gk104_ram_tidy(struct nvkm_ram *);
int gk104_ram_init(struct nvkm_ram *);
const struct nvkm_ram_func ora_func = { .calc = gk104_ram_calc, .prog = gk104_ram_prog, .tidy = gk104_ram_tidy };

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: oracle VBIOS.rom REGS.txt KHZ [init]\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    static u8 rom[0x80000];
    u32 n = (u32)fread(rom, 1, sizeof rom, f);
    fclose(f);
    g_bios.data = rom; g_bios.size = n;
    for (u32 o = 0; o + 0x1a < n;) {   /* the image chain */
        if (rom[o] != 0x55 || rom[o + 1] != 0xaa) break;
        u32 p = o + get_unaligned_le16(&rom[o + 0x18]);
        u32 len = get_unaligned_le16(&rom[p + 0x10]) * 512u;
        u8 type = rom[p + 0x14], last = rom[p + 0x15] & 0x80;
        if (o == 0) g_bios.image0_size = len;
        if (type == 0xe0 && !g_bios.imaged_addr) g_bios.imaged_addr = o;
        (void)last;
        if (!len) break;
        o += len;
    }
    for (u32 o = g_bios.image0_size; o + 0x20 < n && !g_bios.imaged_addr; o += 512) {   /* NPDE chains past "last": scan */
        if (!((rom[o] == 0x55 && rom[o + 1] == 0xaa) || (rom[o] == 0x56 && rom[o + 1] == 0x4e))) continue;   /* NV images: "VN" */
        u32 p = o + get_unaligned_le16(&rom[o + 0x18]);
        if (p + 0x16 < n && (!memcmp(rom + p, "PCIR", 4) || !memcmp(rom + p, "NPDS", 4)) && rom[p + 0x14] == 0xe0) g_bios.imaged_addr = o;
    }
    for (u32 o = 0; o + 5 < g_bios.image0_size; o++)
        if (rom[o] == 0xff && rom[o + 1] == 0xb8 && !memcmp(rom + o + 2, "BIT", 3)) { g_bios.bit_offset = o; break; }
    printf("image0 %u, 0xe0 image at 0x%x, BIT at 0x%x\n", g_bios.image0_size, g_bios.imaged_addr, g_bios.bit_offset);
    FILE *r = fopen(argv[2], "r");
    u32 a, v;
    while (fscanf(r, "%x %x", &a, &v) == 2) rset(a, v);
    fclose(r);
    static struct nvkm_device dev;
    static struct nvkm_pmu pmu;
    static struct nvkm_clk clk;
    static struct nvkm_gpio gpio;
    static struct nvkm_fb fb;
    dev.crystal = 27000; dev.bios = &g_bios; dev.pmu = &pmu; dev.clk = &clk; dev.gpio = &gpio; dev.chipset = 0xf1; dev.card_type = NV_E0;
    g_bios.subdev.device = &dev;
    fb.subdev.device = &dev;
    struct nvkm_ram *ram = 0;
    int ret = gk104_ram_new_(&ora_func, &fb, &ram);
    printf("gk104_ram_new_: %d\n", ret);
    if (ret) return 1;
    if (argc > 4 && !strcmp(argv[4], "init")) { ret = gk104_ram_init(ram); printf("gk104_ram_init: %d\n", ret); }
    u32 khz = (u32)strtoul(argv[3], 0, 0);
    if (getenv("ORACLE_CUR")) g_cur = atoi(getenv("ORACLE_CUR"));
    for (int pass = 0; pass < 4; pass++) {
        ret = ram->func->calc(ram, khz);
        printf("== calc pass %d: %d\n", pass, ret);
        if (ret) break;
        ret = ram->func->prog(ram);
        printf("== prog pass %d: %d\n", pass, ret);
        if (ret <= 0) break;
    }
    ram->func->tidy(ram);
    return 0;
}
