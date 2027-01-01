/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZA_PIPELINE_CACHE_H
#define ZA_PIPELINE_CACHE_H
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* The in-memory draw cache owns the actual pipelines. Save the driver's
 * compilation cache locally so first use on a later launch can reuse code.
 * No application or shader-pack data goes into the file header. */
#ifndef ZA_CACHE_PATH
#define ZA_CACHE_PATH "/data/pokemon-za/graphics-v1.cache"
#endif
/* Filled by playing the port and shipped with the store title, for a console that has none of its own yet. */
#ifndef ZA_CACHE_SHIPPED
#define ZA_CACHE_SHIPPED "/app0/port/graphics-v1.cache"
#endif
enum { ZA_CACHE_LIMIT = 64u * 1024 * 1024 };
typedef struct {
    VkDevice device;
    VkPipelineCache cache;
    PFN_vkGetPipelineCacheData get;
    PFN_vkDestroyPipelineCache destroy;
    size_t bytes;
    uint64_t builds;
    pthread_t writer;
    bool started;
    atomic_bool busy;
} ZaPipelineCache;

static uint64_t za_checksum(const void *data, size_t bytes)
{
    uint64_t h = UINT64_C(14695981039346656037);
    const uint8_t *p = data;
    for (; bytes >= 8; p += 8, bytes -= 8) {
        uint64_t word;
        memcpy(&word, p, sizeof word);
        h = (h ^ word) * UINT64_C(1099511628211);
    }
    while (bytes--)
        h = (h ^ *p++) * UINT64_C(1099511628211);
    return h;
}

static void *za_cache_read(const char *path, const VkPhysicalDeviceProperties *device, size_t *size)
{
    *size = 0;
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    uint64_t header[2];
    void *data = NULL;
    VkPipelineCacheHeaderVersionOne id;
    if (fread(header, sizeof header, 1, file) == 1 &&
        header[0] > sizeof id && header[0] <= ZA_CACHE_LIMIT &&
        (data = malloc((size_t)header[0])) && fread(data, (size_t)header[0], 1, file) == 1 &&
        fgetc(file) == EOF && !ferror(file) && za_checksum(data, (size_t)header[0]) == header[1]) {
        memcpy(&id, data, sizeof id);
        if (id.headerSize == sizeof id && id.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
            id.vendorID == device->vendorID && id.deviceID == device->deviceID &&
            !memcmp(id.pipelineCacheUUID, device->pipelineCacheUUID, VK_UUID_SIZE))
            *size = (size_t)header[0];
    }
    fclose(file);
    if (*size)
        return data;
    free(data);
    return NULL;
}

static void za_cache_open(ZaPipelineCache *s, PokopiaVkAdapter *adapter)
{
    const PFN_vkGetDeviceProcAddr proc = adapter->get_device_proc;
    s->device = adapter->device;
    PFN_vkCreatePipelineCache create = (PFN_vkCreatePipelineCache)proc(s->device, "vkCreatePipelineCache");
    s->get = (PFN_vkGetPipelineCacheData)proc(s->device, "vkGetPipelineCacheData");
    s->destroy = (PFN_vkDestroyPipelineCache)proc(s->device, "vkDestroyPipelineCache");
    if (!create || !s->get || !s->destroy)
        return;
    void *data = za_cache_read(ZA_CACHE_PATH, &adapter->properties, &s->bytes);
    if (!data)
        data = za_cache_read(ZA_CACHE_SHIPPED, &adapter->properties, &s->bytes);
    /* Leave flags zero. Vulkan synchronizes access by the compiler and
     * GetPipelineCacheData on the writer thread. */
    VkPipelineCacheCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                       .pInitialData = data, .initialDataSize = s->bytes};
    VkResult result = create(s->device, &info, NULL, &s->cache);
    free(data);
    if (result != VK_SUCCESS && s->bytes) {
        info.pInitialData = NULL;
        info.initialDataSize = s->bytes = 0;
        result = create(s->device, &info, NULL, &s->cache);
    }
    if (result != VK_SUCCESS)
        s->cache = VK_NULL_HANDLE;
    adapter->pipelines = s->cache;
    if (adapter->log)
        fprintf(adapter->log, "Local pipeline cache result=%d loaded=%zu\n", (int)result, s->bytes);
}

static void *za_cache_save(void *opaque)
{
    ZaPipelineCache *s = opaque;
    size_t bytes = 0;
    void *data = NULL;
    if (s->get(s->device, s->cache, &bytes, NULL) == VK_SUCCESS && bytes > s->bytes &&
        bytes > sizeof(VkPipelineCacheHeaderVersionOne) && bytes <= ZA_CACHE_LIMIT &&
        (data = malloc(bytes)) && s->get(s->device, s->cache, &bytes, data) == VK_SUCCESS && bytes > s->bytes) {
        const uint64_t header[] = {bytes, za_checksum(data, bytes)};
        FILE *out = fopen(ZA_CACHE_PATH ".tmp", "wb");
        if (out) {
            bool ok = fwrite(header, sizeof header, 1, out) == 1 && fwrite(data, bytes, 1, out) == 1;
            if (!fclose(out) && ok && !rename(ZA_CACHE_PATH ".tmp", ZA_CACHE_PATH))
                s->bytes = bytes;
            else
                remove(ZA_CACHE_PATH ".tmp");
        }
    }
    free(data);
    atomic_store_explicit(&s->busy, false, memory_order_release);
    return NULL;
}

/* Called only by the replay worker at its five-second stats boundary. */
static void za_cache_tick(ZaPipelineCache *s, const PokopiaVkAdapter *adapter)
{
    if (!s->cache || atomic_load_explicit(&s->busy, memory_order_acquire))
        return;
    if (s->started) {
        pthread_join(s->writer, NULL);
        s->started = false;
    }
    if (adapter->pipeline_builds == s->builds)
        return;
    if (adapter->log)
        fprintf(adapter->log, "Local pipeline cache saved=%zu builds=%" PRIu64 "\n",
                s->bytes, adapter->pipeline_builds);
    atomic_store_explicit(&s->busy, true, memory_order_release);
    if (!pthread_create(&s->writer, NULL, za_cache_save, s)) {
        s->started = true;
        s->builds = adapter->pipeline_builds;
    } else {
        atomic_store_explicit(&s->busy, false, memory_order_release);
    }
}

static void za_cache_close(ZaPipelineCache *s)
{
    if (s->started)
        pthread_join(s->writer, NULL);
    if (s->cache)
        s->destroy(s->device, s->cache, NULL);
    *s = (ZaPipelineCache){0};
}
#endif
