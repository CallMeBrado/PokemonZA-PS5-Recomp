/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Run both with and without -mavx2, with -ffunction-sections -fdata-sections
 * -Wl,--gc-sections to discard the Vulkan replay functions. */
#include <assert.h>
#include "live_texture_upload.c"

int main(void)
{
    uint8_t a[2064], b[2064];
    for (size_t i = 0; i < sizeof a; ++i)
        a[i] = (uint8_t)(i * 17);
    const size_t sizes[] = {1, 31, 64, 127, 128, 129, 255, 256, 2047, 2048};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
        size_t n = sizes[i];
        memcpy(b + 7, a + 1, n);
        b[7 + n] = ~a[1 + n];
        assert(linear_row_equal(a + 1, b + 7, n));
        for (size_t j = 0; j < n; ++j) {
            b[7 + j] ^= 1u << (j % 8);
            assert(!linear_row_equal(a + 1, b + 7, n));
            b[7 + j] = a[1 + j];
        }
    }
    for (size_t pitch = 129; pitch <= 144; ++pitch) {
        memset(b, 0x55, sizeof b);
        linear_commit_rows(b, a, pitch, 129, 2, 5);
        for (size_t i = 0; i < sizeof b; ++i) {
            const size_t row = i / pitch, column = i % pitch;
            const bool copied = row >= 2 && row < 5 && column < 129;
            assert(b[i] == (copied ? a[(row - 2) * 129 + column] : 0x55));
        }
    }
    puts("Z-A linear texture comparisons and partial shadow updates passed");
    return 0;
}
