/* ram_oracle shim: just enough nvkm to compile nouveau's ramgk104.c and the bios parsers on the host (our code) */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <limits.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
#define fallthrough __attribute__((fallthrough))
#define unlikely(x) (x)
#define likely(x) (x)
#define noinline __attribute__((noinline))
#define BUG_ON(x) do { if (x) { fprintf(stderr, "BUG\n"); exit(9); } } while (0)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#include <stddef.h>
#define GFP_KERNEL 0
static inline void *kzalloc(size_t n, int f) { (void)f; return calloc(1, n); }
static inline void *kmalloc(size_t n, int f) { (void)f; return calloc(1, n); }
static inline void kfree(void *p) { free(p); }
static inline s64 div64_s64(s64 a, s64 b) { return a / b; }

struct list_head { struct list_head *next, *prev; };
#define INIT_LIST_HEAD(l) do { (l)->next = (l); (l)->prev = (l); } while (0)
static inline void list_add_tail(struct list_head *n, struct list_head *h) { n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n; }
static inline void list_add(struct list_head *n, struct list_head *h) { n->next = h->next; n->prev = h; h->next->prev = n; h->next = n; }
#define list_entry(p, t, m) container_of(p, t, m)
#define list_last_entry(h, t, m) list_entry((h)->prev, t, m)
#define list_for_each_entry(pos, h, m) \
    for (pos = list_entry((h)->next, __typeof__(*pos), m); &pos->m != (h); pos = list_entry(pos->m.next, __typeof__(*pos), m))
#define list_for_each_entry_safe(pos, n, h, m) \
    for (pos = list_entry((h)->next, __typeof__(*pos), m), n = list_entry(pos->m.next, __typeof__(*pos), m); &pos->m != (h); \
         pos = n, n = list_entry(n->m.next, __typeof__(*n), m))

struct nvkm_device;
struct nvkm_subdev { struct nvkm_device *device; };
#define nvkm_error(s, ...) fprintf(stderr, "nouveau error: " __VA_ARGS__)
#define nvkm_warn(s, ...) fprintf(stderr, "nouveau warn: " __VA_ARGS__)
#define nvkm_debug(s, ...) do { if (getenv("ORACLE_DEBUG")) fprintf(stderr, "  dbg: " __VA_ARGS__); } while (0)

struct nvkm_bios { struct nvkm_subdev subdev; u32 size; u8 *data; u32 image0_size, imaged_addr, bit_offset, bmp_offset; struct { u8 chip; } version; };
struct nvkm_pmu { int dummy; };
struct nvkm_clk { int dummy; };
struct nvkm_gpio { int dummy; };
struct nvkm_fb;
enum { NV_04, NV_10, NV_11, NV_20, NV_30, NV_40, NV_50, NV_C0, NV_E0 };
struct nvkm_device { u32 crystal; struct nvkm_bios *bios; struct nvkm_pmu *pmu; struct nvkm_clk *clk; struct nvkm_gpio *gpio;
                     void *disp; const char *cfgopt; int chipset; int card_type; };
static inline int nvkm_boolopt(const char *o, const char *n, bool d) { (void)o; (void)n; return d; }

u8  nvbios_rd08(struct nvkm_bios *, u32);
u16 nvbios_rd16(struct nvkm_bios *, u32);
u32 nvbios_rd32(struct nvkm_bios *, u32);
struct bit_entry { u8 id; u8 version; u16 length; u16 offset; };
int bit_entry(struct nvkm_bios *, u8 id, struct bit_entry *);
static inline int bmp_version(struct nvkm_bios *b) { (void)b; return 0; }
u32 nvkm_rd32(struct nvkm_device *, u32);
void nvkm_wr32(struct nvkm_device *, u32, u32);
u32 nvkm_mask(struct nvkm_device *, u32, u32, u32);
static inline u8 nvkm_rdvgac(struct nvkm_device *d, int h, u8 r) { (void)d; (void)h; (void)r; return 0; }

enum nv_clk_src { nv_clk_src_crystal, nv_clk_src_mem = 10 };
int nvkm_clk_read(struct nvkm_clk *, enum nv_clk_src);

enum nvkm_ram_type { NVKM_RAM_TYPE_UNKNOWN = 0, NVKM_RAM_TYPE_STOLEN, NVKM_RAM_TYPE_SGRAM, NVKM_RAM_TYPE_SDRAM,
    NVKM_RAM_TYPE_DDR1, NVKM_RAM_TYPE_DDR2, NVKM_RAM_TYPE_DDR3, NVKM_RAM_TYPE_GDDR2, NVKM_RAM_TYPE_GDDR3,
    NVKM_RAM_TYPE_GDDR4, NVKM_RAM_TYPE_GDDR5, NVKM_RAM_TYPE_GDDR5X, NVKM_RAM_TYPE_GDDR6, NVKM_RAM_TYPE_HBM2 };

struct dcb_gpio_func { u8 func; u8 line; u8 log[2]; u8 param; };
#define DCB_GPIO_UNUSED 0xff
int nvkm_gpio_find(struct nvkm_gpio *, int idx, u8 tag, u8 line, struct dcb_gpio_func *);

struct nvkm_memx;
int  nvkm_memx_init(struct nvkm_pmu *, struct nvkm_memx **);
int  nvkm_memx_fini(struct nvkm_memx **, bool exec);
void nvkm_memx_wr32(struct nvkm_memx *, u32 addr, u32 data);
void nvkm_memx_wait(struct nvkm_memx *, u32 addr, u32 mask, u32 data, u32 nsec);
void nvkm_memx_nsec(struct nvkm_memx *, u32 nsec);
void nvkm_memx_wait_vblank(struct nvkm_memx *);
void nvkm_memx_train(struct nvkm_memx *);
int  nvkm_memx_train_result(struct nvkm_pmu *, u32 *, int);
void nvkm_memx_block(struct nvkm_memx *);
void nvkm_memx_unblock(struct nvkm_memx *);

#include "src/h_pll.h"
struct nvkm_subdev;
int gt215_pll_calc(struct nvkm_subdev *, struct nvbios_pll *, u32 freq, int *N, int *fN, int *M, int *P);
#include "src/h_ramcfg.h"
#include "src/h_rammap.h"
#include "src/h_timing.h"
#include "src/h_M0203.h"
#include "src/h_M0205.h"
#include "src/h_M0209.h"

struct nvkm_fb { struct nvkm_subdev subdev; };
struct nvkm_ram;
struct nvkm_ram_data { struct list_head head; struct nvbios_ramcfg bios; u32 freq; };
struct nvkm_ram_func { u64 upper; void *probe_fbp, *probe_fbp_amount, *probe_fbpa_amount;
    void *(*dtor)(struct nvkm_ram *); int (*init)(struct nvkm_ram *); int (*calc)(struct nvkm_ram *, u32);
    int (*prog)(struct nvkm_ram *); void (*tidy)(struct nvkm_ram *); };
struct nvkm_ram { const struct nvkm_ram_func *func; struct nvkm_fb *fb; enum nvkm_ram_type type; u64 size;
    u32 freq; u32 mr[16]; u32 mr1_nuts; struct nvkm_ram_data *next, former, xition, target; };
int gf100_ram_ctor(const struct nvkm_ram_func *, struct nvkm_fb *, struct nvkm_ram *);
u32 gf100_ram_probe_fbp(const struct nvkm_ram_func *, struct nvkm_device *, int, int *);
u32 gf108_ram_probe_fbp_amount(const struct nvkm_ram_func *, u32, struct nvkm_device *, int, int *);
u32 gf100_ram_probe_fbpa_amount(struct nvkm_device *, int);
int nvbios_init(struct nvkm_subdev *, u32);
int nvkm_gddr5_calc(struct nvkm_ram *, bool nuts);
int nvkm_sddr3_calc(struct nvkm_ram *);
u8 nvbios_ramcfg_index(struct nvkm_subdev *);
#define get_unaligned_le16(p) ((u16)((p)[0] | ((p)[1] << 8)))
#define get_unaligned_le32(p) ((u32)((p)[0] | ((p)[1] << 8) | ((p)[2] << 16) | ((u32)(p)[3] << 24)))
#include "src/h_ramfuc.h"
