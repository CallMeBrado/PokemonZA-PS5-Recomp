// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDK saves and restores the ARM64 register file, including SP and LR.
 * A C++ return from the lifted dispatch would still use the outgoing host
 * stack. Pair each suspended guest stack with its native continuation. */
/* Native continuations use the PS5 x86-64 SysV ABI. Preserve nonvolatile
 * GPRs and FP control state. This is a cooperative call boundary, so SIMD
 * values that live across it are already spilled by the caller. */
typedef struct {
    uint32_t mxcsr;
    uint16_t fp_control, pad;
    uint64_t saved[6];
    void (*entry)(void);
    uint64_t end;
} ZaInitialFrame;
_Static_assert(sizeof(ZaInitialFrame) == 72, "stack must enter with rsp % 16 == 8");

__attribute__((naked, noinline))
static void za_swap_stack(void **save, void *resume)
{
    __asm__ volatile(
        "pushq %rbp\n"
        "pushq %rbx\n"
        "pushq %r12\n"
        "pushq %r13\n"
        "pushq %r14\n"
        "pushq %r15\n"
        "subq $8, %rsp\n"
        "stmxcsr (%rsp)\n"
        "fnstcw 4(%rsp)\n"
        "movq %rsp, (%rdi)\n"
        "movq %rsi, %rsp\n"
        "ldmxcsr (%rsp)\n"
        "fldcw 4(%rsp)\n"
        "addq $8, %rsp\n"
        "popq %r15\n"
        "popq %r14\n"
        "popq %r13\n"
        "popq %r12\n"
        "popq %rbx\n"
        "popq %rbp\n"
        "retq\n");
}

typedef struct ZaContinuation {
    struct ZaContinuation *next;
    uint64_t slot, sp, lr;
    void *host;
    void *stack;
    unsigned count;
    GuestCatch *catches[GUEST_CATCH_DEPTH];
} ZaContinuation;

/* Keep native contexts on stable storage independent of the active stack.
 * A freshly-entered stack and a resumed one both publish their predecessor
 * only once the switch has finished saving it. */
typedef struct {
    ZaContinuation *parked, *outgoing, *running;
    Ctx *cpu;
    bool retiring;
} ZaScheduler;
static _Thread_local ZaScheduler za_scheduler;

static void za_arrive(void)
{
    ZaScheduler *s = &za_scheduler;
    ZaContinuation *prev = s->outgoing;
    s->outgoing = NULL;
    if (s->retiring) {
        free(prev->stack);
        free(prev);
    } else {
        prev->next = s->parked;
        s->parked = prev;
    }
}

static void za_start_fiber(void)
{
    Ctx *cpu = za_scheduler.cpu;
    za_arrive();
    call_indirect(cpu, cpu->x[30]);
    guest_trap("fiber entry returned without switching", cpu->x[30]);
}

/* The SDK module is in the same link as the runtime in a folder build.
 * Its PLT wrapper calls DispatchFiberContext from a separate translation unit. */
extern void __real_f_7500143a74(Ctx *cpu);

void __wrap_f_7500143a74(Ctx *cpu)
{
    const uint64_t from = cpu->x[0], to = cpu->x[1];
    const uint64_t sp = cpu->x[31], lr = cpu->x[30];
    const bool done = lr == UINT64_C(0x7500140228); /* SDK fiber exit */
    ZaScheduler *s = &za_scheduler;
    ZaContinuation *here = s->running;
    if (!here) {
        here = calloc(1, sizeof *here);
        if (!here) {
            guest_trap("native fiber root allocation failed", from);
            return;
        }
        s->cpu = cpu;
    }
    ZaContinuation **p = &s->parked;
    while (*p && (*p)->slot != to)
        p = &(*p)->next;
    ZaContinuation *target = *p;
    if (target)
        *p = target->next;
    here->slot = from;
    here->sp = sp;
    here->lr = lr;
    here->count = guest_catch_count;
    memcpy(here->catches, guest_catches, here->count * sizeof(GuestCatch *));
    __real_f_7500143a74(cpu);
    static atomic_uint logged;
    if (atomic_fetch_add_explicit(&logged, 1, memory_order_relaxed) < 18 && za_fiber_log) {
        fprintf(za_fiber_log, "Fiber cpu=%p %#" PRIx64 " -> %#" PRIx64 " lr=%#" PRIx64 " -> %#" PRIx64
                " sp=%#" PRIx64 " -> %#" PRIx64 " found=%d parked=%#" PRIx64 " stack=%p\n",
                (void *)cpu, from, to, lr, cpu->x[30], sp, cpu->x[31], !!target,
                s->parked ? s->parked->slot : 0, here->stack);
        fflush(za_fiber_log);
    }
    if (target && (target->sp != cpu->x[31] || target->lr != cpu->x[30])) {
        guest_trap("stale suspended fiber", to);
        return;
    }
    if (!target) {
        if (cpu->x[30] != UINT64_C(0x75001401e0)) {
            guest_trap("missing suspended fiber", cpu->x[30]);
            return;
        }
        const size_t bytes = 1024 * 1024;
        target = calloc(1, sizeof *target);
        if (!target || !(target->stack = malloc(bytes))) {
            free(target);
            guest_trap("cannot allocate fiber stack", to);
            return;
        }
        uintptr_t top = ((uintptr_t)target->stack + bytes) & ~(uintptr_t)15;
        ZaInitialFrame *frame = (ZaInitialFrame *)(top - sizeof *frame);
        *frame = (ZaInitialFrame){.entry = za_start_fiber};
        __asm__ volatile("stmxcsr %0" : "=m"(frame->mxcsr));
        __asm__ volatile("fnstcw %0" : "=m"(frame->fp_control));
        target->host = frame;
    }
    s->outgoing = here;
    s->running = target;
    s->retiring = done;
    guest_catch_count = target->count;
    if (guest_catch_count)
        memcpy(guest_catches, target->catches, guest_catch_count * sizeof(GuestCatch *));
    za_swap_stack(&here->host, target->host);
    za_arrive();
    if (!here->stack && !s->parked) {
        s->running = NULL;
        free(here);
    }
}
