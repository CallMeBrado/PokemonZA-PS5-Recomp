/* SPDX-License-Identifier: GPL-3.0-or-later
 * Included in front of every unit of recompiled game code (game_units.py). Does three things to the code that
 * follows, all without changing what it computes (test_neon_packed.cpp).
 *
 * Flags. The recompiler keeps N, Z, C and V in the Ctx: four stores for every compare. No function of the game reads flags
 * that its caller or callee has set (game_units.py checks that), so they live in a local variable of each function instead.
 * Comparisons are also kept as such: the compiler cannot see "a < b" in the usual formula with the sign bits.
 *
 * Exclusive monitor. A load-exclusive and its store are always in the same function, so what it remembers is a local variable,
 * too (game_scratch.py names it in the unit's code, along with the scratch registers).
 *
 * Fences. The recompiler makes a full fence of every DMB. x86 needs no instruction for the load and store variants, nor for a
 * full one that follows a successful store-exclusive (a locked instruction). The unit's nxu_full_fences lists the lines of
 * the others. */
#ifndef POKOPIA_GAME_UNIT_H
#define POKOPIA_GAME_UNIT_H
#include <nxrecomp/cxx.h>

#define NXU_FN __attribute__((always_inline)) static inline
namespace nxu {

struct Flags {
    bool N, Z, C, V;
    bool L;            /* N != V: signed less than */
};

template <typename U, typename S>
NXU_FN U adds(Flags &f, U a, U b, uint32_t carry) {
    S sum;
    if (carry == 1) {                                  /* a + ~y + 1 is a - y: how the recompiler writes a compare */
        const U y = (U)~b;
        const U r = (U)(a - y);
        f.V = __builtin_sub_overflow((S)a, (S)y, &sum);
        f.N = (S)r < 0;
        f.Z = a == y;
        f.C = a >= y;
        f.L = (S)a < (S)y;
        return r;
    }
    const U r = (U)(a + b + carry);
    f.V = (((a ^ r) & (b ^ r)) >> (sizeof(U) * 8 - 1)) != 0;
    f.N = (S)r < 0;
    f.Z = r == 0;
    f.C = r < a || (carry && r == a);
    f.L = f.N != f.V;
    return r;
}
template <typename U, typename S>
NXU_FN U logic(Flags &f, U r) {
    f.N = f.L = (S)r < 0;
    f.Z = r == 0;
    f.C = f.V = false;
    return r;
}
NXU_FN void set(Flags &f, int nzcv) {
    f.N = (nzcv >> 3) & 1;
    f.Z = (nzcv >> 2) & 1;
    f.C = (nzcv >> 1) & 1;
    f.V = nzcv & 1;
    f.L = f.N != f.V;
}
NXU_FN uint64_t get(const Flags &f) {
    return (uint64_t)f.N << 31 | (uint64_t)f.Z << 30 | (uint64_t)f.C << 29 | (uint64_t)f.V << 28;
}
NXU_FN void compare(Flags &f, double a, double b) {
    f.N = a < b;
    f.Z = a == b;
    f.C = !(a < b);
    f.V = __builtin_isunordered(a, b);
    f.L = !(a >= b);
}
template <int CC>
NXU_FN bool cond(const Flags &f) {
    constexpr int kind = CC >> 1;
    if constexpr (kind == 7) return true;
    else {
        const bool r = kind == 0 ? f.Z : kind == 1 ? f.C : kind == 2 ? f.N : kind == 3 ? f.V : kind == 4 ? f.C && !f.Z : kind == 5 ? !f.L : !f.L && !f.Z;
        return (CC & 1) ? !r : r;
    }
}

/* c->ex_addr, ex_val and ex_val_hi, and the functions of ctx.h that use them */
struct Monitor {
    uint64_t addr, val, val_hi;
};
template <typename T>
NXU_FN uint32_t stx(Ctx *c, Monitor &m, uint64_t a, T v) {
    constexpr int bits = sizeof(T) * 8;
    if (m.addr != a) { stx_diag(c, a, 0, 0, v, -bits); return 1; }
    m.addr = ~0ull;
    T expected = (T)m.val;
    if (__atomic_compare_exchange_n((T *)(uintptr_t)a, &expected, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { c->ex_fail = 0; return 0; }
    stx_diag(c, a, m.val, expected, v, bits);
    return 1;
}
NXU_FN uint32_t stx8(Ctx *c, Monitor &m, uint64_t a, uint8_t v) { return stx<uint8_t>(c, m, a, v); }
NXU_FN uint32_t stx16(Ctx *c, Monitor &m, uint64_t a, uint16_t v) { return stx<uint16_t>(c, m, a, v); }
NXU_FN uint32_t stx32(Ctx *c, Monitor &m, uint64_t a, uint32_t v) { return stx<uint32_t>(c, m, a, v); }
NXU_FN uint32_t stx64(Ctx *c, Monitor &m, uint64_t a, uint64_t v) { return stx<uint64_t>(c, m, a, v); }
NXU_FN uint32_t stxp32(Ctx *c, Monitor &m, uint64_t a, uint32_t lo, uint32_t hi) { return stx64(c, m, a, (uint64_t)lo | (uint64_t)hi << 32); }
NXU_FN uint32_t stxp64(Ctx *c, Monitor &m, uint64_t a, uint64_t lo, uint64_t hi) {
    if (m.addr != a) { stx_diag(c, a, 0, 0, lo, -128); return 1; }
    m.addr = ~0ull;
    unsigned __int128 expected = (unsigned __int128)m.val_hi << 64 | m.val, v = (unsigned __int128)hi << 64 | lo;
    return __atomic_compare_exchange_n((unsigned __int128 *)(uintptr_t)a, &expected, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
}
NXU_FN void ldxp128(Monitor &m, uint64_t a, uint64_t *lo, uint64_t *hi) {
    unsigned __int128 v = __atomic_load_n((unsigned __int128 *)(uintptr_t)a, __ATOMIC_ACQUIRE);
    m.addr = a;
    *lo = m.val = (uint64_t)v;
    *hi = m.val_hi = (uint64_t)(v >> 64);
}

template <bool FULL>
NXU_FN void fence() {
    if constexpr (FULL) __atomic_thread_fence(__ATOMIC_SEQ_CST);
    else __atomic_thread_fence(__ATOMIC_ACQ_REL);      /* the compiler still keeps the order */
}
template <int COUNT>
constexpr bool listed(const int (&lines)[COUNT], int line) {
    for (int i = 0; i < COUNT; ++i)
        if (lines[i] == line) return true;
    return false;
}

}  // namespace nxu

/* Every function begins with "c->fn = <its address>;". */
#define fn fn = 0; nxu::Flags nxu_flags{}; c->fn
#define adds32(c, a, b, carry) nxu::adds<uint32_t, int32_t>(nxu_flags, a, b, carry)
#define adds64(c, a, b, carry) nxu::adds<uint64_t, int64_t>(nxu_flags, a, b, carry)
#define logic32(c, r) nxu::logic<uint32_t, int32_t>(nxu_flags, r)
#define logic64(c, r) nxu::logic<uint64_t, int64_t>(nxu_flags, r)
#define set_nzcv(c, nzcv) nxu::set(nxu_flags, nzcv)
#define get_nzcv(c) nxu::get(nxu_flags)
#define fcmp(c, a, b) nxu::compare(nxu_flags, a, b)
#define cond(c, cc) nxu::cond<cc>(nxu_flags)
#define C flag_value(nxu_flags.C)                      /* c->C, the carry of ADC and SBC */
#define __atomic_thread_fence(order) nxu::fence<nxu::listed(nxu_full_fences, __LINE__)>()
#endif
