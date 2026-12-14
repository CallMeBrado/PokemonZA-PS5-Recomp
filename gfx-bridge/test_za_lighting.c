// SPDX-License-Identifier: GPL-3.0-or-later
/* Isolated instruction-rewrite test, no game binaries or Vulkan device.
 * From the repository root on a host with the Vulkan SDK:
 * clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Igfx-bridge -I. -Ihorizon \
 *     gfx-bridge/test_za_lighting.c -o /tmp/lighting && /tmp/lighting
 */
#include <assert.h>
#include "vk_program.c"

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

int main(void)
{
    test_instance_base();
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
    assert(!spirv_screen_w(words, n - 2, &count));
    uint32_t *out = spirv_screen_w(words, n, &count);
    assert(out && count == n + 8 && out[3] == 21);
    const uint32_t tail[] = {0x50041, 9, 20, 15, 12, 0x3003e, 20, 14, 0x100fd, 0x10038};
    assert(!memcmp(out + n - 2, tail, sizeof tail));
    assert(!spirv_screen_w(out, count, &count));
    free(out);
    words[8] = 1; /* location 1 */
    assert(!spirv_screen_w(words, n, &count));
    words[5] = 0; /* zero-length instruction */
    assert(!spirv_screen_w(words, n, &count));
    puts("Z-A homogeneous screen coordinate passed");
}
