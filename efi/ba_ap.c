/*
 * ba_ap.c — the other cores (see ba_ap.h).
 *
 * Start: a trampoline page below 1 MB (the SIPI vector is its page number). An AP starts there
 * in real mode, loads the trampoline's GDT, enters protected mode, loads the boot core's CR4
 * (less PCIDE), CR3 (must be below 4 GB), EFER (less LMA) and CR0 (paging on: long mode), jumps
 * to 64-bit code, takes its own stack and calls ap_main(index) in the BootAI image (identity
 * mapped, so the image's addresses hold). ap_main loads the boot core's IDT, sets up the FPU and
 * SSE, and waits on its mailbox. INIT and the two SIPIs go to "all excluding self" through the
 * local APIC (xAPIC MMIO or x2APIC MSRs, whichever the firmware left on).
 */

#include "efi.h"
#include "ba_ap.h"

enum { STACK_BYTES = 256 * 1024, TRAMP_MAX = 0x9F000, JOB_IDLE = 0, JOB_POSTED = 1,
       JOB_RUNNING = 2, JOB_DONE = 3 };

/* The trampoline, copied to a page below 1 MB. Offsets are from ba_ap_tramp; the data fields at
 * its end are filled in before the SIPI. */
__asm__(
    ".pushsection .text\n"
    ".balign 16\n"
    ".globl ba_ap_tramp\n .hidden ba_ap_tramp\n"
    "ba_ap_tramp:\n"
    ".code16\n"
    "    cli\n"
    "    cld\n"
    "    movw %cs, %ax\n"
    "    movw %ax, %ds\n"
    "    xorl %ebx, %ebx\n"
    "    movw %cs, %bx\n"
    "    shll $4, %ebx\n"                              /* ebx = the page's address */
    "    lgdtl (tr_gdt_desc - ba_ap_tramp)\n"
    "    movl %cr0, %eax\n"
    "    orl $1, %eax\n"
    "    movl %eax, %cr0\n"
    "    ljmpl *(tr_pm_ptr - ba_ap_tramp)\n"
    ".code32\n"
    ".globl tr_pm\n .hidden tr_pm\n"
    "tr_pm:\n"
    "    movw $0x10, %ax\n"
    "    movw %ax, %ds\n"
    "    movw %ax, %es\n"
    "    movw %ax, %ss\n"
    "    movw %ax, %fs\n"
    "    movw %ax, %gs\n"
    "    movl (tr_cr4 - ba_ap_tramp)(%ebx), %eax\n"
    "    movl %eax, %cr4\n"
    "    movl (tr_cr3 - ba_ap_tramp)(%ebx), %eax\n"
    "    movl %eax, %cr3\n"
    "    movl $0xC0000080, %ecx\n"
    "    movl (tr_efer - ba_ap_tramp)(%ebx), %eax\n"
    "    xorl %edx, %edx\n"
    "    wrmsr\n"
    "    movl (tr_cr0 - ba_ap_tramp)(%ebx), %eax\n"
    "    movl %eax, %cr0\n"
    "    ljmpl *(tr_lm_ptr - ba_ap_tramp)(%ebx)\n"
    ".code64\n"
    ".globl tr_lm\n .hidden tr_lm\n"
    "tr_lm:\n"
    "    movl %ebx, %ebx\n"
    "    movl $1, %eax\n"
    "    lock xaddl %eax, (tr_count - ba_ap_tramp)(%rbx)\n"
    "    movl %eax, %edi\n"                            /* ap_main(index) */
    "    leal 1(%rax), %ecx\n"
    "    movq (tr_stack_bytes - ba_ap_tramp)(%rbx), %rdx\n"
    "    imulq %rdx, %rcx\n"
    "    movq (tr_stacks - ba_ap_tramp)(%rbx), %rsp\n"
    "    addq %rcx, %rsp\n"
    "    andq $-16, %rsp\n"
    "    movq (tr_entry - ba_ap_tramp)(%rbx), %rax\n"
    "    callq *%rax\n"
    "1:  hlt\n"
    "    jmp 1b\n"
    ".balign 8\n"
    ".globl tr_gdt\n .hidden tr_gdt\n"
    "tr_gdt:\n"
    "    .quad 0\n"
    "    .quad 0x00CF9A000000FFFF\n"                   /* 0x08: 32-bit code */
    "    .quad 0x00CF92000000FFFF\n"                   /* 0x10: data */
    "    .quad 0x00AF9A000000FFFF\n"                   /* 0x18: 64-bit code */
    ".globl tr_gdt_desc\n .hidden tr_gdt_desc\n"
    "tr_gdt_desc: .word 31\n .long 0\n"
    ".balign 4\n"
    ".globl tr_pm_ptr\n .hidden tr_pm_ptr\n"
    "tr_pm_ptr: .long 0\n .word 0x08\n"
    ".balign 4\n"
    ".globl tr_lm_ptr\n .hidden tr_lm_ptr\n"
    "tr_lm_ptr: .long 0\n .word 0x18\n"
    ".balign 8\n"
    ".globl tr_cr0\n .hidden tr_cr0\n tr_cr0: .long 0\n"
    ".globl tr_cr3\n .hidden tr_cr3\n tr_cr3: .long 0\n"
    ".globl tr_cr4\n .hidden tr_cr4\n tr_cr4: .long 0\n"
    ".globl tr_efer\n .hidden tr_efer\n tr_efer: .long 0\n"
    ".globl tr_count\n .hidden tr_count\n tr_count: .long 0\n .long 0\n"
    ".globl tr_stacks\n .hidden tr_stacks\n tr_stacks: .quad 0\n"
    ".globl tr_stack_bytes\n .hidden tr_stack_bytes\n tr_stack_bytes: .quad 0\n"
    ".globl tr_entry\n .hidden tr_entry\n tr_entry: .quad 0\n"
    ".globl ba_ap_tramp_end\n .hidden ba_ap_tramp_end\n"
    "ba_ap_tramp_end:\n"
    ".code64\n"
    ".popsection\n");

/* Hidden: reached PC-relative, never through the GOT (whose link-time addresses would mix with
 * run-time ones in the offsets below) */
#define TRAMP_SYM extern const uint8_t __attribute__((visibility("hidden")))
TRAMP_SYM ba_ap_tramp[], ba_ap_tramp_end[], tr_pm[], tr_lm[], tr_gdt[], tr_gdt_desc[], tr_pm_ptr[];
TRAMP_SYM tr_lm_ptr[], tr_cr0[], tr_cr3[], tr_cr4[], tr_efer[], tr_count[], tr_stacks[];
TRAMP_SYM tr_stack_bytes[], tr_entry[];

typedef struct {
    void (*fn)(void *);
    void *arg;
    volatile uint32_t state;
    uint32_t pad;
} ap_mailbox;

static ap_mailbox g_box[BA_AP_MAX];
static volatile uint32_t g_up;              /* APs that reached their mailbox */
static uint32_t g_ids[BA_AP_MAX + 1];       /* local APIC ids: boot core, then each AP */
static uint32_t g_bsp_id;
static int g_started = -1;                  /* APs up, or -1 before the first start */
static const char *g_why = "";
static struct __attribute__((packed)) { uint16_t limit; uint64_t base; } g_idt;

static inline void cpu_pause(void) { __asm__ volatile("pause" ::: "memory"); }

static uint32_t apic_id(void) {
    uint32_t a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return b >> 24;
}

static uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static void wrmsr(uint32_t msr, uint64_t v) {
    __asm__ volatile("wrmsr" ::"c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static void ap_main(uint32_t index) {
    __asm__ volatile("lidt %0" ::"m"(g_idt));
    uint32_t mxcsr = 0x1F80;
    __asm__ volatile("fninit\n ldmxcsr %0" ::"m"(mxcsr));
    if (index >= BA_AP_MAX)
        for (;;) __asm__ volatile("cli; hlt");
    g_ids[index + 1] = apic_id();
    ap_mailbox *box = &g_box[index];
    __atomic_add_fetch(&g_up, 1, __ATOMIC_SEQ_CST);
    for (;;) {
        while (__atomic_load_n(&box->state, __ATOMIC_ACQUIRE) != JOB_POSTED) cpu_pause();
        box->state = JOB_RUNNING;
        box->fn(box->arg);
        __atomic_store_n(&box->state, JOB_DONE, __ATOMIC_RELEASE);
    }
}

/* One ICR write; waits for the previous one to be delivered (xAPIC) */
static void icr_send(uint64_t base, int x2apic, uint32_t low) {
    if (x2apic) {
        wrmsr(0x830, low);
        return;
    }
    volatile uint32_t *icr_lo = (volatile uint32_t *)(uintptr_t)(base + 0x300);
    volatile uint32_t *icr_hi = (volatile uint32_t *)(uintptr_t)(base + 0x310);
    for (int i = 0; i < 100000 && (*icr_lo & (1u << 12)); i++) cpu_pause();
    *icr_hi = 0;
    *icr_lo = low;
    for (int i = 0; i < 100000 && (*icr_lo & (1u << 12)); i++) cpu_pause();
}

static void put32(uint8_t *page, const uint8_t *field, uint32_t v) {
    uint8_t *p = page + (field - ba_ap_tramp);
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *page, const uint8_t *field, uint64_t v) {
    put32(page, field, (uint32_t)v);
    put32(page, field + 4, (uint32_t)(v >> 32));
}

static int start(void) {
    uint32_t a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(d & (1u << 9))) { g_why = "no local APIC"; return 0; }
    uint64_t apic = rdmsr(0x1B);
    int x2apic = (apic >> 10) & 1;
    if (!((apic >> 11) & 1)) { g_why = "local APIC disabled"; return 0; }
    uint64_t base = apic & 0xFFFFFF000ull;
    uint64_t cr0, cr3, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    if (cr3 >> 32) { g_why = "page tables above 4 GB"; return 0; }
    uint64_t efer = rdmsr(0xC0000080) & ~(1ull << 10);   /* LMA is status, not a setting */
    __asm__ volatile("sidt %0" : "=m"(g_idt));
    g_bsp_id = apic_id();
    g_ids[0] = g_bsp_id;

    uint64_t tramp = TRAMP_MAX;
    if (gBS->AllocatePages(1 /* AllocateMaxAddress */, EfiLoaderCode, 1, &tramp) != EFI_SUCCESS ||
        (tramp & 0xFFF)) {
        g_why = "no page below 1 MB";
        return 0;
    }
    uint64_t stacks = 0;
    UINTN spages = (UINTN)((uint64_t)STACK_BYTES * (BA_AP_MAX + 1) / 4096);
    if (gBS->AllocatePages(0, EfiLoaderData, spages, &stacks) != EFI_SUCCESS) {
        gBS->FreePages(tramp, 1);
        g_why = "no RAM for AP stacks";
        return 0;
    }
    uint8_t *page = (uint8_t *)(uintptr_t)tramp;
    size_t n = (size_t)(ba_ap_tramp_end - ba_ap_tramp);
    for (size_t i = 0; i < n; i++) page[i] = ba_ap_tramp[i];
    put32(page, tr_gdt_desc + 2, (uint32_t)tramp + (uint32_t)(tr_gdt - ba_ap_tramp));
    put32(page, tr_pm_ptr, (uint32_t)tramp + (uint32_t)(tr_pm - ba_ap_tramp));
    put32(page, tr_lm_ptr, (uint32_t)tramp + (uint32_t)(tr_lm - ba_ap_tramp));
    put32(page, tr_cr0, (uint32_t)cr0);
    put32(page, tr_cr3, (uint32_t)cr3);
    put32(page, tr_cr4, (uint32_t)cr4 & ~(1u << 17));          /* PCIDE only in long mode */
    put32(page, tr_efer, (uint32_t)efer);
    put64(page, tr_stacks, stacks);
    put64(page, tr_stack_bytes, STACK_BYTES);
    put64(page, tr_entry, (uint64_t)(uintptr_t)ap_main);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    icr_send(base, x2apic, 0x000C4500);                       /* INIT, all excluding self */
    gBS->Stall(10000);
    icr_send(base, x2apic, 0x000C4600 | (uint32_t)(tramp >> 12));   /* SIPI */
    gBS->Stall(200);
    icr_send(base, x2apic, 0x000C4600 | (uint32_t)(tramp >> 12));
    for (int i = 0; i < 100; i++) {                           /* up to 100 ms */
        gBS->Stall(1000);
        uint32_t entered = page[tr_count - ba_ap_tramp];
        if (entered && __atomic_load_n(&g_up, __ATOMIC_ACQUIRE) >= entered) break;
    }
    int up = (int)__atomic_load_n(&g_up, __ATOMIC_ACQUIRE);
    if (up > BA_AP_MAX) up = BA_AP_MAX;
    if (!up) g_why = "no AP answered the SIPI";
    /* The page stays: an AP that answers late still finds the trampoline */
    return up;
}

int ba_ap_start(void) {
    if (g_started < 0) g_started = start();
    return g_started;
}

const char *ba_ap_why(void) { return g_why; }

int ba_ap_count(void) { return g_started > 0 ? g_started : 0; }

int ba_ap_post(int i, void (*fn)(void *), void *arg) {
    if (i < 0 || i >= ba_ap_count() ||
        __atomic_load_n(&g_box[i].state, __ATOMIC_ACQUIRE) != JOB_IDLE)
        return -1;
    g_box[i].fn = fn;
    g_box[i].arg = arg;
    __atomic_store_n(&g_box[i].state, JOB_POSTED, __ATOMIC_RELEASE);
    return 0;
}

int ba_ap_run(void (*fn)(void *), void *arg) {
    for (int i = 0; i < ba_ap_count(); i++)
        if (ba_ap_post(i, fn, arg) == 0) return i;
    return -1;
}

int ba_ap_idle(int i) {
    return i >= 0 && i < ba_ap_count() &&
           __atomic_load_n(&g_box[i].state, __ATOMIC_ACQUIRE) == JOB_IDLE;
}

int ba_ap_done(int i) {
    return i >= 0 && i < ba_ap_count() &&
           __atomic_load_n(&g_box[i].state, __ATOMIC_ACQUIRE) == JOB_DONE;
}

void ba_ap_join(int i, void (*idle)(void *), void *ctx) {
    if (i < 0 || i >= ba_ap_count()) return;
    for (uint32_t spin = 0; !ba_ap_done(i); spin++) {
        cpu_pause();
        if (idle && (spin & 1023) == 0) idle(ctx);
    }
    __atomic_store_n(&g_box[i].state, JOB_IDLE, __ATOMIC_RELEASE);
}

int ba_ap_self(void) { return g_started > 0 && apic_id() != g_bsp_id; }

int ba_ap_ids(uint32_t *ids, int max) {
    int n = 1 + ba_ap_count();
    if (g_started < 0) { ids[0] = apic_id(); return 1; }
    for (int i = 0; i < n && i < max; i++) ids[i] = g_ids[i];
    return n < max ? n : max;
}
