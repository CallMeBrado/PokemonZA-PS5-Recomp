// SPDX-License-Identifier: GPL-3.0-or-later
/* Isolated instruction-rewrite test, no game binaries or Vulkan device.
 * From the repository root on a host with the Vulkan SDK:
 * clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Igfx-bridge -I. -Ihorizon \
 *     gfx-bridge/test_za_lighting.c -o /tmp/lighting && /tmp/lighting
 */
#include <assert.h>
#include "vk_program.c"

static void test_particle_index_inputs(void)
{
    const char *inputs = "cb1=s0b2 cb8=s0b9 cb9=s0b10 cb10=s0b11";
    uint32_t w[] = {
        0x07230203, 0x10300, 0, 32, 0,
        0x40047, 1, 11, 43,     /* InstanceIndex */
        0x50048, 2, 0, 11, 0,   /* Position */
        0x50036, 3, 4, 0, 5,
    };
    const size_t n = sizeof w / sizeof *w;
    assert(particle_index_independent(inputs, w, n));
    assert(particle_index_independent("cb8=s0b9 cb9=s0b10 cb10=s0b11", w, n));
    assert(!particle_index_independent("cb1=s0b2", w, n));
    assert(!particle_index_independent(inputs, w, n - 1));
    w[8] = 42; /* VertexIndex */
    assert(!particle_index_independent(inputs, w, n));
    w[8] = 43;
    w[13] = 4424; /* BaseVertex on a block member */
    assert(!particle_index_independent(inputs, w, n));
    w[9] = 0;
    assert(!particle_index_independent(inputs, w, n));
}

static void test_instance_base(void)
{
    uint32_t w[] = {
        0x07230203, 0x10300, 0, 32, 0,
        0x40047, 1, 11, 43, 0x40047, 2, 11, 4425,
        0x40047, 3, 34, 0, 0x40047, 3, 33, 1,
        0x4002b, 4, 5, 0, 0x4002b, 4, 6, 100, 0x4002b, 4, 7, 1,
        0x4003d, 4, 8, 1, 0x4003d, 4, 9, 2, 0x50082, 4, 10, 8, 9,
        0x70041, 11, 12, 3, 5, 6, 7, 0x4003d, 13, 14, 12,
        0x4007c, 4, 15, 14, 0x50080, 4, 16, 10, 15,
    };
    const size_t n = sizeof w / sizeof *w;
    uint32_t *out = spirv_instance_base(w, n);
    assert(out && out[n - 1] == 9 && !memcmp(w, out, sizeof w - 4));
    assert(!spirv_instance_base(out, n));
    free(out);
    assert(!spirv_instance_base(w, n - 1));
    w[28] = 99;
    assert(!spirv_instance_base(w, n));
    w[28] = 100;
    w[n - 2] = 8;
    assert(!spirv_instance_base(w, n));
}

static void test_visibility_masks(void)
{
    uint32_t w[] = {
        0x07230203, 0x10300, 0, 48, 0,
        0x50153, 1, 10, 2, 3, 0x50051, 4, 11, 10, 0,
        0x6000c, 4, 12, 5, 75, 11, /* FindUMsb selects the last active lane */
        0x500aa, 6, 13, 12, 7, 0x300f7, 30, 0,
        0x400fa, 13, 14, 30, 0x200f8, 14,
        0x50153, 1, 15, 2, 3, 0x50051, 4, 16, 15, 0,
        0x4007c, 8, 17, 16, 0x400cd, 8, 18, 17,
        0x200f9, 30, 0x200f8, 30,
        0x50153, 1, 31, 2, 3, 0x50051, 4, 32, 31, 0,
        0x4007c, 8, 33, 32, 0x400cd, 8, 34, 33,
    };
    const size_t n = sizeof w / sizeof *w;
    /* On a copy, and without any duplicated reservation in the module. */
    unsigned changed = 9;
    uint32_t *copy = spirv_warp_ballots(w, n, &changed);
    assert(copy && changed == 1 && copy[43] == 10 && w[43] == 15);
    assert(!spirv_warp_ballots(copy, n, &changed) && !changed);
    free(copy);
    assert(!spirv_warp_ballots(w, 4, &changed) && !changed);
    assert(visibility_ballots(w, n) == 1 && w[43] == 10 && w[n - 10] == 31);
    assert(!visibility_ballots(w, n));
    w[43] = 15;
    w[39] = 9; /* different predicate */
    assert(!visibility_ballots(w, n));
    w[39] = 3;
    w[19] = 74; /* not FindUMsb */
    assert(!visibility_ballots(w, n));
}

static void test_visibility(void)
{
    uint32_t w[] = {
        0x07230203, 0x10300, 0, 32, 0,
        0x4003d, 1, 10, 2, 0x4007c, 3, 11, 10,
        0x500c4, 3, 12, 11, 4, 0x500c2, 3, 13, 12, 5,
        0x60041, 6, 14, 7, 8, 13, 0x700ea, 3, 15, 14, 9, 8, 9,
        0x3003e, 16, 15,
        0x4003d, 1, 20, 2, 0x4007c, 3, 21, 20,
        0x500c4, 3, 22, 21, 4, 0x500c2, 3, 23, 22, 5,
        0x60041, 6, 24, 7, 8, 23, 0x700ea, 3, 25, 24, 9, 8, 9,
        0x4007c, 1, 26, 25,
    };
    const size_t n = sizeof w / sizeof *w;
    uint32_t *out = spirv_visibility(w, n, 1);
    const uint32_t patch[] = {0x40053, 3, 25, 15, 0x10000, 0x10000, 0x10000};
    assert(out && !memcmp(out, w, (n - 11) * sizeof *w));
    assert(!memcmp(out + n - 11, patch, sizeof patch));
    assert(!spirv_visibility(out, n, 1));
    free(out);
    assert(!spirv_visibility(w, n, 2));
    assert(!spirv_visibility(w, n - 1, 1));
    w[n - 5] = 8; /* different increment */
    assert(!spirv_visibility(w, n, 1));
    w[n - 5] = 9;
    w[n - 14] = 2; /* different storage buffer */
    assert(!spirv_visibility(w, n, 1));
    w[n - 14] = 7;
    w[5] = 0;
    assert(!spirv_visibility(w, n, 1));
}

static void test_varyings(void)
{
    /* Location 6 as storage `s`; IDs deliberately shuffled. */
#define VARYING_HEAD(s) \
        0x07230203, 0x10300, 0, 40, 0, \
        0x40047, 15, 30, 6, 0x40047, 25, 30, 1, 0x40047, 26, 11, 15, /* BuiltIn FragCoord is no varying */ \
        0x30016, 6, 32, 0x40015, 3, 32, 1, 0x40017, 7, 6, 4, \
        0x40020, 8, s, 7, 0x40020, 9, s, 6, \
        0x4003b, 8, 15, s, 0x4003b, 8, 25, s, 0x4003b, 8, 26, s, \
        0x4002b, 3, 10, 0, 0x4002b, 3, 12, 3
    /* A vertex shader that writes 6.w, and all of 1. */
    uint32_t vs[] = {VARYING_HEAD(3), 0x50036, 2, 30, 0, 31, 0x200f8, 32,
                     0x50041, 9, 33, 15, 12, 0x3003e, 33, 14, 0x3003e, 25, 16, 0x3003e, 26, 16, 0x100fd, 0x10038};
    const size_t vn = sizeof vs / sizeof *vs;
    const uint64_t w6 = UINT64_C(8) << 24, x6 = UINT64_C(1) << 24, x1 = UINT64_C(1) << 4;
    assert(spirv_varyings(vs, vn, VARYING_OUTPUT, 0, NULL) == (w6 | UINT64_C(15) << 4));
    assert(!spirv_varyings(vs, vn, VARYING_INPUT, 0, NULL));
    vs[vn - 12] = 34; /* a component known only at run time: any of them */
    assert(spirv_varyings(vs, vn, VARYING_OUTPUT, 0, NULL) == (UINT64_C(15) << 24 | UINT64_C(15) << 4));
    vs[5] = 0; /* unreadable: assume it writes everything */
    assert(spirv_varyings(vs, vn, VARYING_OUTPUT, 0, NULL) == VARYINGS_ALL);

    /* A pixel shader that reads 6.w, 6.x, 1.x and FragCoord.x. */
    uint32_t fs[] = {VARYING_HEAD(1), 0x50036, 2, 30, 0, 31, 0x200f8, 32,
                     0x50041, 9, 33, 15, 12, 0x4003d, 6, 34, 33, 0x50041, 9, 35, 15, 10, 0x4003d, 6, 36, 35,
                     0x50041, 9, 37, 25, 10, 0x4003d, 6, 38, 37, 0x50041, 9, 39, 26, 10, 0x4003d, 6, 20, 39,
                     0x100fd, 0x10038};
    const size_t fn = sizeof fs / sizeof *fs, body = fn - 45;
    size_t count = 0;
    assert(spirv_varyings(fs, fn, VARYING_INPUT, VARYINGS_ALL, NULL) == (w6 | x6 | x1));
    assert(!spirv_default_inputs(fs, fn, VARYINGS_ALL, &count));
    assert(!spirv_default_inputs(fs, fn, w6 | x6 | x1, &count));
    uint32_t *out = spirv_default_inputs(fs, fn, x1, &count);
    assert(out && count == fn + 8 && out[3] == 42);
    const uint32_t constants[] = {0x4002b, 6, 40, 0, 0x4002b, 6, 41, 0x3f800000};
    assert(!memcmp(out + 5, fs + 5, (body - 5) * sizeof *fs) && !memcmp(out + body, constants, sizeof constants));
    uint32_t want[sizeof fs / sizeof *fs];
    memcpy(want, fs, sizeof fs);
    want[body + 12] = want[body + 21] = 0x40053; /* OpCopyObject */
    want[body + 15] = 41; /* W is 1 */
    want[body + 24] = 40; /* X is 0 */
    assert(!memcmp(out + body + 8, want + body, (fn - body) * sizeof *fs));
    assert(!spirv_default_inputs(out, count, x1, &count));
    free(out);
    assert(!spirv_default_inputs(fs, body, x1, &count)); /* no function */
#undef VARYING_HEAD
}

int main(void)
{
    test_visibility_masks();
    test_visibility();
    test_instance_base();
    test_particle_index_inputs();
    test_varyings();
    puts("Z-A visibility, instance base and missing varyings passed");
}
