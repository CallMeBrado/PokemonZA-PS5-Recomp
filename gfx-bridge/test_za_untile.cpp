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

    /* A mod's texture with one mip level more than its size has: NVN ignores it. */
    struct Shape { uint32_t width, height, asked, has; };
    for (const Shape s : {Shape{94, 20, 8, 7}, {358, 312, 10, 9}, {120, 78, 8, 7}, {384, 148, 10, 9}, {256, 64, 10, 9},
                          {68, 72, 8, 7}, {410, 74, 10, 9}, {220, 48, 9, 8}, {94, 20, 7, 7}, {94, 20, 1, 1}}) {
        NvnFrontTextureConfig config = {};
        config.target = 1;
        config.width = s.width;
        config.height = s.height;
        config.depth = 1;
        config.levels = s.asked;
        config.format = 0x44;
        config.flags = 4;
        for (uint32_t i = 0; i < 4; ++i)
            config.swizzle[i] = i + 2;
        assert(nvn_guest_texture_levels(&config) == s.has);
        uint64_t size = 0, alignment = 0;
        assert(nvn_guest_texture_layout(&config, &size, &alignment));
        if (s.width == 94 && s.asked == 8)
            assert(size == 0x1e00); /* what the player's log shows */
        const std::vector<uint8_t> tiled(size);
        struct Seen { uint32_t width, height, next; } seen = {s.width, s.height, 0};
        const auto upload = [](void *opaque, VkExtent2D extent, uint32_t mip, uint32_t, uint32_t, const uint8_t *,
                               size_t) -> VkResult {
            Seen &seen = *static_cast<Seen *>(opaque);
            assert(mip == seen.next++ && extent.width == std::max(1u, seen.width >> mip) &&
                   extent.height == std::max(1u, seen.height >> mip));
            return VK_SUCCESS;
        };
        assert(nvn_guest_untile_compressed(&config, tiled.data(), tiled.size(), upload, &seen) == VK_SUCCESS);
        assert(seen.next == s.has);
    }
    puts("Z-A textures with too many mip levels passed");
}
