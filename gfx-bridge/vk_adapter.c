/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "vk_adapter.h"
#include "vk_flush.h"
#include "nvn_guest_layout.h"
#include "vk_ledger.h"
#ifndef _WIN32
#include "telemetry.h"
#endif
#if defined(__PROSPERO__)
#include "orbis_memory.h"
#endif

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static const VkExtent2D graphics_extent = {1920, 1080};

bool pokopia_vk_output(const PokopiaVkAdapter *adapter, VkExtent2D *extent)
{
#ifdef _WIN32
    if (!adapter->output.image || !adapter->output.memory)
        return false;
    *extent = graphics_extent;
#else
    if (!adapter->present.swapchain)
        return false;
    *extent = adapter->present.extent;
#endif
    return true;
}

/* Keep optimal images in their own blocks so buffers and linear resources
 * never share a Vulkan bufferImageGranularity page with these images. */
enum {
    IMAGE_BLOCK_BYTES = 1024 * 1024,
    IMAGE_BLOCK_MAX_SPAN = 256 * 1024,
};

typedef struct PokopiaVkImageBlock PokopiaVkImageBlock;
typedef struct PokopiaVkImageSpan {
    struct PokopiaVkImageSpan *next;
    PokopiaVkImageBlock *block;
    VkDeviceSize offset, bytes;
} PokopiaVkImageSpan;

struct PokopiaVkImageBlock {
    PokopiaVkImageBlock *next;
    PokopiaVkImageSpan *spans;
    VkDeviceMemory memory;
    uint32_t memory_type;
    uint32_t idle_spans;    /* release_lazy_textures: spans it may close, and when the newest was sampled */
    uint64_t idle_epoch;
};

static bool place_image_span(PokopiaVkImageBlock *block, VkDeviceSize alignment, PokopiaVkImageSpan *span)
{
    VkDeviceSize cursor = 0;
    PokopiaVkImageSpan **link = &block->spans;
    while (true) {
        const VkDeviceSize end = *link ? (*link)->offset : IMAGE_BLOCK_BYTES;
        const VkDeviceSize offset = (cursor + alignment - 1) & ~(alignment - 1);
        if (offset <= end && span->bytes <= end - offset) {
            span->block = block;
            span->offset = offset;
            span->next = *link;
            *link = span;
            return true;
        }
        if (!*link)
            return false;
        cursor = (*link)->offset + (*link)->bytes;
        link = &(*link)->next;
    }
}

static VkResult allocate_image_span(PokopiaVkAdapter *adapter, PFN_vkAllocateMemory allocate,
                                    const VkMemoryRequirements *requirements, uint32_t memory_type,
                                    PokopiaVkImageSpan **output)
{
    PokopiaVkImageSpan *span = calloc(1, sizeof *span);
    if (!span)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    span->bytes = requirements->size;
    for (PokopiaVkImageBlock *block = adapter->image_blocks; block; block = block->next) {
        if (block->memory_type == memory_type && place_image_span(block, requirements->alignment, span)) {
            *output = span;
            return VK_SUCCESS;
        }
    }

    PokopiaVkImageBlock *block = calloc(1, sizeof *block);
    if (!block) {
        free(span);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkMemoryAllocateInfo request = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = IMAGE_BLOCK_BYTES, .memoryTypeIndex = memory_type,
    };
    VkResult result = pokopia_vk_ledger_allocate(allocate, adapter->device, &request, &block->memory,
                                                  VK_LEDGER_NV_TEXTURE);
    if (result != VK_SUCCESS) {
        free(block);
        free(span);
        return result;
    }
    block->memory_type = memory_type;
    block->next = adapter->image_blocks;
    adapter->image_blocks = block;
    span->block = block;
    block->spans = span;
    *output = span;
    return VK_SUCCESS;
}

static void release_image_span(PokopiaVkAdapter *adapter, PFN_vkFreeMemory release, PokopiaVkImageSpan *span)
{
    PokopiaVkImageBlock *block = span->block;
    PokopiaVkImageSpan **link = &block->spans;
    while (*link != span)
        link = &(*link)->next;
    *link = span->next;
    free(span);
    if (block->spans)
        return;

    PokopiaVkImageBlock **block_link = &adapter->image_blocks;
    while (*block_link != block)
        block_link = &(*block_link)->next;
    *block_link = block->next;
    pokopia_vk_ledger_free(release, adapter->device, block->memory);
    free(block);
}

static void close_image(PokopiaVkAdapter *adapter, PokopiaVkImage *image)
{
    pokopia_vk_flush_pending(POKOPIA_FLUSH_CLOSE_IMAGE);
    VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    if (image->image) {
        PFN_vkDestroyImage destroy = (PFN_vkDestroyImage)proc(device, "vkDestroyImage");
        destroy(device, image->image, NULL);
    }
    if (image->memory) {
        PFN_vkFreeMemory release = (PFN_vkFreeMemory)proc(device, "vkFreeMemory");
        if (image->span)
            release_image_span(adapter, release, image->span);
        else
            pokopia_vk_ledger_free(release, device, image->memory);
    }
    *image = (PokopiaVkImage){0};
}

static VkResult open_image_once(PokopiaVkAdapter *adapter, const VkImageCreateInfo *info, PokopiaVkImage *output,
                                PokopiaVkLedgerClass category)
{
    VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    PFN_vkCreateImage create = (PFN_vkCreateImage)proc(device, "vkCreateImage");
    PFN_vkGetImageMemoryRequirements requirements =
        (PFN_vkGetImageMemoryRequirements)proc(device, "vkGetImageMemoryRequirements");
    PFN_vkGetImageMemoryRequirements2 requirements2 =
        (PFN_vkGetImageMemoryRequirements2)proc(device, "vkGetImageMemoryRequirements2");
    PFN_vkAllocateMemory allocate = (PFN_vkAllocateMemory)proc(device, "vkAllocateMemory");
    PFN_vkBindImageMemory bind = (PFN_vkBindImageMemory)proc(device, "vkBindImageMemory");
    if (!create || !requirements || !allocate || !bind ||
        !proc(device, "vkDestroyImage") || !proc(device, "vkFreeMemory"))
        return VK_ERROR_INITIALIZATION_FAILED;
    PokopiaVkImage image = {0};
    VkResult result = create(device, info, NULL, &image.image);
    if (result != VK_SUCCESS)
        return result;

    VkMemoryDedicatedRequirements dedicated_requirements = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
    };
    VkMemoryRequirements2 image_requirements = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated_requirements,
    };
    const bool allow_pool = requirements2 && category == VK_LEDGER_NV_TEXTURE &&
        info->tiling == VK_IMAGE_TILING_OPTIMAL;
    if (allow_pool) {
        const VkImageMemoryRequirementsInfo2 query = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = image.image,
        };
        requirements2(device, &query, &image_requirements);
    } else {
        requirements(device, image.image, &image_requirements.memoryRequirements);
    }
    const VkMemoryRequirements memory = image_requirements.memoryRequirements;
    const bool pooled = allow_pool && !dedicated_requirements.requiresDedicatedAllocation &&
        !dedicated_requirements.prefersDedicatedAllocation && memory.size &&
        memory.size <= IMAGE_BLOCK_MAX_SPAN && memory.alignment && memory.alignment <= IMAGE_BLOCK_BYTES;
    const VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image.image,
    };
    const char *failure = "memory type";
    uint32_t type = UINT32_MAX;
    result = VK_ERROR_FEATURE_NOT_PRESENT;
    for (uint32_t i = 0; i < adapter->memory.memoryTypeCount; ++i) {
        if (!(memory.memoryTypeBits & (UINT32_C(1) << i)) ||
            !(adapter->memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            continue;
        failure = "allocate";
        type = i;
        VkDeviceSize offset = 0;
        if (pooled) {
            result = allocate_image_span(adapter, allocate, &memory, i, &image.span);
            if (result == VK_SUCCESS) {
                image.memory = image.span->block->memory;
                offset = image.span->offset;
            } else if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
                break;
            }
        }
        if (!image.span) {
            const VkMemoryAllocateInfo request = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &dedicated,
                .allocationSize = memory.size, .memoryTypeIndex = i,
            };
            VkDeviceMemory allocated = VK_NULL_HANDLE;
            result = pokopia_vk_ledger_allocate(allocate, device, &request, &allocated, category);
            if (result == VK_SUCCESS)
                image.memory = allocated;
        }
        if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            continue;
        if (result == VK_SUCCESS) {
            failure = "bind";
            result = bind(device, image.image, image.memory, offset);
        }
        if (result == VK_SUCCESS) {
            image.bytes = memory.size;
            *output = image;
            return VK_SUCCESS;
        }
        break;
    }
    if (adapter->log) {
        fprintf(adapter->log, "Vulkan image backing %s result=%d %ux%ux%u format=%u bytes=%" PRIu64
                " alignment=%" PRIu64 " type-mask=%#" PRIx32 " last-type=%" PRIu32 "\n",
                failure, result, info->extent.width, info->extent.height, info->extent.depth,
                (unsigned)info->format, (uint64_t)memory.size, (uint64_t)memory.alignment,
                memory.memoryTypeBits, type);
        fflush(adapter->log);
    }
    close_image(adapter, &image);
    return result;
}

static uint64_t release_lazy_textures(PokopiaVkAdapter *adapter, VkDeviceSize wanted, uint64_t before, bool early);
static bool bc_format(VkFormat format);

/* 1.3.13: a player's game ran out of graphics memory after three hours (a 1080p target on an area load; the game
 * then used the missing texture and crashed). Every Vulkan memory type on the PS5 draws on the same ~3.6 GiB of
 * direct memory, so another type cannot help: release the backing of BC textures no current work uses (they are
 * filled again from their guest bytes on their next sample) and try once more. */
static VkResult open_image(PokopiaVkAdapter *adapter, const VkImageCreateInfo *info, PokopiaVkImage *output,
                           PokopiaVkLedgerClass category)
{
    VkResult result = open_image_once(adapter, info, output, category);
    for (unsigned attempt = 0; result == VK_ERROR_OUT_OF_DEVICE_MEMORY && attempt < 3; ++attempt) {
        if (!release_lazy_textures(adapter, (VkDeviceSize)256 << 20, pokopia_replay_job_epoch, false))
            break;
        result = open_image_once(adapter, info, output, category);
        if (adapter->log) {
            fprintf(adapter->log, "Vulkan image %ux%u retried after releasing texture copies: result=%d\n",
                    info->extent.width, info->extent.height, (int)result);
            fflush(adapter->log);
        }
    }
#if defined(__PROSPERO__)
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && pokopia_orbis_reserve_spend())
        result = open_image_once(adapter, info, output, category);
#endif
    return result;
}

#ifdef _WIN32
static VkResult create_output_image(PokopiaVkAdapter *adapter)
{
    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {graphics_extent.width, graphics_extent.height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    };
    return open_image(adapter, &info, &adapter->output, VK_LEDGER_HOST_DISPLAY);
}
#endif

static VkFormat storage_format(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    default: return format;
    }
}

static VkImageAspectFlags depth_aspects(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        return 0;
    }
}

static VkResult check_image_support(PokopiaVkAdapter *adapter, const VkPhysicalDeviceImageFormatInfo2 *query,
                                    const VkImageCreateInfo *image)
{
    VkImageFormatProperties2 supported = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
    VkResult result = adapter->image_format_properties(adapter->physical, query, &supported);
    if (result != VK_SUCCESS)
        return result;
    const VkImageFormatProperties *limits = &supported.imageFormatProperties;
    if (image->extent.width > limits->maxExtent.width || image->extent.height > limits->maxExtent.height ||
        image->extent.depth > limits->maxExtent.depth || image->mipLevels > limits->maxMipLevels ||
        image->arrayLayers > limits->maxArrayLayers || !(limits->sampleCounts & image->samples))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    return VK_SUCCESS;
}

/* 1.3.13: BC textures holding backing they could give up; opens and closes are serialized by the caller (see
 * vk_adapter.h), and so is this list. */
static PokopiaVkTexture *lazy_head;
static uint64_t lazy_count, lazy_bytes, lazy_released, lazy_released_bytes, lazy_events;
static uint64_t lazy_early, lazy_early_bytes;

static void lazy_unlink(PokopiaVkTexture *texture)
{
    if (!texture->lazy_listed)
        return;
    if (texture->lazy_prev)
        texture->lazy_prev->lazy_next = texture->lazy_next;
    else
        lazy_head = texture->lazy_next;
    if (texture->lazy_next)
        texture->lazy_next->lazy_prev = texture->lazy_prev;
    texture->lazy_prev = texture->lazy_next = NULL;
    texture->lazy_listed = false;
    --lazy_count;
    lazy_bytes -= texture->backing.bytes;
}

void pokopia_vk_texture_lazy_backed(PokopiaVkTexture *texture)
{
    if (!texture || texture->lazy_listed || !texture->backing.image || !bc_format(texture->format))
        return;
    texture->lazy_prev = NULL;
    texture->lazy_next = lazy_head;
    if (lazy_head)
        lazy_head->lazy_prev = texture;
    lazy_head = texture;
    texture->lazy_listed = true;
    ++lazy_count;
    lazy_bytes += texture->backing.bytes;
}

void pokopia_vk_texture_memory_brief(FILE *log)
{
    if (!log)
        return;
    fprintf(log, "Lazy textures MiB=%.0f n=%" PRIu64 " | released when memory ran out: events=%" PRIu64
            " textures=%" PRIu64 " MiB=%.0f | released early: textures=%" PRIu64 " MiB=%.0f", lazy_bytes / 1048576.0,
            lazy_count, lazy_events, lazy_released, lazy_released_bytes / 1048576.0, lazy_early,
            lazy_early_bytes / 1048576.0);
#if defined(__PROSPERO__)
    pokopia_orbis_heap_brief(log);
#endif
    fputc('\n', log);
}

typedef struct {
    PokopiaVkTexture *texture;
    const PokopiaVkImageBlock *block;
    uint64_t epoch;
    bool whole;     /* closing it (with the others of its block) returns memory to the system */
} LazyVictim;

static int compare_victims(const void *a, const void *b)
{
    const LazyVictim *x = a, *y = b;
    if (x->whole != y->whole)
        return x->whole ? -1 : 1;
    if (x->epoch != y->epoch)
        return x->epoch < y->epoch ? -1 : 1;
    return (uintptr_t)x->block < (uintptr_t)y->block ? -1 : (uintptr_t)x->block > (uintptr_t)y->block;
}

/* Least recently sampled first, only ones last sampled before the replay job `before` (never one the current job used)
 * and never one the GPU wrote. A pooled span frees device memory only once its block is empty, so textures that empty
 * whole blocks go first; an early release takes only those. Returns how many bytes of image backing it gave up. */
static uint64_t release_lazy_textures(PokopiaVkAdapter *adapter, VkDeviceSize wanted, uint64_t before, bool early)
{
    if (!lazy_count)
        return 0;
    LazyVictim *victims = malloc(lazy_count * sizeof *victims);
    if (!victims)
        return 0;
    if (before > pokopia_replay_job_epoch)
        before = pokopia_replay_job_epoch;
    for (PokopiaVkImageBlock *block = adapter->image_blocks; block; block = block->next)
        block->idle_spans = 0, block->idle_epoch = 0;
    size_t count = 0;
    for (PokopiaVkTexture *texture = lazy_head; texture && count < lazy_count; texture = texture->lazy_next) {
        if (texture->host_written || texture->used_epoch >= before)
            continue;
        PokopiaVkImageBlock *block = texture->backing.span ? texture->backing.span->block : NULL;
        if (block) {
            ++block->idle_spans;
            if (block->idle_epoch < texture->used_epoch)
                block->idle_epoch = texture->used_epoch;
        }
        victims[count++] = (LazyVictim){texture, block, texture->used_epoch, true};
    }
    for (size_t i = 0; i < count; ++i) {
        const PokopiaVkImageBlock *block = victims[i].block;
        if (!block)
            continue;
        uint32_t spans = 0;
        for (const PokopiaVkImageSpan *span = block->spans; span; span = span->next)
            ++spans;
        victims[i].whole = spans == block->idle_spans;
        if (victims[i].whole)
            victims[i].epoch = block->idle_epoch;
    }
    qsort(victims, count, sizeof *victims, compare_victims);
    uint64_t released = 0;
    size_t closed = 0;
    for (; closed < count; ++closed) {
        if (early && !victims[closed].whole)
            break;
        /* finish a block that was begun */
        if (released >= wanted && !(closed && victims[closed].whole && victims[closed].block &&
                                    victims[closed].block == victims[closed - 1].block))
            break;
        PokopiaVkTexture *texture = victims[closed].texture;
        const PokopiaVkTexture kept = *texture;
        released += texture->backing.bytes;
        pokopia_vk_texture_close(adapter, texture); /* unlinks it */
        /* back to the state open_texture gives a lazily backed BC texture */
        *texture = (PokopiaVkTexture){
            .format = kept.format, .sample_alias_format = kept.sample_alias_format, .aspects = kept.aspects,
            .extent = kept.extent, .array_layers = kept.array_layers, .stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            .deferred = true,
        };
    }
    free(victims);
    if (early) {
        lazy_early += closed;
        lazy_early_bytes += released;
        return released;
    }
    ++lazy_events;
    lazy_released += closed;
    lazy_released_bytes += released;
    if (adapter->log) {
        fprintf(adapter->log, "Graphics memory full: released %zu of %zu idle texture copies (%.0f MiB); ", closed,
                count, released / 1048576.0);
        pokopia_vk_texture_memory_brief(adapter->log);
        pokopia_vk_ledger_brief(adapter->log);
        fflush(adapter->log);
    }
    return released;
}

#if defined(__PROSPERO__)
/* Once a second, on the thread that samples textures. The space new textures need is made out of idle ones while the
 * largest free block is still big: near zero, freed 1 MiB blocks lie scattered and the C heap cannot grow into them. */
void pokopia_vk_memory_tick(PokopiaVkAdapter *adapter)
{
    enum { MARKS = 64, LONG_IDLE_S = 60, SHORT_IDLE_S = 15 };
    static uint64_t marks[MARKS], seconds, last_ns;
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    const uint64_t now = (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_nsec;
    if (last_ns && now - last_ns < 1000000000)
        return;
    last_ns = now;
    marks[seconds++ % MARKS] = pokopia_replay_job_epoch;
    const size_t available = pokopia_orbis_largest_free() >> 20;
    const unsigned held = pokopia_orbis_reserve_fill();
    const bool low = available < 96 || held < 4;
    if (!low && available >= 256)
        return;
    const unsigned idle = low ? SHORT_IDLE_S : LONG_IDLE_S;
    if (seconds > idle && release_lazy_textures(adapter, (VkDeviceSize)(low ? 64 : 32) << 20,
                                                marks[(seconds - 1 - idle) % MARKS], true))
        (void)pokopia_orbis_reserve_fill();
}
#endif

void pokopia_vk_texture_close(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture)
{
    lazy_unlink(texture);
    pokopia_vk_flush_pending(POKOPIA_FLUSH_TEXTURE_CLOSE);
    if (texture->feedback_copy) {
        pokopia_vk_texture_close(adapter, texture->feedback_copy);
        free(texture->feedback_copy);
        texture->feedback_copy = NULL;
    }
    free(texture->guest_shadow);
    texture->guest_shadow = NULL;
    if (texture->texel.device)
        pokopia_vk_texel_close(&texture->texel);
    bool swizzled = false;
    for (size_t i = 0; i < sizeof texture->swizzle_views / sizeof texture->swizzle_views[0]; ++i)
        swizzled |= texture->swizzle_views[i].view != VK_NULL_HANDLE;
    if (texture->view || texture->sample_view || texture->sample_alias_view || texture->storage_view || swizzled) {
        PFN_vkDestroyImageView destroy = (PFN_vkDestroyImageView)
            adapter->get_device_proc(adapter->device, "vkDestroyImageView");
        for (size_t i = 0; i < sizeof texture->swizzle_views / sizeof texture->swizzle_views[0]; ++i)
            if (texture->swizzle_views[i].view)
                destroy(adapter->device, texture->swizzle_views[i].view, NULL);
        if (texture->float_storage_view)
            destroy(adapter->device, texture->float_storage_view, NULL);
        if (texture->storage_view)
            destroy(adapter->device, texture->storage_view, NULL);
        if (texture->sample_view)
            destroy(adapter->device, texture->sample_view, NULL);
        if (texture->sample_alias_view)
            destroy(adapter->device, texture->sample_alias_view, NULL);
        if (texture->view)
            destroy(adapter->device, texture->view, NULL);
    }
    if (pokopia_vk_image_forget_hook && texture->backing.image)
        pokopia_vk_image_forget_hook(texture->backing.image);
    if (pokopia_vk_texture_forget_hook)
        pokopia_vk_texture_forget_hook(texture);
    close_image(adapter, &texture->backing);
    *texture = (PokopiaVkTexture){0};
}

static VkResult open_view(PFN_vkCreateImageView create_view, VkDevice device, VkImage image,
                         VkImageViewType type, VkFormat format, VkImageSubresourceRange subresources,
                         VkImageUsageFlags usage, VkImageView *output)
{
    const VkImageViewUsageCreateInfo view_usage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = usage,
    };
    const VkImageViewCreateInfo view = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &view_usage,
        .image = image, .viewType = type, .format = format,
        .subresourceRange = subresources,
    };
    VkImageView created = VK_NULL_HANDLE;
    VkResult result = create_view(device, &view, NULL, &created);
    if (result == VK_SUCCESS)
        *output = created;
    return result;
}

static bool bc_format(VkFormat format)
{
    return format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && format <= VK_FORMAT_BC7_SRGB_BLOCK;
}

/* Uncompressed colour formats the backing supports, and their texel size (0: not supported). Pokopia's list plus
 * the integer, normalized and packed formats Z-A uses. */
static unsigned color_texel_bytes(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT:
        return 1;
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
        return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return 4;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
        return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
        return 16;
    default:
        return 0;
    }
}

static VkFormat bc_sample_alias(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
    case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK;
    case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
    case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
    case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
    /* R66: the game samples RGBA8 textures through sRGB views (format 37 -> 56). */
    case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static VkResult open_texture(PokopiaVkAdapter *adapter, const NvnFrontTextureConfig *config,
                             PokopiaVkTexture *texture, bool allow_deferred)
{
    if (!adapter->device || texture->backing.image || !adapter->image_format_properties)
        return VK_ERROR_INITIALIZATION_FAILED;
    enum {
        TEXTURE_2D = 1, TEXTURE_3D = 2, TEXTURE_2D_ARRAY = 4, TEXTURE_CUBE = 8, TEXTURE_CUBE_ARRAY = 9,
        CUBE_FACES = 6, TEXTURE_DISPLAY = 1,
        TEXTURE_IMAGE = 4, TEXTURE_COMPRESSIBLE = 8, TEXTURE_LINEAR = 16,
    };
    VkFormat format = nvn_guest_texture_vk_format(config->format);
    const VkFormat linear_format = storage_format(format);
    const bool block_compressed = bc_format(format);
    const VkFormat sample_alias_format = bc_sample_alias(format);
    const bool sampled_alias = sample_alias_format != VK_FORMAT_UNDEFINED;
    const VkImageAspectFlags depth = depth_aspects(format);
    const bool stencil = (depth & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    const bool volume = config->target == TEXTURE_3D;
    const bool array = config->target == TEXTURE_2D_ARRAY;
    const bool cube = config->target == TEXTURE_CUBE;
    const bool cube_array = config->target == TEXTURE_CUBE_ARRAY;
    const bool cube_compatible = cube || cube_array;
    /* Keep the default array view for rendering and array samplers. A cube
     * sampler needs a second view and the flag must be set at image creation. */
    const bool cube_view = array && !depth && config->depth == CUBE_FACES && config->width == config->height;
    const bool layered = array || cube_compatible;
    const bool pitch_linear = (config->flags & TEXTURE_LINEAR) != 0;
    const VkImageViewType view_type = volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    const unsigned texel_bytes = color_texel_bytes(linear_format) ? color_texel_bytes(linear_format) : 4;
    const uint32_t levels = nvn_guest_texture_levels(config);
    /* SetSize2D leaves a cube's depth field at one. Cube arrays count faces. */
    const bool valid_cube = config->width == config->height &&
        (cube_array ? config->depth % CUBE_FACES == 0 : (config->depth == 1 || config->depth == CUBE_FACES));
    /* Z-A: depth arrays (shadow cascades) and depth cubes are allowed. */
    const bool valid_shape = layered ? (!pitch_linear && config->depth &&
        !(config->flags & TEXTURE_DISPLAY) && (!cube_compatible || valid_cube)) :
        volume ? (!depth && config->depth && !(config->flags & TEXTURE_DISPLAY)) :
        (config->target == TEXTURE_2D && config->depth == 1);
    /* Guest uploads and alternate subresource views have separate lifetimes.
     * Here we support attachment shapes with no packaged initial contents. */
    if ((!depth && !block_compressed && !color_texel_bytes(linear_format)) ||
        (block_compressed && (volume || (config->flags & (TEXTURE_DISPLAY | TEXTURE_LINEAR)))) ||
        !valid_shape || !config->width || !config->height ||
        !levels ||
        /* Z-A: mipmapped depth (a depth pyramid) is allowed. */
        (levels > 1 && (volume || pitch_linear || (config->flags & TEXTURE_DISPLAY))) ||
        /* Z-A sets a packaged layout without packaged data; only packaged data needs it. */
        config->samples > 1 || (config->packaged_layout && config->packaged_data) ||
        config->packaged_data || config->gl_texture_name ||
        (pitch_linear ? (volume || depth || (config->stride &&
            (config->stride % NVN_GUEST_LINEAR_STRIDE_ALIGNMENT ||
             config->stride < (uint64_t)config->width * texel_bytes))) :
            config->stride != 0) ||
        (depth && ((config->flags & TEXTURE_DISPLAY) || config->depth_stencil_mode > (unsigned)stencil)) ||
        (config->flags & ~(uint32_t)(TEXTURE_DISPLAY | TEXTURE_IMAGE | TEXTURE_COMPRESSIBLE | TEXTURE_LINEAR)) ||
        config->swizzle[0] != 2 || config->swizzle[1] != 3 || config->swizzle[2] != 4 || config->swizzle[3] != 5)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    static unsigned cut_logged;
    if (levels != config->levels && adapter->log && cut_logged < 8) {
        ++cut_logged;
        fprintf(adapter->log, "NVN texture %ux%u asks for %u mip levels, its size has %u\n", config->width,
                config->height, config->levels, levels);
        fflush(adapter->log);
    }

    if ((cube_array && !adapter->features.imageCubeArray) ||
        (block_compressed && !adapter->features.textureCompressionBC))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    /* NVN's IMAGE hint also appears on compressed and depth textures.
     * Block formats are sampled/transferred, with no storage or color
     * attachment usage. Vulkan backing remains optimal for guest linear data. */
    const bool storage = !depth && !block_compressed && (config->flags & TEXTURE_IMAGE) != 0;
    const bool alias = storage && linear_format != format;
    /* A three-layer integer image doubles as a float zero-fill destination.
     * Both views use the same 32-bit compatibility class. */
    const bool float_alias = storage && format == VK_FORMAT_R32_UINT && array && config->depth == 3;
    const VkFormat formats[] = {format, float_alias ? VK_FORMAT_R32_SFLOAT :
                                        sampled_alias ? sample_alias_format : linear_format};
    const VkImageFormatListCreateInfo format_list = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .viewFormatCount = 2, .pViewFormats = formats,
    };
    const VkImageUsageFlags attachment = volume || block_compressed ? 0 :
        (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    const VkImageUsageFlags view_usage = VK_IMAGE_USAGE_SAMPLED_BIT | attachment;
    VkImageCreateInfo image = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = alias || sampled_alias || float_alias ? &format_list : NULL,
        .flags = (alias || sampled_alias || float_alias ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0) |
                 (alias ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0) |
                 (cube_compatible || cube_view ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0),
        .imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = format,
        .extent = {config->width, config->height, volume ? config->depth : 1},
        .mipLevels = levels, .arrayLayers = cube ? CUBE_FACES : layered ? config->depth : 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .usage = view_usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
    };
    /* Keep a 3D sampler and expose 2D slices to the layered vertex
     * shader for the grading LUT and the six-slice R16F volume. */
    const bool lut = volume && config->flags == TEXTURE_COMPRESSIBLE && levels == 1 &&
        config->width == 32 && config->height == 32 && config->depth == 32 &&
        format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    const bool six_slices = volume && levels == 1 && config->width == 64 && config->height == 64 &&
        config->depth == 6 && format == VK_FORMAT_R16_SFLOAT;
    bool volume_attachment = (lut || six_slices) && adapter->layered_volume_rendering;
    if (volume_attachment) {
        image.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
        image.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    VkPhysicalDeviceImageFormatInfo2 query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = image.pNext,
        .format = image.format, .type = image.imageType, .tiling = image.tiling,
        .usage = image.usage, .flags = image.flags,
    };
    VkResult result = check_image_support(adapter, &query, &image);
    if (volume_attachment && result == VK_ERROR_FORMAT_NOT_SUPPORTED) {
        volume_attachment = false;
        image.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
        image.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        query.flags = image.flags;
        query.usage = image.usage;
        result = check_image_support(adapter, &query, &image);
    }
    if (float_alias && result == VK_ERROR_FORMAT_NOT_SUPPORTED) {
        query.pNext = image.pNext = NULL;
        image.flags &= ~(VkImageCreateFlags)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        query.flags = image.flags;
        result = check_image_support(adapter, &query, &image);
    }
    if (result == VK_ERROR_FORMAT_NOT_SUPPORTED &&
        (format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_X8_D24_UNORM_PACK32)) {
        /* Liverpool exposes float depth attachments. The NVN pool still
         * uses its original 24-bit footprint, independent of this image. */
        format = stencil ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
        image.format = query.format = format;
        result = check_image_support(adapter, &query, &image);
    }
    if (result != VK_SUCCESS)
        return result;
    if (alias) {
        /* Check each view's usages directly. Orbis RADV skips usage checks
         * on the extended-usage query for the underlying image. */
        query.pNext = NULL;
        query.flags = image.flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        query.usage = image.usage & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT;
        result = check_image_support(adapter, &query, &image);
        if (result != VK_SUCCESS)
            return result;
        query.format = linear_format;
        query.usage = VK_IMAGE_USAGE_STORAGE_BIT;
        result = check_image_support(adapter, &query, &image);
        if (result != VK_SUCCESS)
            return result;
    }

    VkDevice device = adapter->device;
    PFN_vkCreateImageView create_view = (PFN_vkCreateImageView)adapter->get_device_proc(device, "vkCreateImageView");
    if (!create_view || !adapter->get_device_proc(device, "vkDestroyImageView"))
        return VK_ERROR_INITIALIZATION_FAILED;
    PokopiaVkTexture opened = {
        .format = format, .sample_alias_format = sample_alias_format,
        .aspects = depth ? depth : VK_IMAGE_ASPECT_COLOR_BIT,
        .extent = {image.extent.width, image.extent.height}, .array_layers = image.arrayLayers,
        .stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
    };
    /* BC images only support sampling and transfers. Keep the guest's
     * tiled bytes canonical until the renderer actually samples the image. */
    if (allow_deferred && block_compressed) {
        opened.deferred = true;
        *texture = opened;
        return VK_SUCCESS;
    }
    result = open_image(adapter, &image, &opened.backing, VK_LEDGER_NV_TEXTURE);
    if (result != VK_SUCCESS)
        return result;
    /* The attachment view selects the first base-level layer. Sampled
     * views cover the whole image. Storage views cover one mip level. */
    const VkImageSubresourceRange base = {opened.aspects, 0, 1, 0, 1};
    const VkImageViewType sample_type = cube_array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY :
        cube ? VK_IMAGE_VIEW_TYPE_CUBE : array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : view_type;
    opened.sample_view_type = sample_type;
    const bool separate_sample = !block_compressed && (stencil || layered || image.mipLevels > 1);
    VkImageSubresourceRange sampled = base;
    sampled.levelCount = image.mipLevels;
    sampled.layerCount = image.arrayLayers;
    result = open_view(create_view, device, opened.backing.image,
                       block_compressed ? sample_type : view_type, format,
                       block_compressed ? sampled : base,
                       separate_sample ? attachment : view_usage, &opened.view);
    if (result == VK_SUCCESS && separate_sample) {
        if (stencil)
            sampled.aspectMask = config->depth_stencil_mode ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
        result = open_view(create_view, device, opened.backing.image, sample_type, format, sampled,
                           VK_IMAGE_USAGE_SAMPLED_BIT, &opened.sample_view);
    }
    if (result == VK_SUCCESS && volume_attachment) {
        VkImageView slices = VK_NULL_HANDLE;
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, config->depth};
        const VkResult extra = open_view(create_view, device, opened.backing.image, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                         format, range, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, &slices);
        if (extra == VK_SUCCESS) {
            opened.sample_view = opened.view;
            opened.view = slices;
            opened.volume_layers = config->depth;
        } else if (extra != VK_ERROR_FORMAT_NOT_SUPPORTED && extra != VK_ERROR_FEATURE_NOT_PRESENT) {
            result = extra;
        }
    }
    if ((lut || six_slices) && adapter->log)
        fprintf(adapter->log, "NVN %s volume attachment layers=%u enabled=%u\n",
                lut ? "LUT" : "R16F", opened.volume_layers, (unsigned)adapter->layered_volume_rendering);
    if (result == VK_SUCCESS && sampled_alias) {
        result = open_view(create_view, device, opened.backing.image, sample_type, sample_alias_format, sampled,
                           VK_IMAGE_USAGE_SAMPLED_BIT, &opened.sample_alias_view);
    }
    if (result == VK_SUCCESS && storage) {
        /* Storage accesses the same color bytes through the linear format. */
        VkImageSubresourceRange writable = base;
        writable.layerCount = image.arrayLayers;
        result = open_view(create_view, device, opened.backing.image, sample_type, linear_format, writable,
                           VK_IMAGE_USAGE_STORAGE_BIT, &opened.storage_view);
        if (result == VK_SUCCESS && float_alias && image.pNext) {
            /* Optional alternate view. Its absence must not break integer writes. */
            VkImageView extra = VK_NULL_HANDLE;
            if (open_view(create_view, device, opened.backing.image, sample_type, VK_FORMAT_R32_SFLOAT,
                          writable, VK_IMAGE_USAGE_STORAGE_BIT, &extra) == VK_SUCCESS)
                opened.float_storage_view = extra;
        }
    }
    if (result != VK_SUCCESS) {
        pokopia_vk_texture_close(adapter, &opened);
        return result;
    }
    *texture = opened;
    return VK_SUCCESS;
}

VkResult pokopia_vk_texture_open(PokopiaVkAdapter *adapter, const NvnFrontTextureConfig *config,
                                 PokopiaVkTexture *texture)
{
    return open_texture(adapter, config, texture, false);
}

VkResult pokopia_vk_texture_open_lazy(PokopiaVkAdapter *adapter, const NvnFrontTextureConfig *config,
                                      PokopiaVkTexture *texture)
{
    return open_texture(adapter, config, texture, true);
}

VkResult pokopia_vk_command_buffer_open(PokopiaVkAdapter *adapter, VkCommandBuffer *command)
{
    if (!adapter->device)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    PFN_vkAllocateCommandBuffers allocate = (PFN_vkAllocateCommandBuffers)proc(device, "vkAllocateCommandBuffers");
    if (!allocate || !proc(device, "vkFreeCommandBuffers"))
        return VK_ERROR_INITIALIZATION_FAILED;

    VkCommandPool pool = adapter->guest_commands;
    if (!pool) {
        const VkCommandPoolCreateInfo request = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = adapter->family,
        };
        VkResult result = adapter->create_command_pool(device, &request, NULL, &pool);
        if (result != VK_SUCCESS)
            return result;
    }
    const VkCommandBufferAllocateInfo request = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VkCommandBuffer allocated = VK_NULL_HANDLE;
    VkResult result = allocate(device, &request, &allocated);
    if (result == VK_SUCCESS) {
        adapter->guest_commands = pool;
        *command = allocated;
    } else if (!adapter->guest_commands) {
        adapter->destroy_command_pool(device, pool, NULL);
    }
    return result;
}

void pokopia_vk_command_buffer_close(PokopiaVkAdapter *adapter, VkCommandBuffer command)
{
    PFN_vkFreeCommandBuffers release = (PFN_vkFreeCommandBuffers)
        adapter->get_device_proc(adapter->device, "vkFreeCommandBuffers");
    release(adapter->device, adapter->guest_commands, 1, &command);
}

bool (*pokopia_vk_flush_hook)(bool wait);
uint64_t pokopia_vk_flush_counts[POKOPIA_FLUSH_REASONS];
uint64_t pokopia_vk_batch_id = 1;
uint64_t pokopia_vk_batch_retired;
uint64_t pokopia_vk_guest_write_epoch = 1;
uint64_t pokopia_replay_job_epoch = 1;
void (*pokopia_vk_image_forget_hook)(VkImage image);
void (*pokopia_vk_before_batch_end_hook)(VkCommandBuffer command);
void (*pokopia_vk_texture_forget_hook)(void *texture);
volatile unsigned pokopia_debug_flags = POKOPIA_DEBUG_DEFAULTS; /* R94 */
void (*pokopia_vk_after_submit_hook)(void);
VkCommandBuffer (*pokopia_vk_batch_command_hook)(void);
uint64_t (*pokopia_now_ns)(void);

PokopiaVkFlushSite pokopia_vk_flush_sites[16];

VkResult pokopia_vk_submit_wait_at(PokopiaVkAdapter *adapter, VkCommandBuffer command, bool *retired,
                                   const char *site)
{
    /* R75: pending general draws go first */
    /* R78: submit the pending draws without waiting; the queue wait below
     * covers them (each call waited twice). */
    if (pokopia_vk_flush_hook && pokopia_vk_flush_hook(false)) {
        ++pokopia_vk_flush_counts[POKOPIA_FLUSH_SUBMIT_WAIT];
        for (size_t i = 0; i < 16; ++i)
            if (!pokopia_vk_flush_sites[i].site || pokopia_vk_flush_sites[i].site == site) {
                pokopia_vk_flush_sites[i].site = site;
                ++pokopia_vk_flush_sites[i].count;
                break;
            }
    }
    VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    PFN_vkQueueSubmit submit = (PFN_vkQueueSubmit)proc(device, "vkQueueSubmit");
    PFN_vkQueueWaitIdle wait = (PFN_vkQueueWaitIdle)proc(device, "vkQueueWaitIdle");
    *retired = true;
    if (!submit || !wait)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkSubmitInfo info = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command,
    };
    VkResult result = submit(adapter->queue, 1, &info, VK_NULL_HANDLE);
    if (result != VK_SUCCESS)
        return result;
    result = wait(adapter->queue);
    if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
        VkResult idle = adapter->wait_idle(device);
        *retired = idle == VK_SUCCESS || idle == VK_ERROR_DEVICE_LOST;
    }
    return result;
}

VkResult pokopia_vk_clear_color(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture, const float rgba[4])
{
    if (!texture || !texture->backing.image || texture->aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
        bc_format(texture->format) || adapter->render_serial == UINT64_MAX)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    PFN_vkBeginCommandBuffer begin = (PFN_vkBeginCommandBuffer)proc(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end = (PFN_vkEndCommandBuffer)proc(device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier = (PFN_vkCmdPipelineBarrier)proc(device, "vkCmdPipelineBarrier");
    PFN_vkCmdClearColorImage clear = (PFN_vkCmdClearColorImage)proc(device, "vkCmdClearColorImage");
    if (!begin || !end || !barrier || !clear)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkCommandBuffer command;
    VkResult result = pokopia_vk_command_buffer_open(adapter, &command);
    if (result != VK_SUCCESS)
        return result;
    const VkCommandBufferBeginInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    result = begin(command, &info);
    if (result == VK_SUCCESS) {
        const VkImageMemoryBarrier target = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = texture->access, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = texture->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = texture->backing.image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        barrier(command, texture->stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &target);
        VkClearColorValue value;
        memcpy(value.float32, rgba, sizeof value.float32);
        clear(command, target.image, target.newLayout, &value, 1, &target.subresourceRange);
        result = end(command);
    }
    bool retired = true;
    if (result == VK_SUCCESS)
        result = pokopia_vk_submit_wait(adapter, command, &retired);
    if (retired)
        pokopia_vk_command_buffer_close(adapter, command);
    if (result == VK_SUCCESS) {
        texture->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        texture->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        texture->access = VK_ACCESS_TRANSFER_WRITE_BIT;
        texture->render_serial = ++adapter->render_serial;
    }
    return result;
}

static VkResult clear_attachment(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture,
                                 VkRect2D area, VkImageAspectFlags aspects, VkClearValue value)
{
    const VkImageAspectFlags depth_stencil = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    const bool color = aspects == VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageAspectFlags target_aspects = texture ? texture->aspects : 0;
    const bool supported_aspects = color ? target_aspects == VK_IMAGE_ASPECT_COLOR_BIT :
        target_aspects == VK_IMAGE_ASPECT_DEPTH_BIT || target_aspects == depth_stencil;
    if (!texture || !supported_aspects || !texture->backing.image || !texture->view || !texture->stages ||
        texture->array_layers != 1 || !aspects || (aspects & ~target_aspects) ||
        area.offset.x < 0 || area.offset.y < 0 || !area.extent.width || !area.extent.height ||
        (uint64_t)area.offset.x + area.extent.width > texture->extent.width ||
        (uint64_t)area.offset.y + area.extent.height > texture->extent.height ||
        (color && (bc_format(texture->format) || adapter->render_serial == UINT64_MAX)) ||
        ((aspects & VK_IMAGE_ASPECT_DEPTH_BIT) && !(value.depthStencil.depth >= 0 && value.depthStencil.depth <= 1)) ||
        (!color && value.depthStencil.stencil > 0xff))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    const VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    PFN_vkBeginCommandBuffer begin = (PFN_vkBeginCommandBuffer)proc(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end = (PFN_vkEndCommandBuffer)proc(device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier = (PFN_vkCmdPipelineBarrier)proc(device, "vkCmdPipelineBarrier");
    PFN_vkCmdBeginRendering begin_rendering = (PFN_vkCmdBeginRendering)proc(device, "vkCmdBeginRendering");
    PFN_vkCmdEndRendering end_rendering = (PFN_vkCmdEndRendering)proc(device, "vkCmdEndRendering");
    if (!begin || !end || !barrier || !begin_rendering || !end_rendering)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkCommandBuffer command;
    VkResult result = pokopia_vk_command_buffer_open(adapter, &command);
    if (result != VK_SUCCESS)
        return result;
    const VkCommandBufferBeginInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    const VkPipelineStageFlags stages = color ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT :
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkImageMemoryBarrier transition = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = texture->access,
        .dstAccessMask = color ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT :
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .oldLayout = texture->layout, .newLayout = color ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL :
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = texture->backing.image, .subresourceRange = {target_aspects, 0, 1, 0, 1},
    };
    result = begin(command, &info);
    if (result == VK_SUCCESS) {
        barrier(command, texture->stages, stages, 0, 0, NULL, 0, NULL, 1, &transition);
        const VkAttachmentLoadOp preserve = texture->layout == VK_IMAGE_LAYOUT_UNDEFINED ?
            VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
        const VkRenderingAttachmentInfo attachment = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = texture->view,
            .imageLayout = transition.newLayout, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .loadOp = (aspects & (VK_IMAGE_ASPECT_COLOR_BIT | VK_IMAGE_ASPECT_DEPTH_BIT)) ?
                VK_ATTACHMENT_LOAD_OP_CLEAR : preserve,
            .clearValue = value,
        };
        VkRenderingAttachmentInfo stencil = attachment;
        stencil.loadOp = (aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_ATTACHMENT_LOAD_OP_CLEAR : preserve;
        const VkRenderingInfo rendering = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = area, .layerCount = 1,
            .colorAttachmentCount = color, .pColorAttachments = color ? &attachment : NULL,
            .pDepthAttachment = color ? NULL : &attachment,
            .pStencilAttachment = (target_aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? &stencil : NULL,
        };
        begin_rendering(command, &rendering);
        end_rendering(command);
        result = end(command);
    }
    bool retired = true;
    if (result == VK_SUCCESS)
        result = pokopia_vk_submit_wait(adapter, command, &retired);
    if (retired)
        pokopia_vk_command_buffer_close(adapter, command);
    if (result == VK_SUCCESS) {
        texture->layout = transition.newLayout;
        texture->stages = stages;
        texture->access = transition.dstAccessMask;
        if (color)
            texture->render_serial = ++adapter->render_serial;
    }
    return result;
}

VkResult pokopia_vk_clear_depth_stencil(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture,
                                       VkRect2D area, VkImageAspectFlags aspects, VkClearDepthStencilValue value)
{
    return clear_attachment(adapter, texture, area, aspects, (VkClearValue){.depthStencil = value});
}

PokopiaVkTexture *pokopia_vk_volume_placeholder(PokopiaVkAdapter *adapter, const NvnFrontTextureConfig *like,
                                                uint32_t rgba8)
{
    static struct {
        uint32_t rgba8, format;
        PokopiaVkTexture *texture;
    } cache[16];
    static unsigned count;
    for (unsigned i = 0; i < count; ++i)
        if (cache[i].rgba8 == rgba8 && cache[i].format == like->format)
            return cache[i].texture;
    if (count == sizeof cache / sizeof cache[0])
        return NULL;
    NvnFrontTextureConfig config = *like;
    config.target = 2; /* 3D */
    config.width = config.height = config.depth = config.levels = 1;
    config.packaged_data = 0;
    PokopiaVkTexture *texture = calloc(1, sizeof *texture);
    if (!texture)
        return NULL;
    VkResult result = pokopia_vk_texture_open(adapter, &config, texture);
    if (result == VK_SUCCESS) {
        const float rgba[4] = {(rgba8 & 0xff) / 255.0f, ((rgba8 >> 8) & 0xff) / 255.0f,
                               ((rgba8 >> 16) & 0xff) / 255.0f, (rgba8 >> 24) / 255.0f};
        result = pokopia_vk_clear_color(adapter, texture, rgba);
    }
    if (adapter->log) {
        fprintf(adapter->log, "NVN volume placeholder rgba=%08x format=%u result=%d\n", rgba8, like->format, result);
        fflush(adapter->log);
    }
    if (result != VK_SUCCESS) {
        free(texture);
        return NULL;
    }
    cache[count++] = (__typeof__(cache[0])){rgba8, like->format, texture};
    return texture;
}

VkResult pokopia_vk_clear_color_region(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture,
                                      VkRect2D area, const float rgba[4])
{
    if (texture && area.offset.x == 0 && area.offset.y == 0 &&
        area.extent.width == texture->extent.width && area.extent.height == texture->extent.height)
        return pokopia_vk_clear_color(adapter, texture, rgba);
    VkClearValue value;
    memcpy(value.color.float32, rgba, sizeof value.color.float32);
    return clear_attachment(adapter, texture, area, VK_IMAGE_ASPECT_COLOR_BIT, value);
}

/* Some drivers support D32S8 transfers but no nearest depth blits. Use
 * disjoint depth/stencil planes in one device-local buffer, resample the
 * raw bits in compute, then transfer both planes back. No CPU readback.
 * Input and output fit in 22 MiB at 2560x1440, the largest render size, and half of it.
 *
 * Compile this kernel with glslangValidator -V --target-env vulkan1.0 -Os,
 * then spirv-opt --strip-debug --compact-ids.
#version 450
// Tightly packed D32 and S8 planes. The last stencil word may be partial.
layout(local_size_x=64) in;
layout(push_constant) uniform Size { uint width, height, srcWidth, srcHeight; } dst;
layout(set=0,binding=0,std430) buffer Scratch { uint data[]; };
void main() {
    uint first = gl_GlobalInvocationID.x * 4u;
    uint count = dst.width * dst.height;
    if (first >= count) return;
    uint srcCount = dst.srcWidth * dst.srcHeight;
    uint dstBase = srcCount + (srcCount + 3u) / 4u;
    uint stencil = 0u;
    for (uint i = 0u; i < 4u && first + i < count; ++i) {
        uint p = first + i;
        uint x = (2u * (p % dst.width) + 1u) * dst.srcWidth / (2u * dst.width);
        uint y = (2u * (p / dst.width) + 1u) * dst.srcHeight / (2u * dst.height);
        uint at = y * dst.srcWidth + x;
        data[dstBase + p] = data[at];
        uint s = data[srcCount + at / 4u] >> ((at & 3u) * 8u);
        stencil |= (s & 255u) << (i * 8u);
    }
    data[dstBase + count + first / 4u] = stencil;
}
 */
static const uint32_t depth_scale_spv[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x00000067, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0006000f, 0x00000005, 0x00000002, 0x6e69616d, 0x00000000, 0x00000003, 0x00060010, 0x00000002,
    0x00000011, 0x00000040, 0x00000001, 0x00000001, 0x00040047, 0x00000003, 0x0000000b, 0x0000001c,
    0x00030047, 0x00000004, 0x00000002, 0x00050048, 0x00000004, 0x00000000, 0x00000023, 0x00000000,
    0x00050048, 0x00000004, 0x00000001, 0x00000023, 0x00000004, 0x00050048, 0x00000004, 0x00000002,
    0x00000023, 0x00000008, 0x00050048, 0x00000004, 0x00000003, 0x00000023, 0x0000000c, 0x00040047,
    0x00000005, 0x00000006, 0x00000004, 0x00030047, 0x00000006, 0x00000003, 0x00050048, 0x00000006,
    0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x00000007, 0x00000021, 0x00000000, 0x00040047,
    0x00000007, 0x00000022, 0x00000000, 0x00040047, 0x00000008, 0x0000000b, 0x00000019, 0x00020013,
    0x00000009, 0x00030021, 0x0000000a, 0x00000009, 0x00040015, 0x0000000b, 0x00000020, 0x00000000,
    0x00040017, 0x0000000c, 0x0000000b, 0x00000003, 0x00040020, 0x0000000d, 0x00000001, 0x0000000c,
    0x0004003b, 0x0000000d, 0x00000003, 0x00000001, 0x0004002b, 0x0000000b, 0x0000000e, 0x00000000,
    0x00040020, 0x0000000f, 0x00000001, 0x0000000b, 0x0004002b, 0x0000000b, 0x00000010, 0x00000004,
    0x0006001e, 0x00000004, 0x0000000b, 0x0000000b, 0x0000000b, 0x0000000b, 0x00040020, 0x00000011,
    0x00000009, 0x00000004, 0x0004003b, 0x00000011, 0x00000012, 0x00000009, 0x00040015, 0x00000013,
    0x00000020, 0x00000001, 0x0004002b, 0x00000013, 0x00000014, 0x00000000, 0x00040020, 0x00000015,
    0x00000009, 0x0000000b, 0x0004002b, 0x00000013, 0x00000016, 0x00000001, 0x00020014, 0x00000017,
    0x0004002b, 0x00000013, 0x00000018, 0x00000002, 0x0004002b, 0x00000013, 0x00000019, 0x00000003,
    0x0004002b, 0x0000000b, 0x0000001a, 0x00000003, 0x0004002b, 0x0000000b, 0x0000001b, 0x00000002,
    0x0004002b, 0x0000000b, 0x0000001c, 0x00000001, 0x0003001d, 0x00000005, 0x0000000b, 0x0003001e,
    0x00000006, 0x00000005, 0x00040020, 0x0000001d, 0x00000002, 0x00000006, 0x0004003b, 0x0000001d,
    0x00000007, 0x00000002, 0x00040020, 0x0000001e, 0x00000002, 0x0000000b, 0x0004002b, 0x0000000b,
    0x0000001f, 0x00000008, 0x0004002b, 0x0000000b, 0x00000020, 0x000000ff, 0x0004002b, 0x0000000b,
    0x00000021, 0x00000040, 0x0006002c, 0x0000000c, 0x00000008, 0x00000021, 0x0000001c, 0x0000001c,
    0x00050036, 0x00000009, 0x00000002, 0x00000000, 0x0000000a, 0x000200f8, 0x00000022, 0x000300f7,
    0x00000023, 0x00000000, 0x000300fb, 0x0000000e, 0x00000024, 0x000200f8, 0x00000024, 0x00050041,
    0x0000000f, 0x00000025, 0x00000003, 0x0000000e, 0x0004003d, 0x0000000b, 0x00000026, 0x00000025,
    0x00050084, 0x0000000b, 0x00000027, 0x00000026, 0x00000010, 0x00050041, 0x00000015, 0x00000028,
    0x00000012, 0x00000014, 0x0004003d, 0x0000000b, 0x00000029, 0x00000028, 0x00050041, 0x00000015,
    0x0000002a, 0x00000012, 0x00000016, 0x0004003d, 0x0000000b, 0x0000002b, 0x0000002a, 0x00050084,
    0x0000000b, 0x0000002c, 0x00000029, 0x0000002b, 0x000500ae, 0x00000017, 0x0000002d, 0x00000027,
    0x0000002c, 0x000300f7, 0x0000002e, 0x00000000, 0x000400fa, 0x0000002d, 0x0000002f, 0x0000002e,
    0x000200f8, 0x0000002f, 0x000200f9, 0x00000023, 0x000200f8, 0x0000002e, 0x00050041, 0x00000015,
    0x00000030, 0x00000012, 0x00000018, 0x0004003d, 0x0000000b, 0x00000031, 0x00000030, 0x00050041,
    0x00000015, 0x00000032, 0x00000012, 0x00000019, 0x0004003d, 0x0000000b, 0x00000033, 0x00000032,
    0x00050084, 0x0000000b, 0x00000034, 0x00000031, 0x00000033, 0x00050080, 0x0000000b, 0x00000035,
    0x00000034, 0x0000001a, 0x00050086, 0x0000000b, 0x00000036, 0x00000035, 0x00000010, 0x00050080,
    0x0000000b, 0x00000037, 0x00000034, 0x00000036, 0x000200f9, 0x00000038, 0x000200f8, 0x00000038,
    0x000700f5, 0x0000000b, 0x00000039, 0x0000000e, 0x0000002e, 0x0000003a, 0x0000003b, 0x000700f5,
    0x0000000b, 0x0000003c, 0x0000000e, 0x0000002e, 0x0000003d, 0x0000003b, 0x000400f6, 0x0000003e,
    0x0000003b, 0x00000000, 0x000200f9, 0x0000003f, 0x000200f8, 0x0000003f, 0x000500b0, 0x00000017,
    0x00000040, 0x0000003c, 0x00000010, 0x000300f7, 0x00000041, 0x00000000, 0x000400fa, 0x00000040,
    0x00000042, 0x00000041, 0x000200f8, 0x00000042, 0x00050080, 0x0000000b, 0x00000043, 0x00000027,
    0x0000003c, 0x000500b0, 0x00000017, 0x00000044, 0x00000043, 0x0000002c, 0x000200f9, 0x00000041,
    0x000200f8, 0x00000041, 0x000700f5, 0x00000017, 0x00000045, 0x00000040, 0x0000003f, 0x00000044,
    0x00000042, 0x000400fa, 0x00000045, 0x0000003b, 0x0000003e, 0x000200f8, 0x0000003b, 0x00050080,
    0x0000000b, 0x00000046, 0x00000027, 0x0000003c, 0x00050089, 0x0000000b, 0x00000047, 0x00000046,
    0x00000029, 0x00050084, 0x0000000b, 0x00000048, 0x0000001b, 0x00000047, 0x00050080, 0x0000000b,
    0x00000049, 0x00000048, 0x0000001c, 0x00050084, 0x0000000b, 0x0000004a, 0x00000049, 0x00000031,
    0x00050084, 0x0000000b, 0x0000004b, 0x0000001b, 0x00000029, 0x00050086, 0x0000000b, 0x0000004c,
    0x0000004a, 0x0000004b, 0x00050086, 0x0000000b, 0x0000004d, 0x00000046, 0x00000029, 0x00050084,
    0x0000000b, 0x0000004e, 0x0000001b, 0x0000004d, 0x00050080, 0x0000000b, 0x0000004f, 0x0000004e,
    0x0000001c, 0x00050084, 0x0000000b, 0x00000050, 0x0000004f, 0x00000033, 0x00050084, 0x0000000b,
    0x00000051, 0x0000001b, 0x0000002b, 0x00050086, 0x0000000b, 0x00000052, 0x00000050, 0x00000051,
    0x00050084, 0x0000000b, 0x00000053, 0x00000052, 0x00000031, 0x00050080, 0x0000000b, 0x00000054,
    0x00000053, 0x0000004c, 0x00050080, 0x0000000b, 0x00000055, 0x00000037, 0x00000046, 0x00060041,
    0x0000001e, 0x00000056, 0x00000007, 0x00000014, 0x00000054, 0x0004003d, 0x0000000b, 0x00000057,
    0x00000056, 0x00060041, 0x0000001e, 0x00000058, 0x00000007, 0x00000014, 0x00000055, 0x0003003e,
    0x00000058, 0x00000057, 0x00050086, 0x0000000b, 0x00000059, 0x00000054, 0x00000010, 0x00050080,
    0x0000000b, 0x0000005a, 0x00000034, 0x00000059, 0x00060041, 0x0000001e, 0x0000005b, 0x00000007,
    0x00000014, 0x0000005a, 0x0004003d, 0x0000000b, 0x0000005c, 0x0000005b, 0x000500c7, 0x0000000b,
    0x0000005d, 0x00000054, 0x0000001a, 0x00050084, 0x0000000b, 0x0000005e, 0x0000005d, 0x0000001f,
    0x000500c2, 0x0000000b, 0x0000005f, 0x0000005c, 0x0000005e, 0x000500c7, 0x0000000b, 0x00000060,
    0x0000005f, 0x00000020, 0x00050084, 0x0000000b, 0x00000061, 0x0000003c, 0x0000001f, 0x000500c4,
    0x0000000b, 0x00000062, 0x00000060, 0x00000061, 0x000500c5, 0x0000000b, 0x0000003a, 0x00000039,
    0x00000062, 0x00050080, 0x0000000b, 0x0000003d, 0x0000003c, 0x00000016, 0x000200f9, 0x00000038,
    0x000200f8, 0x0000003e, 0x00050080, 0x0000000b, 0x00000063, 0x00000037, 0x0000002c, 0x00050086,
    0x0000000b, 0x00000064, 0x00000027, 0x00000010, 0x00050080, 0x0000000b, 0x00000065, 0x00000063,
    0x00000064, 0x00060041, 0x0000001e, 0x00000066, 0x00000007, 0x00000014, 0x00000065, 0x0003003e,
    0x00000066, 0x00000039, 0x000200f9, 0x00000023, 0x000200f8, 0x00000023, 0x000100fd, 0x00010038,
};

#define SCALE_FUNCTIONS(F) \
    F(CreateBuffer) F(DestroyBuffer) F(GetBufferMemoryRequirements) F(AllocateMemory) F(FreeMemory) F(BindBufferMemory) \
    F(CreateDescriptorSetLayout) F(DestroyDescriptorSetLayout) F(CreatePipelineLayout) F(DestroyPipelineLayout) \
    F(CreateShaderModule) F(DestroyShaderModule) F(CreateComputePipelines) F(DestroyPipeline) \
    F(CreateDescriptorPool) F(DestroyDescriptorPool) F(AllocateDescriptorSets) F(UpdateDescriptorSets) \
    F(CmdCopyImageToBuffer) F(CmdCopyBufferToImage) F(CmdBindPipeline) F(CmdBindDescriptorSets) \
    F(CmdPushConstants) F(CmdDispatch) F(CmdPipelineBarrier)

typedef struct PokopiaDepthScale {
#define SCALE_FIELD(name) PFN_vk##name name;
    SCALE_FUNCTIONS(SCALE_FIELD)
#undef SCALE_FIELD
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkDescriptorSetLayout layout;
    VkPipelineLayout pipeline_layout;
    VkPipeline pipeline;
    VkDescriptorPool pool;
    VkDescriptorSet set;
} PokopiaDepthScale;

static void close_depth_scale(VkDevice device, PokopiaDepthScale *s)
{
    if (!s)
        return;
    if (s->pool)
        s->DestroyDescriptorPool(device, s->pool, NULL);
    if (s->pipeline)
        s->DestroyPipeline(device, s->pipeline, NULL);
    if (s->pipeline_layout)
        s->DestroyPipelineLayout(device, s->pipeline_layout, NULL);
    if (s->layout)
        s->DestroyDescriptorSetLayout(device, s->layout, NULL);
    if (s->buffer)
        s->DestroyBuffer(device, s->buffer, NULL);
    if (s->memory)
        pokopia_vk_ledger_free(s->FreeMemory, device, s->memory);
    free(s);
}

/* Serialized by the graphics lock. Descriptors are immutable across all
 * batches. A barrier before each use orders scratch reuse on the same queue. */
enum { DEPTH_SCALE_WIDTH = 2560, DEPTH_SCALE_HEIGHT = 1440 }; /* the source; half of it for the destination */

static VkResult open_depth_scale(PokopiaVkAdapter *adapter)
{
    if (adapter->depth_scale)
        return VK_SUCCESS;
    const VkDeviceSize bytes = DEPTH_SCALE_WIDTH * DEPTH_SCALE_HEIGHT * 5 * 5 / 4;
    if (adapter->properties.limits.maxStorageBufferRange < bytes)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkDevice d = adapter->device;
    PokopiaDepthScale *s = calloc(1, sizeof *s);
    if (!s)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
#define SCALE_LOAD(name) \
    s->name = (PFN_vk##name)adapter->get_device_proc(d, "vk" #name); \
    if (!s->name) { free(s); return VK_ERROR_INITIALIZATION_FAILED; }
    SCALE_FUNCTIONS(SCALE_LOAD)
#undef SCALE_LOAD
#undef SCALE_FUNCTIONS

    VkResult result;
#define SCALE_CREATE(member, expression) do { \
    result = (expression); \
    if (result != VK_SUCCESS) { s->member = VK_NULL_HANDLE; goto fail; } \
} while (0)
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    SCALE_CREATE(buffer, s->CreateBuffer(d, &buffer_info, NULL, &s->buffer));
    VkMemoryRequirements req;
    s->GetBufferMemoryRequirements(d, s->buffer, &req);
    result = VK_ERROR_FEATURE_NOT_PRESENT;
    for (uint32_t i = 0; i < adapter->memory.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) ||
            !(adapter->memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            continue;
        const VkMemoryAllocateInfo alloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = i,
        };
        result = pokopia_vk_ledger_allocate(s->AllocateMemory, d, &alloc, &s->memory, VK_LEDGER_COPY);
        if (result == VK_SUCCESS)
            break;
        s->memory = VK_NULL_HANDLE;
        if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY)
            break;
    }
    if (result != VK_SUCCESS)
        goto fail;
    result = s->BindBufferMemory(d, s->buffer, s->memory, 0);
    if (result != VK_SUCCESS)
        goto fail;

    const VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    const VkDescriptorSetLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding,
    };
    SCALE_CREATE(layout, s->CreateDescriptorSetLayout(d, &layout_info, NULL, &s->layout));
    const VkPushConstantRange params = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * sizeof(uint32_t)};
    const VkPipelineLayoutCreateInfo pl = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &s->layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &params,
    };
    SCALE_CREATE(pipeline_layout, s->CreatePipelineLayout(d, &pl, NULL, &s->pipeline_layout));
    const VkShaderModuleCreateInfo module = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof depth_scale_spv, .pCode = depth_scale_spv,
    };
    VkShaderModule shader;
    result = s->CreateShaderModule(d, &module, NULL, &shader);
    if (result != VK_SUCCESS)
        goto fail;
    const VkComputePipelineCreateInfo compute = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = s->pipeline_layout,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = shader, .pName = "main"},
    };
    result = s->CreateComputePipelines(d, VK_NULL_HANDLE, 1, &compute, NULL, &s->pipeline);
    s->DestroyShaderModule(d, shader, NULL);
    if (result != VK_SUCCESS)
        goto fail;
    const VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    const VkDescriptorPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size,
    };
    SCALE_CREATE(pool, s->CreateDescriptorPool(d, &pool, NULL, &s->pool));
#undef SCALE_CREATE
    const VkDescriptorSetAllocateInfo set = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->pool,
        .descriptorSetCount = 1, .pSetLayouts = &s->layout,
    };
    result = s->AllocateDescriptorSets(d, &set, &s->set);
    if (result != VK_SUCCESS)
        goto fail;
    const VkDescriptorBufferInfo buffer = {s->buffer, 0, bytes};
    const VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->set, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer,
    };
    s->UpdateDescriptorSets(d, 1, &write, 0, NULL);
    adapter->depth_scale = s;
    return VK_SUCCESS;

fail:
    close_depth_scale(d, s);
    return result;
}

static bool depth_plane_region(const PokopiaVkTexture *image, const PokopiaVkCopyRegion *r)
{
    return image->format == VK_FORMAT_D32_SFLOAT_S8_UINT &&
        image->aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) &&
        image->array_layers == 1 && !image->volume_layers && !r->volume &&
        !r->level && !r->layer && r->layers == 1 && r->extent.depth == 1 &&
        r->offset.x >= 0 && r->offset.y >= 0 && !r->offset.z && r->extent.width && r->extent.height &&
        (uint64_t)r->offset.x + r->extent.width <= image->extent.width &&
        (uint64_t)r->offset.y + r->extent.height <= image->extent.height;
}

/* The guest keeps full-size images but changes the active rectangle at
 * runtime. Bound both tightly packed footprints by the scratch allocation.
 * Rounding S8 sizes up to a word stays inside these aligned maxima. */
static bool can_scale_depth(const PokopiaVkTexture *source, const PokopiaVkCopyRegion *from,
                            const PokopiaVkTexture *destination, const PokopiaVkCopyRegion *to)
{
    return source->layout != VK_IMAGE_LAYOUT_UNDEFINED && source->backing.image != destination->backing.image &&
        depth_plane_region(source, from) && depth_plane_region(destination, to) &&
        from->extent.width <= DEPTH_SCALE_WIDTH && from->extent.height <= DEPTH_SCALE_HEIGHT &&
        to->extent.width <= DEPTH_SCALE_WIDTH / 2 && to->extent.height <= DEPTH_SCALE_HEIGHT / 2;
}

static void depth_scratch_barrier(const PokopiaDepthScale *s, VkCommandBuffer command,
                                  VkPipelineStageFlags src, VkAccessFlags reads, VkPipelineStageFlags dst,
                                  VkAccessFlags writes)
{
    const VkBufferMemoryBarrier buffer = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = reads, .dstAccessMask = writes,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s->buffer, .size = VK_WHOLE_SIZE,
    };
    s->CmdPipelineBarrier(command, src, dst, 0, 0, NULL, 1, &buffer, 0, NULL);
}

static void record_depth_scale(const PokopiaDepthScale *s, VkCommandBuffer command, const PokopiaVkTexture *source,
                               const PokopiaVkCopyRegion *from, const PokopiaVkTexture *destination,
                               const PokopiaVkCopyRegion *to)
{
    const uint32_t w = to->extent.width, h = to->extent.height;
    const uint32_t args[] = {w, h, from->extent.width, from->extent.height};
    const uint32_t pixels = from->extent.width * from->extent.height;
    const uint32_t dst_base = (5u * pixels + 3u) & ~3u;
    VkBufferImageCopy planes[2] = {
        {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}},
        {.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1}, .bufferOffset = 4u * pixels},
    };
    planes[0].imageOffset = planes[1].imageOffset = from->offset;
    planes[0].imageExtent = planes[1].imageExtent = from->extent;
    const VkPipelineStageFlags transfer = VK_PIPELINE_STAGE_TRANSFER_BIT, compute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    depth_scratch_barrier(s, command, transfer | compute, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, transfer | compute,
                          VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    s->CmdCopyImageToBuffer(command, source->backing.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->buffer, 2, planes);
    depth_scratch_barrier(s, command, transfer, VK_ACCESS_TRANSFER_WRITE_BIT, compute, VK_ACCESS_SHADER_READ_BIT);
    s->CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipeline);
    s->CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipeline_layout, 0, 1, &s->set, 0, NULL);
    s->CmdPushConstants(command, s->pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof args, args);
    s->CmdDispatch(command, (w * h + 255) / 256, 1, 1);
    depth_scratch_barrier(s, command, compute, VK_ACCESS_SHADER_WRITE_BIT, transfer, VK_ACCESS_TRANSFER_READ_BIT);
    planes[0].bufferOffset = dst_base;
    planes[1].bufferOffset = dst_base + 4u * w * h;
    planes[0].imageOffset = planes[1].imageOffset = to->offset;
    planes[0].imageExtent = planes[1].imageExtent = to->extent;
    s->CmdCopyBufferToImage(command, s->buffer, destination->backing.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, planes);
}


/* nvnCommandBufferCopyTextureToTexture. Layout tracking covers the whole
 * image: both images move to transfer layouts for the copy and return to the
 * layout they had (a destination that was undefined stays TRANSFER_DST). */
VkResult pokopia_vk_copy_texture(PokopiaVkAdapter *adapter, PokopiaVkTexture *source, const PokopiaVkCopyRegion *from,
                                 PokopiaVkTexture *destination, const PokopiaVkCopyRegion *to, bool linear)
{
    if (!adapter || !source || !destination || !from || !to || !source->backing.image ||
        !destination->backing.image || source->deferred || destination->deferred ||
        source->aspects != destination->aspects || !from->extent.width || !from->extent.height ||
        !from->extent.depth || !to->extent.width || !to->extent.height || !to->extent.depth ||
        from->layers != to->layers || !from->layers || from->volume != to->volume)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const bool same_shape = from->extent.width == to->extent.width && from->extent.height == to->extent.height &&
                            from->extent.depth == to->extent.depth;
    const bool copy = same_shape && source->format == destination->format;
    const bool depth_stencil = source->aspects != VK_IMAGE_ASPECT_COLOR_BIT;
    bool scale_depth = false;
    if (!copy) {
        /* Blits cannot change block-compressed or depth/stencil formats. */
        if (bc_format(source->format) || bc_format(destination->format) ||
            (depth_stencil && source->format != destination->format))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        VkFormatProperties src_props = {0}, dst_props = {0};
        adapter->format_properties(adapter->physical, source->format, &src_props);
        adapter->format_properties(adapter->physical, destination->format, &dst_props);
        if (!(src_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
            !(dst_props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
            (linear && !depth_stencil &&
             !(src_props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))) {
            if (!can_scale_depth(source, from, destination, to))
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            const VkResult opened = open_depth_scale(adapter);
            if (opened != VK_SUCCESS)
                return opened;
            scale_depth = true;
        }
        if (depth_stencil)
            linear = false;
    }

    const VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    PFN_vkBeginCommandBuffer begin = (PFN_vkBeginCommandBuffer)proc(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end = (PFN_vkEndCommandBuffer)proc(device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier = (PFN_vkCmdPipelineBarrier)proc(device, "vkCmdPipelineBarrier");
    PFN_vkCmdCopyImage copy_image = (PFN_vkCmdCopyImage)proc(device, "vkCmdCopyImage");
    PFN_vkCmdBlitImage blit_image = (PFN_vkCmdBlitImage)proc(device, "vkCmdBlitImage");
    if (!begin || !end || !barrier || !copy_image || (!scale_depth && !blit_image))
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool same = source == destination;
    const VkImageLayout src_layout = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkImageLayout dst_layout = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageSubresourceRange src_range = {source->aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    const VkImageSubresourceRange dst_range = {destination->aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    const VkImageLayout src_restore = source->layout;
    const VkImageLayout dst_restore = destination->layout == VK_IMAGE_LAYOUT_UNDEFINED ? dst_layout : destination->layout;
    VkImageMemoryBarrier before[2] = {
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = source->access,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | (same ? VK_ACCESS_TRANSFER_WRITE_BIT : 0),
         .oldLayout = source->layout, .newLayout = src_layout,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = source->backing.image, .subresourceRange = src_range},
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = destination->access,
         .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .oldLayout = destination->layout, .newLayout = dst_layout,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = destination->backing.image, .subresourceRange = dst_range},
    };
    VkImageMemoryBarrier after[2] = {
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .oldLayout = src_layout, .newLayout = same ? dst_restore : src_restore,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = source->backing.image, .subresourceRange = src_range},
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .oldLayout = dst_layout, .newLayout = dst_restore,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = destination->backing.image, .subresourceRange = dst_range},
    };
    /* An undefined source has no content worth keeping across the copy. */
    const bool restore_source = !same && src_restore != VK_IMAGE_LAYOUT_UNDEFINED && src_restore != src_layout;
    const bool restore_destination = dst_restore != dst_layout;
    const VkPipelineStageFlags wait_stages = (source->stages ? source->stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) |
                                             (destination->stages ? destination->stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);

    const VkImageSubresourceLayers src_layers = {source->aspects, from->level, from->volume ? 0 : from->layer,
        from->volume ? 1 : from->layers};
    const VkImageSubresourceLayers dst_layers = {destination->aspects, to->level, to->volume ? 0 : to->layer,
        to->volume ? 1 : to->layers};

    /* R78: recorded into the draw batch when one is open (each copy was a submit
     * and wait, ~5 ms with batched work queued ahead of it). */
    const VkCommandBuffer batch = pokopia_vk_batch_command_hook ? pokopia_vk_batch_command_hook() : VK_NULL_HANDLE;
    VkCommandBuffer command = batch;
    VkResult result = VK_SUCCESS;
    if (!batch) {
        result = pokopia_vk_command_buffer_open(adapter, &command);
        if (result != VK_SUCCESS)
            return result;
        const VkCommandBufferBeginInfo info = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        result = begin(command, &info);
    }
    if (result == VK_SUCCESS) {
        barrier(command, wait_stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, same ? 1 : 2,
                same ? &before[1] : before);
        if (scale_depth) {
            record_depth_scale(adapter->depth_scale, command, source, from, destination, to);
        } else if (copy) {
            const VkImageCopy region = {
                .srcSubresource = src_layers, .srcOffset = from->offset,
                .dstSubresource = dst_layers, .dstOffset = to->offset, .extent = from->extent,
            };
            copy_image(command, source->backing.image, src_layout, destination->backing.image, dst_layout, 1, &region);
        } else {
            const VkImageBlit region = {
                .srcSubresource = src_layers,
                .srcOffsets = {from->offset, {from->offset.x + (int32_t)from->extent.width,
                    from->offset.y + (int32_t)from->extent.height, from->offset.z + (int32_t)from->extent.depth}},
                .dstSubresource = dst_layers,
                .dstOffsets = {to->offset, {to->offset.x + (int32_t)to->extent.width,
                    to->offset.y + (int32_t)to->extent.height, to->offset.z + (int32_t)to->extent.depth}},
            };
            blit_image(command, source->backing.image, src_layout, destination->backing.image, dst_layout, 1, &region,
                       linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        }
        VkImageMemoryBarrier restore[2];
        uint32_t restores = 0;
        if (restore_source)
            restore[restores++] = after[0];
        if (restore_destination)
            restore[restores++] = after[1];
        if (restores)
            barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                    restores, restore);
        if (!batch)
            result = end(command);
    }
    bool retired = true;
    if (result == VK_SUCCESS && !batch)
        result = pokopia_vk_submit_wait(adapter, command, &retired);
    if (retired && !batch)
        pokopia_vk_command_buffer_close(adapter, command);
    if (result == VK_SUCCESS) {
        if (!same) {
            source->layout = restore_source ? src_restore : src_layout;
            source->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
            source->access = 0;
        }
        destination->layout = dst_restore;
        destination->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        destination->access = VK_ACCESS_TRANSFER_WRITE_BIT;
        /* Only a successful transfer replaces guest content and invalidates
         * any previous sampled feedback copy of the destination. */
        destination->host_written = true;
        ++destination->draw_writes;
        destination->render_serial = ++adapter->render_serial;
    }
    return result;
}

static PFN_vkGetInstanceProcAddr open_loader(PokopiaVkAdapter *adapter)
{
#ifdef _WIN32
    HMODULE loader = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    adapter->loader = loader;
    return loader ? (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr") : NULL;
#else
    (void)adapter;
    return vkGetInstanceProcAddr;
#endif
}

void pokopia_vk_close(PokopiaVkAdapter *adapter)
{
    if (adapter->device && adapter->wait_idle && adapter->wait_idle(adapter->device) == VK_SUCCESS) {
        close_depth_scale(adapter->device, adapter->depth_scale);
        adapter->depth_scale = NULL;
        pokopia_vk_texture_close(adapter, &adapter->feedback_snapshot);
        if (adapter->neutral_cube.backing.image)
            pokopia_vk_texture_close(adapter, &adapter->neutral_cube);
    }
    if (adapter->guest_commands)
        adapter->destroy_command_pool(adapter->device, adapter->guest_commands, NULL);
#ifdef _WIN32
    close_image(adapter, &adapter->output);
#else
    if (adapter->present.device)
        pokopia_present_close(&adapter->present);
#endif
    if (adapter->device && adapter->destroy_device)
        adapter->destroy_device(adapter->device, NULL);
#ifndef _WIN32
    if (adapter->surface)
        vkDestroySurfaceKHR(adapter->instance, adapter->surface, NULL);
#endif
    if (adapter->instance && adapter->destroy_instance)
        adapter->destroy_instance(adapter->instance, NULL);
#ifdef _WIN32
    if (adapter->loader)
        FreeLibrary((HMODULE)adapter->loader);
#endif
    free(adapter->depth_scale); /* host record only if the device failed to idle */
    *adapter = (PokopiaVkAdapter){0};
}

static bool graphics_family(PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queues, VkPhysicalDevice physical,
                            uint32_t *family)
{
    uint32_t count = 0;
    get_queues(physical, &count, NULL);
    VkQueueFamilyProperties *queues = calloc(count, sizeof *queues);
    if (!queues)
        return false;
    get_queues(physical, &count, queues);
    const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    bool found = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (queues[i].queueCount && (queues[i].queueFlags & required) == required) {
            *family = i;
            found = true;
            break;
        }
    }
    free(queues);
    return found;
}

static bool select_device(PokopiaVkAdapter *adapter, PFN_vkGetInstanceProcAddr proc)
{
    VkInstance instance = adapter->instance;
    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)proc(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties properties =
        (PFN_vkGetPhysicalDeviceProperties)proc(instance, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties queues =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)proc(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties memory =
        (PFN_vkGetPhysicalDeviceMemoryProperties)proc(instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceFeatures features =
        (PFN_vkGetPhysicalDeviceFeatures)proc(instance, "vkGetPhysicalDeviceFeatures");
    if (!enumerate || !properties || !queues || !memory || !features)
        return false;

    uint32_t count = 0;
    if (enumerate(instance, &count, NULL) != VK_SUCCESS || !count)
        return false;
    VkPhysicalDevice *devices = calloc(count, sizeof *devices);
    if (!devices)
        return false;
    VkResult result = enumerate(instance, &count, devices);
    int score = 0;
    if (result == VK_SUCCESS || result == VK_INCOMPLETE) {
        for (uint32_t i = 0; i < count; ++i) {
            VkPhysicalDeviceProperties caps;
            uint32_t family;
            properties(devices[i], &caps);
            if (caps.apiVersion < VK_API_VERSION_1_3 || caps.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
                !graphics_family(queues, devices[i], &family))
                continue;
            int candidate_score = caps.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
            if (candidate_score > score) {
                score = candidate_score;
                adapter->physical = devices[i];
                adapter->family = family;
                adapter->properties = caps;
            }
        }
    }
    free(devices);
    if (!adapter->physical)
        return false;
    memory(adapter->physical, &adapter->memory);
    VkPhysicalDeviceFeatures available;
    features(adapter->physical, &available);
    adapter->features.robustBufferAccess = available.robustBufferAccess;
    adapter->features.drawIndirectFirstInstance = available.drawIndirectFirstInstance;
    adapter->features.independentBlend = available.independentBlend;
    adapter->features.imageCubeArray = available.imageCubeArray;
    adapter->features.samplerAnisotropy = available.samplerAnisotropy;
    adapter->features.shaderFloat64 = available.shaderFloat64;
    adapter->features.vertexPipelineStoresAndAtomics = available.vertexPipelineStoresAndAtomics;
    adapter->features.fragmentStoresAndAtomics = available.fragmentStoresAndAtomics;
    adapter->features.shaderStorageImageWriteWithoutFormat = available.shaderStorageImageWriteWithoutFormat;
    adapter->features.shaderStorageImageReadWithoutFormat = available.shaderStorageImageReadWithoutFormat;
    adapter->features.shaderImageGatherExtended = available.shaderImageGatherExtended;
    adapter->features.textureCompressionBC = available.textureCompressionBC;
    adapter->features.textureCompressionETC2 = available.textureCompressionETC2;
    adapter->features.textureCompressionASTC_LDR = available.textureCompressionASTC_LDR;
    /* Lossless frame generation's shaders (lsfg_glue.cpp) write storage images of any format */
    adapter->features.shaderStorageImageExtendedFormats = available.shaderStorageImageExtendedFormats;
    adapter->features.shaderStorageImageWriteWithoutFormat = available.shaderStorageImageWriteWithoutFormat;
    return true;
}

/* 1.5.0: the device has what Lossless frame generation's shaders need (lsfg_glue.cpp); NULL when it has, else the
 * first missing feature. Set by pokopia_vk_open. */
const char *pokopia_vk_lsfg_missing = "a Vulkan device";

bool pokopia_vk_open(PokopiaVkAdapter *adapter, FILE *log)
{
    if (adapter->device)
        return true;
    adapter->log = log;
#if !defined(_WIN32) && !defined(__PROSPERO__)
    /* The bundled WSI otherwise holds the first flip until the next present.
     * Set this before swapchain probing caches the presentation mode. */
    if (setenv("ORBIS_WSI_NO_DEFER", "1", 1) != 0) {
        fputs("FAIL could not select immediate Orbis VideoOut\n", log);
        fflush(log);
        return false;
    }
#endif
    PFN_vkGetInstanceProcAddr proc = open_loader(adapter);
    const char *failed = "Vulkan loader";
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    if (!proc)
        goto fail;
#ifdef _WIN32
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)proc(NULL, "vkCreateInstance");
    if (!create_instance)
        goto fail;
#else
    /* The Orbis loader records this instance for its exported Vulkan thunks. */
    PFN_vkCreateInstance create_instance = vkCreateInstance;
#endif
    const VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Pokemon Legends Z-A PS5",
        .apiVersion = VK_API_VERSION_1_3,
    };
#if defined(__PROSPERO__)
    const char *instance_extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME };
    /* R78: guest memory imported for vertex and index reads (live_draw_generic.inc). */
    /* the optional ones are added once the driver's features are known */
    const char *device_extensions[4] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME };
#elif !defined(_WIN32)
    const char *instance_extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME };
    const char *device_extensions[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
#endif
    const VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
#ifndef _WIN32
        .enabledExtensionCount = sizeof instance_extensions / sizeof instance_extensions[0],
        .ppEnabledExtensionNames = instance_extensions,
#endif
    };
    failed = "Vulkan instance";
    result = create_instance(&instance_info, NULL, &adapter->instance);
    if (result != VK_SUCCESS)
        goto fail;
    adapter->destroy_instance = (PFN_vkDestroyInstance)proc(adapter->instance, "vkDestroyInstance");
#ifndef _WIN32
    failed = "Orbis VideoOut surface";
    result = pokopia_present_surface(adapter->instance, &adapter->surface);
    if (result != VK_SUCCESS)
        goto fail;
#endif

    failed = "Vulkan 1.3 graphics and compute adapter";
    result = VK_ERROR_FEATURE_NOT_PRESENT;
    if (!select_device(adapter, proc))
        goto fail;
    adapter->image_format_properties = (PFN_vkGetPhysicalDeviceImageFormatProperties2)
        proc(adapter->instance, "vkGetPhysicalDeviceImageFormatProperties2");
    adapter->format_properties = (PFN_vkGetPhysicalDeviceFormatProperties)
        proc(adapter->instance, "vkGetPhysicalDeviceFormatProperties");
    PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)proc(adapter->instance, "vkCreateDevice");
    adapter->get_device_proc = (PFN_vkGetDeviceProcAddr)proc(adapter->instance, "vkGetDeviceProcAddr");
    adapter->destroy_device = (PFN_vkDestroyDevice)proc(adapter->instance, "vkDestroyDevice");
    if (!create_device || !adapter->get_device_proc || !adapter->destroy_device)
        goto fail;

    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = adapter->family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    VkPhysicalDeviceRobustness2FeaturesEXT enabled_robustness2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
    };
    uint32_t device_extension_count = 0;
#if defined(__PROSPERO__)
    device_extension_count = 2;
#elif !defined(_WIN32)
    device_extension_count = sizeof device_extensions / sizeof device_extensions[0];
#endif
#if defined(__PROSPERO__)
    bool have_robustness2 = false;
    {
        PFN_vkEnumerateDeviceExtensionProperties enumerate =
            (PFN_vkEnumerateDeviceExtensionProperties)proc(adapter->instance, "vkEnumerateDeviceExtensionProperties");
        uint32_t count = 0;
        if (enumerate && enumerate(adapter->physical, NULL, &count, NULL) == VK_SUCCESS && count) {
            VkExtensionProperties *list = calloc(count, sizeof *list);
            if (list && enumerate(adapter->physical, NULL, &count, list) == VK_SUCCESS)
                for (uint32_t i = 0; i < count; ++i)
                    if (!strcmp(list[i].extensionName, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME))
                        have_robustness2 = true;
            free(list);
        }
    }
#endif
    VkPhysicalDeviceVulkan13Features enabled_13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
    };
    VkPhysicalDeviceVulkan12Features enabled_12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &enabled_13,
    };
    VkPhysicalDeviceVulkan11Features enabled_11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &enabled_12,
    };
#ifdef __PROSPERO__
    VkPhysicalDeviceTransformFeedbackFeaturesEXT feedback = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT,
    };
#endif
    PFN_vkGetPhysicalDeviceFeatures2 features2 =
        (PFN_vkGetPhysicalDeviceFeatures2)proc(adapter->instance, "vkGetPhysicalDeviceFeatures2");
    if (features2) {
        VkPhysicalDeviceRobustness2FeaturesEXT available_robustness2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
        };
        VkPhysicalDeviceTransformFeedbackFeaturesEXT xfb = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT,
#if defined(__PROSPERO__)
            .pNext = have_robustness2 ? &available_robustness2 : NULL,
#endif
        };
        VkPhysicalDeviceVulkan13Features available_13 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &xfb,
        };
        VkPhysicalDeviceVulkan12Features available_12 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &available_13,
        };
        VkPhysicalDeviceVulkan11Features available_11 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &available_12,
        };
        VkPhysicalDeviceFeatures2 available = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &available_11,
        };
        features2(adapter->physical, &available);
        {
            VkPhysicalDeviceVulkan13Properties subgroup = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES,
            };
            VkPhysicalDeviceSubgroupProperties wave = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, .pNext = &subgroup,
            };
            VkPhysicalDeviceTransformFeedbackPropertiesEXT limits = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT, .pNext = &wave,
            };
            VkPhysicalDeviceProperties2 props = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &limits,
            };
            PFN_vkGetPhysicalDeviceProperties2 properties2 =
                (PFN_vkGetPhysicalDeviceProperties2)proc(adapter->instance, "vkGetPhysicalDeviceProperties2");
            if (properties2)
                properties2(adapter->physical, &props);
            if (available_13.subgroupSizeControl && subgroup.minSubgroupSize <= 32 &&
                subgroup.maxSubgroupSize >= 32 && (subgroup.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT)) {
                enabled_13.subgroupSizeControl = VK_TRUE;
                adapter->compute_subgroup_32 = true;
            }
            if (log)
                fprintf(log, "Compute subgroup default=%u range=%u..%u visibility32=%u\n", wave.subgroupSize,
                        subgroup.minSubgroupSize, subgroup.maxSubgroupSize, adapter->compute_subgroup_32);
#ifdef __PROSPERO__
            if (xfb.transformFeedback && limits.maxTransformFeedbackBuffers >= 3 &&
                limits.maxTransformFeedbackStreamDataSize >= 20 && limits.maxTransformFeedbackBufferDataSize >= 12 &&
                limits.maxTransformFeedbackBufferDataStride >= 12 && limits.maxTransformFeedbackBufferSize) {
                feedback.transformFeedback = VK_TRUE;
                enabled_13.pNext = &feedback;
                adapter->max_feedback_bytes = limits.maxTransformFeedbackBufferSize;
            }
#endif
            if (log) fprintf(log, "XFB device feature=%u geometryStreams=%u buffers=%u maxBytes=%llu maxStride=%u"
                    " streamBytes=%u bufferBytes=%u draw=%u vertexStores=%u\n", xfb.transformFeedback,
                    xfb.geometryStreams, limits.maxTransformFeedbackBuffers,
                    (unsigned long long)limits.maxTransformFeedbackBufferSize,
                    limits.maxTransformFeedbackBufferDataStride, limits.maxTransformFeedbackStreamDataSize,
                    limits.maxTransformFeedbackBufferDataSize, limits.transformFeedbackDraw,
                    adapter->features.vertexPipelineStoresAndAtomics);
        }
        /* Lossless frame generation (lsfg_glue.cpp): 16-bit floats and null descriptors only, no robust access */
        enabled_12.shaderFloat16 = available_12.shaderFloat16;
#if defined(__PROSPERO__)
        if (have_robustness2 && available_robustness2.nullDescriptor) {
            enabled_robustness2.nullDescriptor = VK_TRUE;
            enabled_robustness2.pNext = enabled_13.pNext;
            enabled_13.pNext = &enabled_robustness2;
            device_extensions[device_extension_count++] = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
        }
        pokopia_vk_lsfg_missing = !enabled_12.shaderFloat16 ? "shaderFloat16" :
            !adapter->features.shaderStorageImageExtendedFormats ? "shaderStorageImageExtendedFormats" :
            !adapter->features.shaderStorageImageWriteWithoutFormat ? "shaderStorageImageWriteWithoutFormat" :
            !enabled_robustness2.nullDescriptor ? "nullDescriptor" : NULL;
#endif
        enabled_13.dynamicRendering = available_13.dynamicRendering;
        enabled_13.synchronization2 = available_13.synchronization2;
        enabled_13.pipelineCreationCacheControl = available_13.pipelineCreationCacheControl;
        adapter->pipeline_cache_control = enabled_13.pipelineCreationCacheControl != 0;
        enabled_12.timelineSemaphore = available_12.timelineSemaphore;
        enabled_12.samplerFilterMinmax = available_12.samplerFilterMinmax;
        adapter->sampler_minmax = enabled_12.samplerFilterMinmax != 0;
        enabled_11.shaderDrawParameters = available_11.shaderDrawParameters;
        /* The LUT vertex stages write Layer and their fragment stages read it
         * using the SPIR-V Geometry capability. Neither needs a geometry stage. */
        if (available_12.shaderOutputLayer && available.features.geometryShader && enabled_11.shaderDrawParameters &&
            adapter->properties.limits.maxFramebufferLayers >= 32) {
            enabled_12.shaderOutputLayer = VK_TRUE;
            adapter->features.geometryShader = VK_TRUE;
            adapter->layered_volume_rendering = true;
        }
    }
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &enabled_11,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .pEnabledFeatures = &adapter->features,
#ifndef _WIN32
        .enabledExtensionCount = device_extension_count,
        .ppEnabledExtensionNames = device_extensions,
#endif
    };
#ifdef __PROSPERO__
    if (feedback.transformFeedback) {
        device_extensions[device_extension_count] = VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME;
        device_info.enabledExtensionCount = device_extension_count + 1;
    }
#endif
    failed = "Vulkan logical device";
    result = create_device(adapter->physical, &device_info, NULL, &adapter->device);
#ifdef __PROSPERO__
    if (result != VK_SUCCESS && feedback.transformFeedback) {
        /* Keep ordinary rendering available on drivers without the optional device extension. */
        if (enabled_13.pNext == &feedback)
            enabled_13.pNext = NULL;
        enabled_robustness2.pNext = NULL;
        feedback.transformFeedback = VK_FALSE;
        device_info.enabledExtensionCount = device_extension_count;
        result = create_device(adapter->physical, &device_info, NULL, &adapter->device);
    }
#endif
    if (result != VK_SUCCESS)
        goto fail;
    PFN_vkGetDeviceProcAddr dproc = adapter->get_device_proc;
    VkDevice device = adapter->device;
#ifdef __PROSPERO__
    if (feedback.transformFeedback) {
        adapter->bind_feedback = (PFN_vkCmdBindTransformFeedbackBuffersEXT)dproc(device, "vkCmdBindTransformFeedbackBuffersEXT");
        adapter->begin_feedback = (PFN_vkCmdBeginTransformFeedbackEXT)dproc(device, "vkCmdBeginTransformFeedbackEXT");
        adapter->end_feedback = (PFN_vkCmdEndTransformFeedbackEXT)dproc(device, "vkCmdEndTransformFeedbackEXT");
    }
    if (!adapter->bind_feedback || !adapter->begin_feedback || !adapter->end_feedback)
        adapter->max_feedback_bytes = 0;
    if (log)
        fprintf(log, "XFB native enabled=%d\n", !!adapter->max_feedback_bytes);
#endif
    PFN_vkGetDeviceQueue get_queue = (PFN_vkGetDeviceQueue)dproc(device, "vkGetDeviceQueue");
    adapter->wait_idle = (PFN_vkDeviceWaitIdle)dproc(device, "vkDeviceWaitIdle");
    adapter->create_command_pool = (PFN_vkCreateCommandPool)dproc(device, "vkCreateCommandPool");
    adapter->destroy_command_pool = (PFN_vkDestroyCommandPool)dproc(device, "vkDestroyCommandPool");
    failed = "Vulkan queue functions";
    result = VK_ERROR_INITIALIZATION_FAILED;
    if (!get_queue || !adapter->wait_idle || !adapter->create_command_pool || !adapter->destroy_command_pool)
        goto fail;
    get_queue(device, adapter->family, 0, &adapter->queue);
    if (!adapter->queue)
        goto fail;
#ifdef _WIN32
    failed = "desktop offscreen output";
    result = create_output_image(adapter);
    if (result != VK_SUCCESS)
        goto fail;
    fprintf(log, "Desktop offscreen Vulkan output %ux%u\n", graphics_extent.width, graphics_extent.height);
#else
    failed = "Orbis VideoOut swapchain";
    result = pokopia_present_open(&adapter->present, adapter->physical, device, adapter->family,
                                  adapter->queue, adapter->surface, VK_FORMAT_R8G8B8A8_UNORM,
                                  graphics_extent, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (result != VK_SUCCESS)
        goto fail;
    {
        /* the refresh the display was opened at: 119.88 Hz switches a 60 Hz TV picture (a blank second at launch) */
        extern uint32_t pokopia_present_refresh_mhz;
        fprintf(log, "Pokopia backend VideoOut %ux%u at %.3f Hz, %u images\n", adapter->present.extent.width,
                adapter->present.extent.height, pokopia_present_refresh_mhz / 1000.0, adapter->present.image_count);
    }
#endif

    const uint32_t version = adapter->properties.apiVersion;
#ifndef _WIN32
    pokopia_telemetry_set_gpu(adapter->properties.deviceName, adapter->properties.vendorID, adapter->properties.deviceID);
#endif
    fprintf(log, "Vulkan adapter %s API %u.%u.%u queue-family=%u ASTC=%u BC=%u\n",
            adapter->properties.deviceName, VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version),
            VK_API_VERSION_PATCH(version), adapter->family, adapter->features.textureCompressionASTC_LDR,
            adapter->features.textureCompressionBC);
    for (uint32_t i = 0; i < adapter->memory.memoryHeapCount; ++i) {
        const VkMemoryHeap *heap = &adapter->memory.memoryHeaps[i];
        fprintf(log, "Vulkan heap %u size=%" PRIu64 " bytes flags=%#x\n", i, heap->size, heap->flags);
    }
#ifdef POKOPIA_VK_MEMORY_TRACE
    for (uint32_t i = 0; i < adapter->memory.memoryTypeCount; ++i) {
        const VkMemoryType *type = &adapter->memory.memoryTypes[i];
        fprintf(log, "Vulkan memory type %u heap=%u flags=%#x\n", i, type->heapIndex, type->propertyFlags);
    }
#endif
    fflush(log);
    return true;

fail:
    fprintf(log, "FAIL %s (%d)\n", failed, result);
    fflush(log);
    pokopia_vk_close(adapter);
    return false;
}

VkImageView pokopia_vk_texture_swizzle_view(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture,
                                            VkFormat view_format, const uint8_t swizzle[4])
{
    const VkImageViewType type = texture ? texture->sample_view_type : VK_IMAGE_VIEW_TYPE_2D;
    return pokopia_vk_texture_typed_view(adapter, texture, view_format, swizzle, type, VK_IMAGE_ASPECT_COLOR_BIT);
}

/* R73: also a view of another type, such as a one-layer 2D array view of a 2D
 * texture bound where the shader declares a 2D array. */
VkImageView pokopia_vk_texture_typed_view(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture,
                                          VkFormat view_format, const uint8_t swizzle[4], VkImageViewType view_type,
                                          VkImageAspectFlags aspect)
{
    enum { SLOTS = sizeof texture->swizzle_views / sizeof texture->swizzle_views[0] };
    if (!adapter || !texture || !texture->backing.image || texture->deferred ||
        !(texture->aspects & aspect) || (aspect & (aspect - 1)) || swizzle[0] > 5 || swizzle[1] > 5 ||
        swizzle[2] > 5 || swizzle[3] > 5 || (unsigned)view_type > 6)
        return VK_NULL_HANDLE;
    if (view_type == VK_IMAGE_VIEW_TYPE_CUBE &&
        (texture->array_layers != 6 || texture->extent.width != texture->extent.height))
        return VK_NULL_HANDLE;
    const VkFormat format = view_format == VK_FORMAT_UNDEFINED ? texture->format : view_format;
    if (format != texture->format && format != texture->sample_alias_format)
        return VK_NULL_HANDLE;
    const uint64_t key = ((uint64_t)(uint32_t)format << 32) | ((uint64_t)swizzle[0] << 24) |
                         ((uint64_t)swizzle[1] << 16) | ((uint64_t)swizzle[2] << 8) | swizzle[3] | (1ull << 31) |
                         ((uint64_t)view_type << 28) | ((uint64_t)aspect << 12);
    size_t slot = 0;
    for (; slot < SLOTS && texture->swizzle_views[slot].view; ++slot)
        if (texture->swizzle_views[slot].key == key)
            return texture->swizzle_views[slot].view;
    if (slot == SLOTS)
        return VK_NULL_HANDLE;
    PFN_vkCreateImageView create_view = (PFN_vkCreateImageView)
        adapter->get_device_proc(adapter->device, "vkCreateImageView");
    if (!create_view)
        return VK_NULL_HANDLE;
    /* NVN TextureSwizzle ZERO..A is VkComponentSwizzle ZERO..A minus one. */
    const VkImageViewUsageCreateInfo usage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    const VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &usage,
        .image = texture->backing.image, .viewType = view_type, .format = format,
        .components = {(VkComponentSwizzle)(swizzle[0] + 1), (VkComponentSwizzle)(swizzle[1] + 1),
                       (VkComponentSwizzle)(swizzle[2] + 1), (VkComponentSwizzle)(swizzle[3] + 1)},
        .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
    };
    VkImageView view = VK_NULL_HANDLE;
    if (create_view(adapter->device, &info, NULL, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    texture->swizzle_views[slot].key = key;
    texture->swizzle_views[slot].view = view;
    static unsigned views_logged;
    if (adapter->log && views_logged < 16) {
        ++views_logged;
        fprintf(adapter->log, "NVN swizzled view %ux%u format=%d aspect=%u swizzle=%u%u%u%u\n", texture->extent.width,
                texture->extent.height, (int)format, aspect, swizzle[0], swizzle[1], swizzle[2], swizzle[3]);
        fflush(adapter->log);
    }
    return view;
}

VkResult pokopia_vk_texture_snapshot(PokopiaVkAdapter *adapter, PokopiaVkTexture *source,
                                     const NvnFrontTextureConfig *config, PokopiaVkTexture **snapshot)
{
    return pokopia_vk_texture_snapshot_into(adapter, source, config, snapshot, NULL);
}

VkResult pokopia_vk_texture_snapshot_into(PokopiaVkAdapter *adapter, PokopiaVkTexture *source,
                                          const NvnFrontTextureConfig *config, PokopiaVkTexture **snapshot,
                                          VkCommandBuffer *batch)
{
    enum { MAX_LEVELS = 16, TARGET_3D = 2 };
    if (!adapter || !source || !config || !snapshot || !source->backing.image || source->deferred ||
        !config->levels || config->levels > MAX_LEVELS)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const uint32_t levels = nvn_guest_texture_levels(config);
    if (!source->feedback_copy) {
        PokopiaVkTexture *copy = calloc(1, sizeof *copy);
        if (!copy)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        const VkResult opened = pokopia_vk_texture_open(adapter, config, copy);
        if (opened != VK_SUCCESS || copy->format != source->format || copy->aspects != source->aspects ||
            copy->array_layers != source->array_layers || copy->extent.width != source->extent.width ||
            copy->extent.height != source->extent.height) {
            if (opened == VK_SUCCESS)
                pokopia_vk_texture_close(adapter, copy);
            free(copy);
            return opened != VK_SUCCESS ? opened : VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        source->feedback_copy = copy;
        if (adapter->log) {
            fprintf(adapter->log, "NVN feedback copy %ux%u format=%d levels=%u layers=%u\n", source->extent.width,
                    source->extent.height, (int)source->format, levels, source->array_layers);
            fflush(adapter->log);
        }
    }
    PokopiaVkTexture *destination = source->feedback_copy;
    *snapshot = destination;
    /* Nothing written yet: the draw path gives an undefined texture a neutral value. */
    if (source->layout == VK_IMAGE_LAYOUT_UNDEFINED)
        return VK_SUCCESS;

    const VkDevice device = adapter->device;
    PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    PFN_vkBeginCommandBuffer begin = (PFN_vkBeginCommandBuffer)proc(device, "vkBeginCommandBuffer");
    PFN_vkEndCommandBuffer end = (PFN_vkEndCommandBuffer)proc(device, "vkEndCommandBuffer");
    PFN_vkCmdPipelineBarrier barrier = (PFN_vkCmdPipelineBarrier)proc(device, "vkCmdPipelineBarrier");
    PFN_vkCmdCopyImage copy_image = (PFN_vkCmdCopyImage)proc(device, "vkCmdCopyImage");
    if (!begin || !end || !barrier || !copy_image)
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool volume = config->target == TARGET_3D;
    VkImageCopy regions[MAX_LEVELS];
    for (uint32_t level = 0; level < levels; ++level) {
        const uint32_t width = source->extent.width >> level, height = source->extent.height >> level;
        const uint32_t depth = volume ? config->depth >> level : 1;
        const VkImageSubresourceLayers layers = {source->aspects, level, 0, volume ? 1 : source->array_layers};
        regions[level] = (VkImageCopy){
            .srcSubresource = layers, .dstSubresource = layers,
            .extent = {width ? width : 1, height ? height : 1, depth ? depth : 1},
        };
    }
    const VkImageSubresourceRange range = {source->aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    const VkImageMemoryBarrier before[2] = {
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = source->access,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .oldLayout = source->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = source->backing.image, .subresourceRange = range},
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = destination->access,
         .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = destination->backing.image, .subresourceRange = range},
    };
    const VkImageMemoryBarrier restore = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = source->access,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .newLayout = source->layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = source->backing.image, .subresourceRange = range,
    };
    const VkPipelineStageFlags wait_stages = (source->stages ? source->stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) |
                                             (destination->stages ? destination->stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);

    /* Read only now: opening the copy above may have flushed the batch. */
    const VkCommandBuffer into = batch ? *batch : VK_NULL_HANDLE;
    if (into) {
        /* R75: recorded into the open draw batch, in order with its draws. */
        barrier(into, wait_stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, before);
        copy_image(into, source->backing.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination->backing.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, regions);
        if (source->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
            barrier(into, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
                    1, &restore);
        /* Restore the layout but track the transfer read for the next barrier. */
        source->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        source->access = VK_ACCESS_TRANSFER_READ_BIT;
        destination->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        destination->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        destination->access = VK_ACCESS_TRANSFER_WRITE_BIT;
        destination->render_serial = source->render_serial;
        return VK_SUCCESS;
    }
    VkCommandBuffer command;
    VkResult result = pokopia_vk_command_buffer_open(adapter, &command);
    if (result != VK_SUCCESS)
        return result;
    const VkCommandBufferBeginInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    result = begin(command, &info);
    if (result == VK_SUCCESS) {
        barrier(command, wait_stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, before);
        copy_image(command, source->backing.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination->backing.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, regions);
        if (source->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
            barrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
                    1, &restore);
        result = end(command);
    }
    bool retired = true;
    if (result == VK_SUCCESS)
        result = pokopia_vk_submit_wait(adapter, command, &retired);
    if (retired)
        pokopia_vk_command_buffer_close(adapter, command);
    if (result == VK_SUCCESS) {
        source->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        source->access = VK_ACCESS_TRANSFER_READ_BIT;
        destination->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        destination->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        destination->access = VK_ACCESS_TRANSFER_WRITE_BIT;
        destination->render_serial = source->render_serial;
    }
    return result;
}


/* R73: debug readback of one mip level and layer of a texture to a raw file:
 * "PDMP", u32 width, height, VkFormat, texel bytes, then the rows. Depth
 * formats dump their depth aspect. Leaves the texture in TRANSFER_SRC. */
static uint32_t dump_texel_bytes(VkFormat format, VkImageAspectFlags *aspect)
{
    *aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    switch ((int)format) {
    case 9: case 13: return 1;
    case 70: case 76: return 2;
    case 16: case 37: case 43: case 44: case 50: case 64: case 83: case 100: case 122: case 98: return 4;
    case 91: case 97: case 103: return 8;
    case 109: return 16;
    case 124: *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 2;
    case 126: case 129: case 130: *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 4;
    /* R82: block-compressed formats dump raw 4x4 blocks (bytes per block). */
    case 131: case 132: case 133: case 134: case 139: case 140: return 8;
    case 135: case 136: case 137: case 138: case 141: case 142: case 143: case 144: case 145: case 146: return 16;
    default: return color_texel_bytes(format);   /* Z-A's added colour formats */
    }
}

VkResult pokopia_vk_texture_dump(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture, uint32_t level,
                                 uint32_t layer, const char *path)
{
    VkImageAspectFlags aspect;
    const uint32_t texel = texture ? dump_texel_bytes(texture->format, &aspect) : 0;
    if (!adapter || !texture || !texture->backing.image || texture->deferred || !texel)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    uint32_t width = texture->extent.width >> level, height = texture->extent.height >> level;
    width = width ? width : 1;
    height = height ? height : 1;
    const VkDevice device = adapter->device;
    const PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
#define LOAD(name) PFN_vk##name name = (PFN_vk##name)proc(device, "vk" #name); if (!name) return VK_ERROR_INITIALIZATION_FAILED;
    LOAD(CreateBuffer) LOAD(DestroyBuffer) LOAD(GetBufferMemoryRequirements) LOAD(AllocateMemory) LOAD(FreeMemory)
    LOAD(BindBufferMemory) LOAD(MapMemory) LOAD(UnmapMemory) LOAD(BeginCommandBuffer) LOAD(EndCommandBuffer)
    LOAD(CmdPipelineBarrier) LOAD(CmdCopyImageToBuffer)
#undef LOAD
    const bool blocks = texture->format >= 131 && texture->format <= 146;
    const VkDeviceSize bytes = blocks ? (VkDeviceSize)((width + 3) / 4) * ((height + 3) / 4) * texel
                                      : (VkDeviceSize)width * height * texel;
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult result = CreateBuffer(device, &buffer_info, NULL, &buffer);
    if (result != VK_SUCCESS)
        return result;
    VkMemoryRequirements needs;
    GetBufferMemoryRequirements(device, buffer, &needs);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < adapter->memory.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((needs.memoryTypeBits & (1u << i)) &&
            (adapter->memory.memoryTypes[i].propertyFlags &
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            type = i;
    const VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = type,
    };
    result = type == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT : AllocateMemory(device, &alloc, NULL, &memory);
    if (result == VK_SUCCESS)
        result = BindBufferMemory(device, buffer, memory, 0);
    VkCommandBuffer command = VK_NULL_HANDLE;
    if (result == VK_SUCCESS)
        result = pokopia_vk_command_buffer_open(adapter, &command);
    bool retired = true;
    if (result == VK_SUCCESS) {
        const VkCommandBufferBeginInfo begin = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        result = BeginCommandBuffer(command, &begin);
        if (result == VK_SUCCESS) {
            const VkImageMemoryBarrier to_source = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = texture->access, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = texture->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = texture->backing.image,
                .subresourceRange = {texture->aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
            };
            CmdPipelineBarrier(command, texture->stages ? texture->stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_source);
            const VkBufferImageCopy region = {
                .imageSubresource = {aspect, level, layer, 1}, .imageExtent = {width, height, 1},
            };
            CmdCopyImageToBuffer(command, texture->backing.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                                 &region);
            result = EndCommandBuffer(command);
        }
        if (result == VK_SUCCESS)
            result = pokopia_vk_submit_wait(adapter, command, &retired);
        if (retired)
            pokopia_vk_command_buffer_close(adapter, command);
    }
    if (result == VK_SUCCESS) {
        texture->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        texture->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        texture->access = VK_ACCESS_TRANSFER_READ_BIT;
        void *mapped = NULL;
        result = MapMemory(device, memory, 0, bytes, 0, &mapped);
        if (result == VK_SUCCESS) {
            char temp[512];
            snprintf(temp, sizeof temp, "%s.tmp", path);
            FILE *file = fopen(temp, "wb");
            if (file) {
                const uint32_t header[4] = {width, height, (uint32_t)texture->format, texel};
                fwrite("PDMP", 1, 4, file);
                fwrite(header, sizeof header, 1, file);
                fwrite(mapped, 1, (size_t)bytes, file);
                fclose(file);
                rename(temp, path);
            } else {
                result = VK_ERROR_INITIALIZATION_FAILED;
            }
            UnmapMemory(device, memory);
        }
    }
    if (retired) {
        if (memory)
            FreeMemory(device, memory, NULL);
        DestroyBuffer(device, buffer, NULL);
    }
    return result;
}

uint32_t pokopia_vk_texture_texel_bytes(const PokopiaVkTexture *texture)
{
    VkImageAspectFlags aspect;
    if (!texture || (texture->format >= 131 && texture->format <= 146))
        return 0;
    const uint32_t texel = dump_texel_bytes(texture->format, &aspect);
    return aspect == VK_IMAGE_ASPECT_COLOR_BIT ? texel : 0;
}

VkResult pokopia_vk_texture_read_region(PokopiaVkAdapter *adapter, PokopiaVkTexture *texture, uint32_t level,
                                        uint32_t layer, uint32_t layers, VkOffset2D offset, VkExtent2D extent,
                                        uint8_t *destination, size_t row_stride, size_t image_stride)
{
    const uint32_t texel = pokopia_vk_texture_texel_bytes(texture);
    if (!adapter || !texture || !texture->backing.image || texture->deferred || !texel || !destination ||
        !extent.width || !extent.height || !layers || row_stride < (size_t)extent.width * texel ||
        (layers > 1 && image_stride < row_stride * (extent.height - 1) + (size_t)extent.width * texel))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    /* Never rendered or uploaded: nothing newer than the guest bytes. */
    if (texture->layout == VK_IMAGE_LAYOUT_UNDEFINED)
        return VK_SUCCESS;
    const VkDevice device = adapter->device;
    const PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
#define LOAD(name) PFN_vk##name name = (PFN_vk##name)proc(device, "vk" #name); if (!name) return VK_ERROR_INITIALIZATION_FAILED;
    LOAD(CreateBuffer) LOAD(DestroyBuffer) LOAD(GetBufferMemoryRequirements) LOAD(AllocateMemory) LOAD(FreeMemory)
    LOAD(BindBufferMemory) LOAD(MapMemory) LOAD(UnmapMemory) LOAD(BeginCommandBuffer) LOAD(EndCommandBuffer)
    LOAD(CmdPipelineBarrier) LOAD(CmdCopyImageToBuffer)
#undef LOAD
    const size_t packed_row = (size_t)extent.width * texel, packed_layer = packed_row * extent.height;
    const VkDeviceSize bytes = (VkDeviceSize)packed_layer * layers;
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult result = CreateBuffer(device, &buffer_info, NULL, &buffer);
    if (result != VK_SUCCESS)
        return result;
    VkMemoryRequirements needs;
    GetBufferMemoryRequirements(device, buffer, &needs);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < adapter->memory.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((needs.memoryTypeBits & (1u << i)) &&
            (adapter->memory.memoryTypes[i].propertyFlags &
             (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            type = i;
    const VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = type,
    };
    result = type == UINT32_MAX ? VK_ERROR_FEATURE_NOT_PRESENT
                                : pokopia_vk_ledger_allocate(AllocateMemory, device, &alloc, &memory, VK_LEDGER_DOWNLOAD);
    if (result == VK_SUCCESS)
        result = BindBufferMemory(device, buffer, memory, 0);
    VkCommandBuffer command = VK_NULL_HANDLE;
    if (result == VK_SUCCESS)
        result = pokopia_vk_command_buffer_open(adapter, &command);
    bool retired = true;
    if (result == VK_SUCCESS) {
        const VkCommandBufferBeginInfo begin = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        result = BeginCommandBuffer(command, &begin);
        if (result == VK_SUCCESS) {
            const VkImageMemoryBarrier to_source = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = texture->access, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = texture->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = texture->backing.image,
                .subresourceRange = {texture->aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
            };
            CmdPipelineBarrier(command, texture->stages ? texture->stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_source);
            const VkBufferImageCopy region = {
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, layers},
                .imageOffset = {offset.x, offset.y, 0}, .imageExtent = {extent.width, extent.height, 1},
            };
            CmdCopyImageToBuffer(command, texture->backing.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                                 &region);
            const VkBufferMemoryBarrier host = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = buffer, .size = VK_WHOLE_SIZE,
            };
            CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1,
                               &host, 0, NULL);
            result = EndCommandBuffer(command);
        }
        if (result == VK_SUCCESS)
            result = pokopia_vk_submit_wait(adapter, command, &retired);
        if (retired)
            pokopia_vk_command_buffer_close(adapter, command);
    }
    if (result == VK_SUCCESS) {
        texture->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        texture->stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
        texture->access = VK_ACCESS_TRANSFER_READ_BIT;
        void *mapped = NULL;
        result = MapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        if (result == VK_SUCCESS) {
            for (uint32_t l = 0; l < layers; ++l)
                for (uint32_t row = 0; row < extent.height; ++row)
                    memcpy(destination + l * image_stride + row * row_stride,
                           (const uint8_t *)mapped + l * packed_layer + row * packed_row, packed_row);
            UnmapMemory(device, memory);
        }
    }
    if (retired) {
        if (memory)
            pokopia_vk_ledger_free(FreeMemory, device, memory);
        DestroyBuffer(device, buffer, NULL);
    }
    return result;
}
