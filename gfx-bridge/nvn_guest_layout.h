/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef POKOPIA_NVN_GUEST_LAYOUT_H
#define POKOPIA_NVN_GUEST_LAYOUT_H

#include "nvn_front.h"
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { NVN_GUEST_LINEAR_STRIDE_ALIGNMENT = 32 };

/* Computes guest NVN2 storage for non-sparse textures owned by NVN. Both
 * outputs are unchanged on failure. */
bool nvn_guest_texture_layout(const NvnFrontTextureConfig *config,
    uint64_t *storage_size, uint64_t *alignment);

/* The mip levels a texture of this size can have, at most the number it asks for. Some mods' textures ask for one
 * more than that. NVN ignores it, and so does the guest layout; a Vulkan image cannot be made with it. */
static inline uint32_t nvn_guest_texture_levels(const NvnFrontTextureConfig *config)
{
    uint32_t edge = config->width > config->height ? config->width : config->height, levels = 0;
    if (config->target == 2 && config->depth > edge) /* 3D */
        edge = config->depth;
    for (; edge; edge >>= 1)
        ++levels;
    return config->levels < levels ? config->levels : levels;
}

typedef VkResult (*NvnGuestCompressedMipUpload)(void *opaque, VkExtent2D extent,
    uint32_t mip, uint32_t first_layer, uint32_t layers, const uint8_t *linear, size_t bytes);

/* Visit tight block rows in mip order, with consecutive layers per callback.
 * The linear bytes are borrowed only for the duration of that callback. */
VkResult nvn_guest_untile_compressed(const NvnFrontTextureConfig *config, const void *tiled,
    size_t tiled_bytes, NvnGuestCompressedMipUpload upload, void *opaque);
/* R66: the same walk for any block-linear colour format (a block is one texel
 * for uncompressed formats). */
VkResult nvn_guest_untile(const NvnFrontTextureConfig *config, const void *tiled,
    size_t tiled_bytes, NvnGuestCompressedMipUpload upload, void *opaque);

/* Returns the native Vulkan encoding or VK_FORMAT_UNDEFINED when a direct
 * mapping is unavailable. Check device support, image usage and transfer
 * aspects separately. */
VkFormat nvn_guest_texture_vk_format(uint32_t format);
uint32_t nvn_guest_buffer_texel_bytes(uint32_t format);

#ifdef __cplusplus
}
#endif
#endif
