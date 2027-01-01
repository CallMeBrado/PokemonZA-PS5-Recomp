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
    /* Lifted callers retain their Ctx pointer across a yield. A movable
     * stack must never point at a worker that may already be running again. */
    Ctx registers;
    unsigned count;
    GuestCatch *catches[GUEST_CATCH_DEPTH];
} ZaContinuation;

/* Keep native contexts on stable storage independent of the active stack.
 * A freshly-entered stack and a resumed one both publish their predecessor
 * only once the switch has finished saving it. */
typedef struct {
    ZaContinuation *root, *outgoing, *running;
    Ctx *cpu;
    bool retiring;
} ZaScheduler;
static _Thread_local ZaScheduler za_scheduler;

/* Only heap-backed fibers migrate. A worker's native stack must resume
 * on that worker, even when two roots use the same guest slot. */
static atomic_flag za_park_lock = ATOMIC_FLAG_INIT;
static ZaContinuation *za_parked;

static void za_lock(void)
{
    while (atomic_flag_test_and_set_explicit(&za_park_lock, memory_order_acquire))
        __asm__ volatile("pause");
}

static ZaContinuation *za_take(ZaScheduler *s, uint64_t slot)
{
    if (s->root && s->root->slot == slot) {
        ZaContinuation *root = s->root;
        s->root = NULL;
        return root;
    }
    za_lock();
    ZaContinuation **link = &za_parked;
    while (*link && (*link)->slot != slot)
        link = &(*link)->next;
    ZaContinuation *target = *link;
    if (target)
        *link = target->next;
    atomic_flag_clear_explicit(&za_park_lock, memory_order_release);
    return target;
}

/* Horizon uses the address of a worker's original Ctx for thread identity. */
__attribute__((noinline)) Ctx *za_worker_context(Ctx *cpu)
{
    ZaScheduler *s = &za_scheduler;
    return s->running && &s->running->registers == cpu ? s->cpu : cpu;
}

/* Reload TLS on the receiving thread. No scheduler pointer captured before
 * za_swap_stack is safe to use after a cross-worker resume. */
static __attribute__((noinline)) void za_arrive(void)
{
    ZaScheduler *s = &za_scheduler;
    ZaContinuation *prev = s->outgoing;
    s->outgoing = NULL;
    if (s->retiring) {
        free(prev->stack);
        free(prev);
    } else if (!prev->stack) {
        s->root = prev;
    } else {
        za_lock();
        prev->next = za_parked;
        za_parked = prev;
        atomic_flag_clear_explicit(&za_park_lock, memory_order_release);
    }
    if (!s->running->stack) {
        free(s->running);
        s->running = NULL;
    }
}

static void za_start_fiber(void)
{
    Ctx *cpu = &za_scheduler.running->registers;
    za_arrive();
    call_indirect(cpu, cpu->x[30]);
    guest_trap("fiber entry returned without switching", cpu->x[30]);
}

/* lifted: the SDK's recompiled switch, which changes the guest registers. */
void pokopia_fiber_switch(Ctx *cpu, void (*lifted)(Ctx *))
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
    ZaContinuation *target = za_take(s, to);
    here->slot = from;
    here->sp = sp;
    here->lr = lr;
    here->count = guest_catch_count;
    memcpy(here->catches, guest_catches, here->count * sizeof(GuestCatch *));
    lifted(cpu);
    static atomic_uint logged;
    if (atomic_fetch_add_explicit(&logged, 1, memory_order_relaxed) < 18 && za_fiber_log) {
        fprintf(za_fiber_log, "Fiber cpu=%p %#" PRIx64 " -> %#" PRIx64 " lr=%#" PRIx64 " -> %#" PRIx64
                " sp=%#" PRIx64 " -> %#" PRIx64 " found=%d parked=%#" PRIx64 " stack=%p\n",
                (void *)cpu, from, to, lr, cpu->x[30], sp, cpu->x[31], !!target,
                s->root ? s->root->slot : 0, here->stack);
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
    /* The SDK restored SP, LR and the guest callee-saved registers in
     * the outgoing Ctx. Transfer that state, including this worker's TLS,
     * to the stable Ctx used by the destination's native call chain. */
    Ctx *resume = target->stack ? &target->registers : s->cpu;
    *resume = *cpu;
    s->outgoing = here;
    s->running = target;
    s->retiring = done;
    guest_catch_count = target->count;
    if (guest_catch_count)
        memcpy(guest_catches, target->catches, guest_catch_count * sizeof(GuestCatch *));
    za_swap_stack(&here->host, target->host);
    za_arrive();
}

#ifndef POKOPIA_GAME_MODULE
/* The SDK module is in the same link as the runtime in a folder build. Its PLT wrapper calls DispatchFiberContext
 * from a separate translation unit. A game module has its own wrapper (ps5/game-api/game_exports.cpp). */
extern void __real_f_7500143a74(Ctx *cpu);
void __wrap_f_7500143a74(Ctx *cpu) { pokopia_fiber_switch(cpu, __real_f_7500143a74); }
#endif
