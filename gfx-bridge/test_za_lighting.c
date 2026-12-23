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

int main(void)
{
    test_visibility_masks();
    test_visibility();
    test_instance_base();
    test_particle_index_inputs();
    /* Minimal instruction stream for the pass. Deliberately shuffled IDs
     * verify that the patch resolves types and storage. */
    uint32_t words[] = {
        0x07230203, 0x10300, 0, 20, 0,
        0x40047, 15, 30, 0, /* location 0 */
        0x30016, 6, 32,    /* f32 */
        0x40015, 3, 32, 1, /* i32 */
        0x40017, 7, 6, 4,  /* vec4 */
        0x40020, 8, 3, 7,  /* output pointer to vec4 */
        0x40020, 9, 3, 6,  /* output pointer to float */
        0x4003b, 8, 15, 3, /* output */
        0x4002b, 3, 12, 3,
        0x4002b, 6, 14, 0x3f800000,
        0x100fd, 0x10038,
    };
    const size_t n = sizeof words / sizeof words[0];
    size_t count = 0;
    assert(!spirv_default_w(words, n - 2, 0, &count));
    uint32_t *out = spirv_default_w(words, n, 0, &count);
    assert(out && count == n + 8 && out[3] == 21);
    const uint32_t tail[] = {0x50041, 9, 20, 15, 12, 0x3003e, 20, 14, 0x100fd, 0x10038};
    assert(!memcmp(out + n - 2, tail, sizeof tail));
    assert(!spirv_default_w(out, count, 0, &count));
    free(out);
    /* Particle inputs can share the output location. Write W after
     * function-local declarations and before either exit path. */
    uint32_t particle[80];
    memcpy(particle, words, (n - 2) * 4);
    particle[8] = 4;
    const uint32_t body[] = {0x200f8, 17, 0x4003b, 8, 18, 7, 0x100fd, 0x200f8, 19, 0x100fd, 0x10038};
    memcpy(particle + n - 2, body, sizeof body);
    const size_t pn = n - 2 + sizeof body / sizeof *body;
    assert(!spirv_default_w(particle, pn, 0, &count));
    out = spirv_default_w(particle, pn, 4, &count);
    assert(out && count == pn + 8);
    assert(!memcmp(out + n - 2 + 6, tail, 8 * sizeof *tail));
    assert(!spirv_default_w(out, count, 4, &count));
    free(out);
    words[8] = 1; /* location 1 */
    assert(!spirv_default_w(words, n, 0, &count));
    words[5] = 0; /* zero-length instruction */
    assert(!spirv_default_w(words, n, 0, &count));
    puts("Z-A visibility, instance base screen W and particle opacity passed");
}
