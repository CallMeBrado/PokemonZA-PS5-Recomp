/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Link with the upstream tiling library and --gc-sections. */
#include <cassert>
#include <random>
#include "nvn_guest_layout.cpp"

int main()
{
    std::mt19937 random(123);
    for (bool order : {false, true})
        for (unsigned height : {1, 2, 4, 8, 16, 32})
            for (unsigned bytes : {1, 2, 4, 8, 16})
                for (unsigned width : {7, 64, 192, 260}) {
                    tegra::TextureDesc d;
                    d.width = width;
                    d.height = width == 260 ? 77 : 96;
                    d.gob_switch2 = order;
                    d.gob_blocks_y = height;
                    d.bytes_per_block = bytes;
                    d.linear_stride_align = 1;
                    d.levels = 3;
                    if (bytes >= 8)
                        d.block_w = d.block_h = 4;
                    const auto layout = tegra::compute_layout(d);
                    assert(layout.valid);
                    for (const auto &lv : layout.levels) {
                        std::vector<uint8_t> src(lv.tiled_size + 1), expected(lv.linear_slice_size + 2, 0xab);
                        for (auto &v : src)
                            v = static_cast<uint8_t>(random());
                        auto actual = expected;
                        tegra::untile_level(d, lv, src.data() + 1, expected.data() + 1);
                        untile_layer(d, lv, src.data() + 1, actual.data() + 1);
                        assert(actual == expected);
                    }
                }
    puts("Z-A 720 texture mip comparisons passed");
}
