/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Threads fight over one guest mutex and pass a baton through a guest condition variable, with the guest SDK's own
 * lock and unlock steps, for every combination of spinning before a sleep.
 * cc -O2 -Ihorizon horizon/test_key_contention.c horizon/key_sync.c -lpthread (also with -fsanitize=thread) */
#include "key_sync.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

extern unsigned hzn_key_sync_spin_ns[2];
enum { THREADS = 6, ROUNDS = 20000 };
static HznKeySync *sync_;
static uint32_t words[2]; /* mutex, key */
static uint64_t counter;
static unsigned turn;

static uint32_t *word(void *opaque, uint64_t address)
{
    (void)opaque;
    return address == 0x1000 ? &words[0] : address == 0x1004 ? &words[1] : NULL;
}
static uint64_t thread_id(void *opaque, uint32_t handle)
{
    (void)opaque;
    return handle & 0xffff;
}

static void svc(uint32_t number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint32_t self)
{
    uint64_t x[32] = {a, b, c, d};
    assert(hzn_key_sync_svc(sync_, number, x, self & 0xffff, 44));
    assert(!x[0]);
}

static void enter(uint32_t self)
{
    for (;;) {
        uint32_t value = 0;
        if (__atomic_compare_exchange_n(&words[0], &value, self, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;
        if ((value & ~HZN_KEY_SYNC_WAIT_MASK) == self)
            return; /* handed over */
        if (!(value & HZN_KEY_SYNC_WAIT_MASK) &&
            !__atomic_compare_exchange_n(&words[0], &value, value | HZN_KEY_SYNC_WAIT_MASK, false, __ATOMIC_ACQUIRE,
                                         __ATOMIC_RELAXED))
            continue;
        svc(0x1a, value & ~HZN_KEY_SYNC_WAIT_MASK, 0x1000, self, 0, self);
        if ((__atomic_load_n(&words[0], __ATOMIC_ACQUIRE) & ~HZN_KEY_SYNC_WAIT_MASK) == self)
            return;
    }
}

static void leave(uint32_t self)
{
    uint32_t value = self;
    if (!__atomic_compare_exchange_n(&words[0], &value, 0, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        assert(value == (self | HZN_KEY_SYNC_WAIT_MASK));
        svc(0x1b, 0x1000, 0, 0, 0, self);
    }
}

static void *fight(void *opaque)
{
    const uint32_t self = 0x20001 + (uint32_t)(uintptr_t)opaque;
    for (unsigned i = 0; i < ROUNDS; ++i) {
        enter(self);
        ++counter;
        leave(self);
    }
    return NULL;
}

static void *baton(void *opaque)
{
    const unsigned me = (unsigned)(uintptr_t)opaque;
    const uint32_t self = 0x20001 + me;
    for (unsigned i = 0; i < ROUNDS / 20; ++i) {
        enter(self);
        while (turn % THREADS != me)
            svc(0x1c, 0x1000, 0x1004, self, UINT64_MAX, self);
        ++turn;
        svc(0x1d, 0x1004, UINT64_MAX, 0, 0, self);
        leave(self);
    }
    return NULL;
}

int main(void)
{
    static const unsigned spins[][2] = {{0, 0}, {10000, 5000}, {10000, 0}, {0, 5000}, {200, 200}};
    for (unsigned s = 0; s < sizeof spins / sizeof spins[0]; ++s) {
        hzn_key_sync_spin_ns[0] = spins[s][0];
        hzn_key_sync_spin_ns[1] = spins[s][1];
        const HznKeySyncConfig config = {.word = word, .thread_id = thread_id};
        sync_ = hzn_key_sync_create(&config);
        assert(sync_);
        counter = 0;
        turn = 0;
        void *(*const parts[])(void *) = {fight, baton};
        for (unsigned part = 0; part < 2; ++part) {
            pthread_t threads[THREADS];
            for (uintptr_t i = 0; i < THREADS; ++i)
                assert(!pthread_create(&threads[i], NULL, parts[part], (void *)i));
            for (unsigned i = 0; i < THREADS; ++i)
                pthread_join(threads[i], NULL);
        }
        assert(counter == (uint64_t)THREADS * ROUNDS && turn == THREADS * (ROUNDS / 20) && !words[0]);
        hzn_key_sync_destroy(sync_);
        printf("spin %u/%u ns: ok\n", spins[s][0], spins[s][1]);
    }
    return 0;
}
