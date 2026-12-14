// SPDX-License-Identifier: GPL-3.0-or-later
/* Host only, x86-64 SysV. Build with clang -std=c11 -O2 -Iboot/r41-cold-check test_za_fiber.c */
#define _POSIX_C_SOURCE 200809L
#undef NDEBUG
#include <assert.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct { uint64_t x[32]; } Ctx;
typedef struct { int marker; } GuestCatch;
enum { GUEST_CATCH_DEPTH = 4, ROOT = 0, FIBER = 1 };
static _Thread_local GuestCatch *guest_catches[GUEST_CATCH_DEPTH];
static _Thread_local unsigned guest_catch_count;
static FILE *za_fiber_log;
static const char *expected_trap;

static _Noreturn void guest_trap(const char *reason, uint64_t detail)
{
    if (expected_trap && !strcmp(reason, expected_trap))
        _Exit(0);
    fprintf(stderr, "Unexpected trap %s (%#" PRIx64 ")\n", reason, detail);
    _Exit(1);
}
static void call_indirect(Ctx *, uint64_t);
#include "za_fiber.inc"

#define ENTRY UINT64_C(0x75001401e0)
#define EXIT_LR UINT64_C(0x7500140228)
static uint64_t sp[2], lr[2];
static unsigned phase;

/* Only SP and LR participate in the wrapper's saved-slot validation. */
void __real_f_7500143a74(Ctx *cpu)
{
    const uint64_t from = cpu->x[0], to = cpu->x[1];
    assert(from < 2 && to < 2 && from != to);
    sp[from] = cpu->x[31];
    lr[from] = cpu->x[30];
    cpu->x[31] = sp[to];
    cpu->x[30] = lr[to];
}

static void transfer(Ctx *cpu, unsigned from, uint64_t return_pc)
{
    cpu->x[0] = from;
    cpu->x[1] = from == ROOT ? FIBER : ROOT;
    cpu->x[30] = return_pc;
    __wrap_f_7500143a74(cpu);
    assert(cpu->x[30] == return_pc && cpu->x[31] == sp[from]);
}

static void call_indirect(Ctx *cpu, uint64_t pc)
{
    assert(pc == ENTRY && !phase && !guest_catch_count);
    GuestCatch local = {42};
    guest_catches[guest_catch_count++] = &local;
    phase = 1;
    transfer(cpu, FIBER, 0x3300);
    assert(guest_catch_count == 1 && guest_catches[0] == &local && local.marker == 42);
    phase = 2;
    transfer(cpu, FIBER, EXIT_LR);
    abort(); /* A completed fiber must never resume. */
}

enum Scenario { NORMAL, STALE_SP, STALE_LR, MISSING };
static void exercise(enum Scenario scenario)
{
    Ctx cpu = {0};
    GuestCatch a = {1}, b = {2};
    guest_catches[0] = &a;
    guest_catches[1] = &b;
    guest_catch_count = 2;
    phase = 0;
    cpu.x[31] = 0x10000;
    sp[FIBER] = 0x20000;
    lr[FIBER] = scenario == MISSING ? 0x3300 : ENTRY;
    transfer(&cpu, ROOT, 0x1100);
    assert(phase == 1 && za_scheduler.parked && guest_catch_count == 2);
    assert(guest_catches[0] == &a && guest_catches[1] == &b);
    if (scenario == STALE_SP)
        sp[FIBER] += 16;
    if (scenario == STALE_LR)
        lr[FIBER] = ENTRY; /* The guest reused a still-parked slot. */
    transfer(&cpu, ROOT, 0x2200);
    assert(phase == 2 && guest_catch_count == 2 && guest_catches[0] == &a && guest_catches[1] == &b);
    assert(!za_scheduler.running && !za_scheduler.outgoing && !za_scheduler.parked);
    guest_catch_count = 0;
}

int main(void)
{
    for (unsigned i = 0; i < 100; ++i)
        exercise(NORMAL);
    /* A guest trap terminates execution, so isolate each negative case. */
    for (enum Scenario test = STALE_SP; test <= MISSING; ++test) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            expected_trap = test == MISSING ? "missing suspended fiber" : "stale suspended fiber";
            exercise(test);
            _Exit(1);
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    puts("PASS fiber entry, yield, resume, completion, slot reuse, catch restoration and invalid contexts");
    return 0;
}
