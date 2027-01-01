/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "nvn_replay.h"
#include "nvn_guest_layout.h"
#include "vk_program.h"
#include "vk_flush.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

static void note_skip(const char *text);

/* R62: set by the loader's pinned draw callback when it skipped a draw as
 * unsupported (VK_ERROR_FORMAT_NOT_SUPPORTED), so run_draw() can retry it on
 * the general path. Replay runs under the loader's kernel lock. */
bool nvn_replay_draw_unsupported;

typedef struct {
    uint64_t source, destination;
    size_t size;
} Copy;

typedef struct {
    uint64_t address;
    size_t size;
} BufferRange;

typedef struct {
    uint64_t address;
    void *native;
    float rgba[4];
    uint32_t mask;
    VkRect2D area;
    uint32_t level, layer, layers; /* layers > 0: whole subresource clear */
} Clear;

typedef struct {
    uint64_t address;
    void *native;
    VkRect2D area;
    VkImageAspectFlags aspects;
    VkClearDepthStencilValue value;
    uint32_t level, layer;
} DepthClear;

/* R75: the world binds compute storage slot 2 and up; NVN allows 16 per stage. */
enum { TEXTURE_SLOTS = 32, UNIFORM_BUFFERS = 16, COMPUTE_STORAGE_SLOTS = 16 };
enum { STENCIL_VALUE_MASK, STENCIL_WRITE_MASK, STENCIL_REFERENCE, STENCIL_VALUE_COUNT };

/* R61: what the general draw path keeps beyond the pinned path's snapshot. */
enum { GENERIC_UNIFORM_SLOTS = 14,   /* Z-A: uniform slots up to 13 (c[16]) */ GENERIC_VERTEX_TEXTURES = TEXTURE_SLOTS, GENERIC_STREAM_SLOTS = POKOPIA_GENERIC_STREAMS, GENERIC_ATTRIBUTE_SLOTS = POKOPIA_GENERIC_ATTRIBUTES };

/* Only state values decoded by the front end, never guest pointers. A
 * zero mask is a real setter and must be distinguishable from no setter. */
typedef struct { uint8_t blend_mask, unsupported; } PassColor;
typedef struct { uint8_t test, write, func; } PassDepth;
typedef struct {
    uint8_t target, src_rgb, dst_rgb, src_alpha, dst_alpha, rgb_equation, alpha_equation;
} PassBlend;

typedef struct {
    PassColor color;
    PassDepth depth;
    uint32_t masks;
    bool color_set, depth_set, masks_set, alpha_to_coverage;
    uint8_t blend_set;
    PassBlend blend[8];
} PassRaster;

typedef struct {
    uint64_t target, depth_target, program[2], texture_pool, sampler_pool;
    uint64_t fragment_textures[TEXTURE_SLOTS];
    uint64_t fragment_images[8];
    uint8_t fragment_image_mask;
    BufferRange vertex, index, uniform[2];
    uint64_t indirect; /* GPU address of one indexed command, or zero for a direct draw */
    BufferRange feedback[3];
    PokopiaLiveDraw state;
    bool generic;
    uint8_t nvn_topology, index_size, attribute_count;
    uint32_t cull, depth_func;
    uint64_t vertex_textures[GENERIC_VERTEX_TEXTURES];
    BufferRange graphics_storage[2][COMPUTE_STORAGE_SLOTS];
    BufferRange uniforms[2][GENERIC_UNIFORM_SLOTS], streams[GENERIC_STREAM_SLOTS];
    NvnFrontVertexAttribInfo attributes[GENERIC_ATTRIBUTE_SLOTS];
    NvnFrontVertexStreamInfo stream_info[GENERIC_STREAM_SLOTS];
    /* R63: multiple render targets. target is color0; more_targets[i] is color(i+1).
     * target_count 0 means a single target (the pinned recorder leaves it 0). */
    uint64_t more_targets[7];
    uint8_t target_count;
    uint32_t depth_level, depth_layer;
    uint8_t target_layers[8]; /* R64: array layer per colour target */
    uint8_t target_levels[8]; /* R73: mip level per colour target */
    uint8_t blend_mask;
    bool depth_bias; /* R73: polygon offset on filled polygons */
    float depth_bias_values[2];
    uint32_t color_write_masks;
    bool unsupported_color, alpha_to_coverage;
    /* Only populated on the execution copy. Other slots retain their own
     * blend factors when the caller subsequently changes slot zero. */
    PassBlend more_blends[7];
} Draw;

typedef struct {
    uint64_t program, texture_pool, texture_handles[2];
    BufferRange uniform, storage[2];
    uint32_t groups[3];
    /* R73: general dispatch: every compute binding, in NVN slot order. */
    bool generic;
    uint64_t sampler_pool, textures[TEXTURE_SLOTS], images[8]; /* 1.3.2: all 32 texture slots */
    BufferRange uniforms[UNIFORM_BUFFERS], ssbo[COMPUTE_STORAGE_SLOTS];
} ComputeDispatch;

typedef struct {
    uint64_t address;
    void *native;
    bool wait;
} Sync;

typedef struct {
    uint64_t counter, timestamp;
} CounterReport;

/* nvnCommandBufferCopyTextureToTexture: the guest objects and the natives they
 * had at record time (rechecked at submit), plus the resolved copy. */
typedef struct {
    uint64_t source, destination;
    void *source_native, *destination_native;
    NvnReplayTextureCopy copy;
} TextureCopy;

/* R96: nvnCommandBufferCopyTextureToBuffer, with the copy strides current at
 * record time (nvnCommandBufferSetCopyRowStride / SetCopyImageStride). */
typedef struct {
    uint64_t texture, buffer, row_stride, image_stride;
    void *native;
    NvnReplayTextureCopySide side;
} TextureBufferCopy;

/* A recorded secondary buffer may be shared by multiple passes. Preserve the
 * actual setters in the operation stream, including setter-only lists. Both
 * CallCommands and CopyCommands already inline this stream in order. */
typedef struct {
    uint64_t colors[8], depth;
    uint32_t depth_level, depth_layer;
    uint8_t count, layers[8], levels[8];
    bool unsupported;
} PassTargets;

typedef struct {
    BufferRange range;
    uint32_t stage, slot;
} UniformBinding;

/* This setter is frequent. Keep the full 64-bit handle, but omit trailing
 * alignment padding from its packed operation. Zero is an explicit unbind. */
typedef struct {
    uint64_t handle;
    uint8_t stage, slot;
} TextureBinding;
enum { TEXTURE_BINDING_BYTES = offsetof(TextureBinding, slot) + 1 };
_Static_assert(TEXTURE_SLOTS <= 32, "texture slot mask must fit in 32 bits");

typedef struct {
    PassRaster raster;
    uint64_t fragment_images[8];
    uint8_t fragment_image_mask;
    PassTargets targets;
    float viewport[4], depth_range[2];
    int32_t scissor[4];
    bool targets_set, viewport_set, depth_range_set, scissor_set;
    unsigned draws, bound, rebound, with_depth;
    BufferRange uniforms[NVN_SHADER_COMPUTE + 1][UNIFORM_BUFFERS];
    uint32_t uniform_mask[NVN_SHADER_COMPUTE + 1];
    uint64_t textures[NVN_SHADER_COMPUTE + 1][TEXTURE_SLOTS];
    uint32_t texture_mask[NVN_SHADER_COMPUTE + 1];
    uint64_t texture_pool, sampler_pool;
} PassState;

typedef enum {
    OP_COPY, OP_CLEAR, OP_DEPTH_CLEAR, OP_DRAW, OP_DISPATCH, OP_SYNC, OP_TIMESTAMP, OP_COPY_TEXTURE,
    OP_COPY_TO_BUFFER, OP_TARGETS, OP_VIEWPORT, OP_SCISSOR,
    OP_PASS_IMAGE, OP_PASS_COLOR, OP_PASS_MASK, OP_PASS_BLEND, OP_PASS_DEPTH, OP_PASS_COVERAGE, OP_DEPTH_RANGE, OP_UNIFORM,
    OP_TEXTURE_POOL, OP_SAMPLER_POOL, OP_TEXTURE_HANDLE, OP_PACKED_DRAW,
} OperationKind;

typedef struct {
    OperationKind kind;
    union {
        Copy copy;
        Clear clear;
        DepthClear depth_clear;
        Draw draw;
        ComputeDispatch dispatch;
        Sync sync;
        uint64_t timestamp_address;
        TextureCopy copy_texture;
        TextureBufferCopy copy_to_buffer;
        TextureBinding image;
        PassColor color;
        uint8_t coverage;
        uint32_t masks;
        PassBlend blend;
        PassDepth depth;
        PassTargets targets;
        UniformBinding binding;
        uint64_t pool;
        float viewport[4], depth_range[2];
        int32_t scissor[4];
    } data;
} Operation;

enum {
    COLOR_TARGETS = 8, VERTEX_BUFFERS = NVN_FRONT_MAX_VERTEX_STREAMS,
    PROGRAM_STAGES = NVN_SHADER_COMPUTE + 1,
};

typedef struct Recording {
    struct Recording *next;
    BufferRange xfb_outputs[4];
    uint64_t xfb_control;
    bool xfb_active, xfb_discard, xfb_written;
    bool recorded_feedback; /* persists across BeginTransformFeedback calls */
    bool recorded_skinned_mesh;
    uint64_t encoder, device;
    uint64_t home; /* first guest control-memory address of this recording */
    uint64_t targets[COLOR_TARGETS];
    uint32_t depth_level, depth_layer;
    bool invalid_depth_view;
    uint32_t target_layers[COLOR_TARGETS];
    uint32_t target_levels[COLOR_TARGETS]; /* R73 */
    uint64_t depth_target, texture_pool, sampler_pool;
    BufferRange scratch;
    uint64_t program[PROGRAM_STAGES];
    uint64_t textures[PROGRAM_STAGES][TEXTURE_SLOTS];
    uint32_t textures_bound[PROGRAM_STAGES];
    BufferRange vertex[VERTEX_BUFFERS], uniform[PROGRAM_STAGES][UNIFORM_BUFFERS];
    BufferRange compute_storage[COMPUTE_STORAGE_SLOTS];
    BufferRange graphics_storage[2][COMPUTE_STORAGE_SLOTS];
    uint16_t graphics_storage_bound[2]; /* an explicit unbind must override inherited state */
    uint64_t fragment_images[8];
    uint8_t fragment_image_mask;
    uint64_t compute_images[8]; /* R73: BindImage handles for the compute stage */
    NvnFrontVertexAttribInfo attributes[NVN_FRONT_MAX_VERTEX_ATTRIBS];
    NvnFrontVertexStreamInfo streams[NVN_FRONT_MAX_VERTEX_STREAMS];
    uint32_t attribute_count, stream_count;
    float viewport[4], depth_range[2];
    int32_t scissor[4];
    bool viewport_set, scissor_set;
    uint32_t color_write_mask, cull, front_face, polygon_mode;
    uint32_t color_write_masks, blend_mask; /* R63: all eight targets */
    uint32_t raster_bound;
    uint32_t patch_size, depth_func;
    uint64_t copy_row_stride, copy_image_stride; /* R96 */
    NvnFrontBlendInfo blend;
    bool blend_bound;
    float polygon_offset[3];
    NvnFrontStencilInfo stencil_faces[2];
    uint8_t stencil[STENCIL_VALUE_COUNT][2];
    bool blend_enable, depth_test, depth_write, stencil_test;
    bool unsupported_color, unsupported_polygon, unsupported_multisample;
    bool polygon_offset_fill; /* R73 */
    uint32_t target_count;
    /* R65: operations are kept as the same compact byte stream a recorded list
     * uses (kind byte, optional alignment padding, payload) instead of an array of
     * full-size Operation unions (~1.7 KiB each, even for a fence). At
     * EndRecording the stream becomes the list without another copy. R64
     * stopped when one long recording failed to double that array. */
    uint8_t *stream;
    size_t count, used, capacity, last_size;
    bool aligned_draws;
    bool command_segment;
    bool shared; /* inside nvn_replay_record_shared */
    const void *thread; /* a spare: who recorded with it last */
} Recording;

typedef struct RecordedList {
    struct RecordedList *next, *hash_next, *home_next;
    struct RecordedList **pprev; /* Z-A: the link pointing here, for O(1) removal */
    uint64_t device, handle;
    uint64_t home; /* guest control memory it was recorded to, 0 once that is reused */
    size_t count;
    /* R63: bytes held and the last submit, for the bounded list cache. */
    size_t bytes;
    uint64_t last_use;
    /* R65: owned stream handed over from the recording. */
    uint8_t *operations;
    uint16_t uses; /* references from other command lists, saturates at REUSE_THRESHOLD */
    bool scene_list : 1; /* recorded during a large burst between queue submits */
    bool feedback_list : 1; /* directly records skinning, not a flattened caller */
    bool skinned_mesh : 1; /* indexed draw consuming the three output streams */
    bool overwritten : 1; /* a later recording reused its guest control memory */
    bool aligned_draws; /* stream contains a native, unpacked Draw */
    unsigned pinned; /* R76: executing; never evicted or freed meanwhile */
    size_t capacity, used; /* allocated and initialized operation bytes */
} RecordedList;

/* R78: operation streams are recycled. Each recording grew its stream from
 * 16 KiB by realloc and each evicted list freed it: ~11% of the game thread's
 * host time went to the allocator. */
enum { STREAM_POOL = 64, STREAM_POOL_BYTES = 48u << 20 };
static struct {
    uint8_t *data;
    size_t capacity;
} stream_pool[STREAM_POOL];
static unsigned stream_pool_count;
static size_t stream_pool_bytes;

static void stream_release(uint8_t *data, size_t capacity)
{
    if (!data)
        return;
    if (stream_pool_count < STREAM_POOL && capacity >= 16384 && stream_pool_bytes + capacity <= STREAM_POOL_BYTES) {
        stream_pool[stream_pool_count].data = data;
        stream_pool[stream_pool_count++].capacity = capacity;
        stream_pool_bytes += capacity;
        return;
    }
    free(data);
}

/* Out of host heap: the pooled streams are idle memory; give it all back. */
static void stream_pool_drain(void)
{
    while (stream_pool_count) {
        --stream_pool_count;
        free(stream_pool[stream_pool_count].data);
    }
    stream_pool_bytes = 0;
}

static uint8_t *stream_take(size_t need, size_t *capacity)
{
    unsigned best = stream_pool_count;
    for (unsigned i = 0; i < stream_pool_count; ++i)
        if (stream_pool[i].capacity >= need && (best == stream_pool_count || stream_pool[i].capacity > stream_pool[best].capacity))
            best = i;
    if (best == stream_pool_count)
        return NULL;
    uint8_t *data = stream_pool[best].data;
    *capacity = stream_pool[best].capacity;
    stream_pool_bytes -= *capacity;
    stream_pool[best] = stream_pool[--stream_pool_count];
    return data;
}

static size_t operation_payload_size(OperationKind kind)
{
    static const size_t sizes[] = {
        [OP_COPY] = sizeof(Copy),
        [OP_CLEAR] = sizeof(Clear),
        [OP_DEPTH_CLEAR] = sizeof(DepthClear),
        [OP_DRAW] = sizeof(Draw),
        [OP_DISPATCH] = sizeof(ComputeDispatch),
        [OP_SYNC] = sizeof(Sync),
        [OP_TIMESTAMP] = sizeof(uint64_t),
        [OP_COPY_TEXTURE] = sizeof(TextureCopy),
        [OP_COPY_TO_BUFFER] = sizeof(TextureBufferCopy),
        [OP_TARGETS] = sizeof(PassTargets),
        [OP_VIEWPORT] = sizeof(float[4]),
        [OP_SCISSOR] = sizeof(int32_t[4]),
        [OP_PASS_IMAGE] = TEXTURE_BINDING_BYTES,
        [OP_PASS_COLOR] = sizeof(PassColor),
        [OP_PASS_MASK] = sizeof(uint32_t),
        [OP_PASS_BLEND] = sizeof(PassBlend),
        [OP_PASS_DEPTH] = sizeof(PassDepth),
        [OP_PASS_COVERAGE] = sizeof(uint8_t),
        [OP_DEPTH_RANGE] = sizeof(float[2]),
        [OP_UNIFORM] = sizeof(UniformBinding),
        [OP_TEXTURE_POOL] = sizeof(uint64_t),
        [OP_SAMPLER_POOL] = sizeof(uint64_t),
        [OP_TEXTURE_HANDLE] = TEXTURE_BINDING_BYTES,
    };
    return (unsigned)kind < sizeof sizes / sizeof sizes[0] ? sizes[kind] : 0;
}

_Static_assert(OP_PACKED_DRAW <= UINT8_MAX, "recorded operation kind must fit in one byte");

/* Only draws need aligned payloads. The replay reads those directly and keeps
 * the smaller command types packed. malloc and realloc align the stream base. */
static size_t operation_data_offset(size_t kind_offset, OperationKind kind)
{
    const size_t start = kind_offset + 1;
    const size_t mask = _Alignof(Draw) - 1;
    return kind == OP_DRAW ? (start + mask) & ~mask : start;
}

typedef enum {
    HOT_OTHER,
    HOT_DRAW_BASE_VERTEX,
    HOT_BIND_VERTEX,
    HOT_BIND_UNIFORM,
    HOT_BIND_TEXTURE,
    HOT_BIND_PROGRAM,
    HOT_BIND_ATTRIB_STATE,
    HOT_BIND_STREAM_STATE,
    HOT_DRAW_INSTANCED,
    HOT_CALL_COMMANDS,
    HOT_TILED_CACHE,
    HOT_NO_EFFECT, /* only takes 8 bytes of command memory */
    HOT_DRAW_ARRAYS_INSTANCED,
    HOT_DRAW_INDIRECT,
    HOT_BIND_COLOR,
    HOT_BIND_CHANNEL_MASK,
    HOT_BIND_POLYGON,
    HOT_BIND_DEPTH_STENCIL,
    HOT_BIND_MULTISAMPLE,
    HOT_BIND_BLEND,
    HOT_STENCIL_VALUE_MASK,
    HOT_STENCIL_MASK,
    HOT_STENCIL_REF,
    HOT_DEPTH_BOUNDS,
    HOT_RASTERIZER_DISCARD,
    HOT_REPORT_COUNTER,
} HotReplayCommand;

/* A raster state in one word: encoders on several threads bind them at once, and a draw must not take half of one and
 * half of another. Zero: never bound. */
typedef union {
    uint64_t word;
    struct { uint64_t bound : 1, blend_mask : 8, unsupported : 1; } color;
    struct { uint64_t bound : 1, masks : 32; } channels;
    struct { uint64_t bound : 1, cull : 2, front_face : 1, mode : 2, offset_fill : 1; } polygon;
    struct { uint64_t bound : 1, test : 1, write : 1, stencil : 1, func : 4, front : 16, back : 16; } depth;
    struct {
        uint64_t bound : 1, src_rgb : 7, dst_rgb : 7, src_alpha : 7, dst_alpha : 7, rgb_equation : 3, alpha_equation : 3;
    } blend;
} RasterWord;
_Static_assert(sizeof(RasterWord) == 8, "read and written whole");
enum { RASTER_COLOR, RASTER_CHANNELS, RASTER_POLYGON, RASTER_DEPTH, RASTER_BLEND, RASTER_WORDS };

static uint64_t pack_stencil(NvnFrontStencilInfo face)
{
    return (face.func & 15) | (face.fail & 15) << 4 | (face.depth_fail & 15) << 8 | (face.depth_pass & 15) << 12;
}

static NvnFrontStencilInfo unpack_stencil(uint32_t word)
{
    return (NvnFrontStencilInfo){ .func = word & 15, .fail = word >> 4 & 15, .depth_fail = word >> 8 & 15,
                                  .depth_pass = word >> 12 & 15 };
}

/* Keep the original handle range, then continue outside the 39-bit guest
 * address space. These are opaque 64-bit tokens, never guest pointers. */
#define FIRST_LIST_HANDLE UINT64_C(0x7f10000000)
#define LEGACY_LIST_END   UINT64_C(0x7f20000000)
#define EXTENDED_LIST_BASE UINT64_C(0x8000000000)
enum { LIST_BUCKETS = 1u << 18, HANDLE_HISTORY = 1u << 20 };
enum { RETIRED_UNKNOWN, RETIRED_EMPTY, RETIRED_OPS, RETIRED_FINALIZED };

enum { XFB_HISTORY = 128, XFB_SAMPLES = 48 };
typedef struct {
    uint64_t device;
    BufferRange range;
    char vs[17];
    uint32_t slot, count;
} XfbProbe;
typedef struct {
    char producer[17], consumer[17];
    uint32_t slot, input, stride;
} XfbMatch;

/* Z-A submits the emitter camera constants and depth texture in a separate
 * list before the simulations. Preserve compute descriptors on the execution
 * thread only. Queue changes, failed jobs and explicit unbinds discard them. */
typedef struct {
    uint64_t device, queue;
    BufferRange uniforms[UNIFORM_BUFFERS];
    uint64_t textures[TEXTURE_SLOTS];
    uint32_t uniform_mask, texture_mask;
} ComputeBindings;

static void restore_compute_bindings(PassState *pass, const ComputeBindings *saved,
                                     uint64_t device, uint64_t queue)
{
    if (saved->device != device || saved->queue != queue)
        return;
    const unsigned stage = NVN_SHADER_COMPUTE;
    pass->uniform_mask[stage] = saved->uniform_mask;
    pass->texture_mask[stage] = saved->texture_mask;
    memcpy(pass->uniforms[stage], saved->uniforms, sizeof saved->uniforms);
    memcpy(pass->textures[stage], saved->textures, sizeof saved->textures);
}

static void save_compute_bindings(ComputeBindings *saved, const PassState *pass,
                                  uint64_t device, uint64_t queue)
{
    const unsigned stage = NVN_SHADER_COMPUTE;
    saved->device = device;
    saved->queue = queue;
    saved->uniform_mask = pass->uniform_mask[stage];
    saved->texture_mask = pass->texture_mask[stage];
    memcpy(saved->uniforms, pass->uniforms[stage], sizeof saved->uniforms);
    memcpy(saved->textures, pass->textures[stage], sizeof saved->textures);
}

typedef struct {
    size_t remaining, reuse, scene, feedback, meshes, live;
    uint64_t age;
} ListTrim;

struct NvnReplay {
    ListTrim trim;
    ComputeBindings executed_compute;
    XfbProbe xfb_history[XFB_HISTORY];
    XfbMatch xfb_samples[XFB_SAMPLES];
    char xfb_writers[XFB_SAMPLES][17];
    unsigned xfb_next, xfb_used, xfb_sample_count, xfb_writer_count, xfb_events;
    NvnReplayConfig config;
    Recording *recordings;
    /* The three encoders open hundreds of short lists per frame. */
    Recording *spare_recordings[8];
    unsigned spare_count;
    RecordedList *lists;
    NvnReplayMemoryRequest memory_request;
    uint64_t next_handle;
    /* Diagnostic only. Two bits per recently issued handle, independent of the list cache. */
    uint8_t retired_handles[HANDLE_HISTORY / 4];
    uint64_t miss_counts[6], oldest_miss[6];
    /* R63: NVN command handles are plain memory the game reuses without ever
     * calling nvnDeviceFinalizeCommandHandle, so every recorded list was kept
     * forever. R62 stopped at EndRecording once that leak (and the bigger R61
     * draw records) exhausted the heap. Lists are now evicted least recently
     * submitted first once they hold more than LIST_CACHE_BYTES. */
    size_t list_bytes, list_count;
    uint64_t bootstrap_end; /* handles that predate the first submit */
    uint64_t submit_begin;
    unsigned scene_remaining;
    uint64_t use_clock;
    RecordedList *tail;    /* Z-A: oldest end of the chain (lists are added at the head) */
    /* Z-A: render targets, viewport and scissor last bound on the device. The game records draws in secondary
     * command buffers that bind none of them and calls those from a buffer that has; a draw recorded without
     * them takes these. */
    struct {
        bool targets_valid, viewport_valid, scissor_valid;
        uint64_t device, targets[COLOR_TARGETS], depth_target;
        uint32_t depth_level, depth_layer;
        uint32_t target_layers[COLOR_TARGETS], target_levels[COLOR_TARGETS], target_count;
        float viewport[4], depth_range[2];
        int32_t scissor[4];
        uint64_t raster[RASTER_WORDS]; /* RasterWord; the first four in the order of Recording.raster_bound's bits */
        uint64_t blend_device;
        uint64_t fragment_images[8];
        uint8_t fragment_image_mask;
        BufferRange graphics_storage[2][COMPUTE_STORAGE_SLOTS];
        BufferRange uniform[NVN_SHADER_COMPUTE][UNIFORM_BUFFERS];   /* graphics stages */
        uint64_t texture_pool, sampler_pool, textures[NVN_SHADER_COMPUTE][TEXTURE_SLOTS];
    } inherit;
    /* Only live handles occupy chains. The 2 MiB index stays fixed across
     * evictions even when a session issues tens of millions of handles. */
    RecordedList *by_handle[LIST_BUCKETS];
    /* The same lists by guest control-memory address, until it is reused. */
    RecordedList *by_home[LIST_BUCKETS];
};

enum { LIST_CACHE_BYTES = 192u * 1024 * 1024, LIST_CACHE_KEEP = 64 };
const char *nvn_replay_boundary_reason;
uint64_t nvn_replay_lists_evicted, nvn_replay_evicted_submits;
size_t nvn_replay_cached_lists, nvn_replay_cached_list_bytes;

NvnReplay *nvn_replay_create(const NvnReplayConfig *config)
{
    if (!config || !config->front || !config->read_guest || !config->write_guest ||
        !config->copy || !config->clear || !config->draw || !config->sync || !config->finish)
        return NULL;
    NvnReplay *replay = calloc(1, sizeof *replay);
    if (replay) {
        replay->config = *config;
        replay->next_handle = FIRST_LIST_HANDLE;
    }
    return replay;
}

static void remove_recording(Recording **link)
{
    Recording *recording = *link;
    *link = recording->next;
    stream_release(recording->stream, recording->capacity);
    free(recording);
}

/* A recording is several KB plus its operation stream. Give it back to the thread that used it last: its core still
 * has both in its cache, where another core would have to fetch every line. */
static const void *this_thread(void)
{
    static _Thread_local char tag;
    return &tag;
}

static Recording *take_spare(NvnReplay *replay)
{
    if (!replay->spare_count)
        return NULL;
    const void *const thread = this_thread();
    unsigned at = replay->spare_count - 1;
    for (unsigned i = 0; i < replay->spare_count; ++i)
        if (replay->spare_recordings[i]->thread == thread)
            at = i;
    Recording *recording = replay->spare_recordings[at];
    replay->spare_recordings[at] = replay->spare_recordings[--replay->spare_count];
    uint8_t *const stream = recording->stream;
    const size_t capacity = recording->capacity;
    memset(recording, 0, sizeof *recording);
    recording->stream = stream;
    recording->capacity = capacity;
    return recording;
}

static void keep_spare(NvnReplay *replay, Recording *recording)
{
    if (replay->spare_count < sizeof replay->spare_recordings / sizeof *replay->spare_recordings) {
        recording->thread = this_thread();
        replay->spare_recordings[replay->spare_count++] = recording;
        return;
    }
    stream_release(recording->stream, recording->capacity);
    free(recording);
}

static bool issued_list_handle(const NvnReplay *replay, uint64_t handle)
{
    return !(handle & 7) && handle < replay->next_handle &&
           ((handle >= FIRST_LIST_HANDLE && handle < LEGACY_LIST_END) || handle >= EXTENDED_LIST_BASE);
}

/* Count subsequently issued handles, excluding the gap between token ranges. */
static uint64_t handle_sequence(uint64_t handle)
{
    return (handle - FIRST_LIST_HANDLE - (handle >= EXTENDED_LIST_BASE ?
            EXTENDED_LIST_BASE - LEGACY_LIST_END : 0)) / 8;
}

static void mark_retired(NvnReplay *replay, uint64_t handle, unsigned reason)
{
    if (!issued_list_handle(replay, handle))
        return;
    const uint64_t index = handle_sequence(handle);
    if (handle_sequence(replay->next_handle) - index > HANDLE_HISTORY)
        return;
    uint8_t *byte = &replay->retired_handles[(index % HANDLE_HISTORY) / 4];
    const unsigned shift = 2 * (index % 4);
    *byte = (uint8_t)((*byte & ~(3u << shift)) | (reason << shift));
}

static RecordedList **handle_bucket(NvnReplay *replay, uint64_t handle)
{
    return &replay->by_handle[(handle >> 3) & (LIST_BUCKETS - 1)];
}

static RecordedList *find_list(NvnReplay *replay, uint64_t handle)
{
    RecordedList *list = *handle_bucket(replay, handle);
    while (list && list->handle != handle)
        list = list->hash_next;
    return list;
}

static void unindex_list(NvnReplay *replay, RecordedList *list)
{
    if (!list->handle) /* already finalized while pinned */
        return;
    RecordedList **slot = handle_bucket(replay, list->handle);
    while (*slot && *slot != list)
        slot = &(*slot)->hash_next;
    if (*slot)
        *slot = list->hash_next;
    list->hash_next = NULL;
}

/* On the console a command handle points at the control memory its list was
 * recorded to, so it stays callable for exactly as long as the game leaves
 * that memory alone. Follow the same rule: a later recording that writes over
 * a list's first control record ends the list, and nothing else does. */
static RecordedList **home_bucket(NvnReplay *replay, uint64_t home)
{
    return &replay->by_home[(home >> 3) & (LIST_BUCKETS - 1)];
}

static void set_home(NvnReplay *replay, RecordedList *list, uint64_t home)
{
    list->home = home;
    if (!home)
        return;
    RecordedList **bucket = home_bucket(replay, home);
    list->home_next = *bucket;
    *bucket = list;
}

static void clear_home(NvnReplay *replay, RecordedList *list)
{
    if (!list->home)
        return;
    RecordedList **slot = home_bucket(replay, list->home);
    while (*slot && *slot != list)
        slot = &(*slot)->home_next;
    if (*slot)
        *slot = list->home_next;
    list->home_next = NULL;
    list->home = 0;
}

static void reuse_control_memory(NvnReplay *replay, uint64_t address, size_t bytes)
{
    /* Several threads can call lists at once (call_commands_shared); every other use of the index has the recorder
     * to itself. */
    static bool busy;
    while (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE))
        ;
    for (const uint64_t end = address + bytes; address < end; address += 8) {
        RecordedList **slot = home_bucket(replay, address);
        while (*slot) {
            RecordedList *list = *slot;
            if (list->home != address) {
                slot = &list->home_next;
                continue;
            }
            *slot = list->home_next;
            list->home_next = NULL;
            list->home = 0;
            list->overwritten = true;
        }
    }
    __atomic_clear(&busy, __ATOMIC_RELEASE);
}

static void remove_list(NvnReplay *replay, RecordedList **link)
{
    RecordedList *list = *link;
    if (replay->tail == list)
        replay->tail = link == &replay->lists ? NULL
                     : (RecordedList *)((char *)link - offsetof(RecordedList, next));
    *link = list->next;
    if (list->next)
        list->next->pprev = link;
    unindex_list(replay, list);
    clear_home(replay, list);
    replay->list_bytes -= list->bytes;
    --replay->list_count;
    if (list->operations != (uint8_t *)(list + 1))
        stream_release(list->operations, list->capacity);
    nvn_replay_cached_list_bytes = replay->list_bytes;
    nvn_replay_cached_lists = replay->list_count;
    free(list);
}

/* The city exit builds thousands of secondary lists between two submits.
 * Their first use can be millions of handles later, after the broadcast.
 * Mark only compact records in those bursts, independently of frame age.
 * This runs under the recording lock, before the batch is handed off. */
static size_t mark_scene_lists(NvnReplay *replay)
{
    const uint64_t begin = replay->submit_begin;
    replay->submit_begin = replay->next_handle;
    if (!begin)
        return 0;
    /* Loading can continue across the first few ordinary submits. The
     * post-broadcast plaza calls lists roughly 2,000 handles past the
     * initial burst. Never extend the tail on an ordinary frame. */
    const uint64_t count = handle_sequence(replay->next_handle) - handle_sequence(begin);
    uint64_t remaining = count;
    if (count >= 1024) {
        replay->scene_remaining = 4096;
    } else {
        if (remaining > replay->scene_remaining)
            remaining = replay->scene_remaining;
        replay->scene_remaining -= (unsigned)remaining;
    }
    size_t marked = 0;
    for (uint64_t h = begin; remaining; --remaining) {
        RecordedList *list = find_list(replay, h);
        if (list && list->count && list->bytes <= 4096) {
            list->scene_list = true;
            ++marked;
        }
        h += 8;
        if (h == LEGACY_LIST_END)
            h = EXTENDED_LIST_BASE;
    }
    return marked;
}

/* A camera turn can call the same per-object list again well after
 * its first frame. At the station the second call of a depth-state
 * batch or a uniform + draw pair can be 160k-260k recordings later.
 * Give those candidates longer to earn a second reference. The byte
 * reserve and the pressure path in evict_lists still take precedence. */
static bool retain_small_list(const RecordedList *list, uint64_t next_handle)
{
    if (!list->handle || !list->count || list->bytes > 4096)
        return false;
    const uint64_t distance = handle_sequence(next_handle) - handle_sequence(list->handle);
    if (distance <= 131072)
        return true;
    if (list->uses != 1 || distance > 524288 || !list->used)
        return false;
    const uint8_t first = list->operations[0];
    return (first == OP_PASS_DEPTH && list->count > 1) ||
           (first == OP_UNIFORM && list->count == 2);
}

/* The broadcast can keep the city off screen for millions of list
 * references. A frequently called compact list gets another chance even
 * after that idle period, within the usual byte reserve. Limit this to
 * recent scenes so that old assets eventually leave the cache. */
enum { REUSE_THRESHOLD = 16 };
static bool retain_frequent_list(const RecordedList *list, uint64_t next_handle)
{
    return list->uses >= REUSE_THRESHOLD && list->count && list->bytes <= 4096 &&
           handle_sequence(next_handle) - handle_sequence(list->handle) <= (UINT64_C(1) << 23);
}

/* One sweep of the tail, split across EndRecording calls. Keep the
 * retention allowances for the entire sweep, including pinned entries.
 * A newly added list never extends an in-progress sweep. */
static ListTrim begin_list_trim(const NvnReplay *replay, size_t target)
{
    return (ListTrim){
        .remaining = replay->list_count,
        .age = replay->list_count / 4 + 1,
        .reuse = target / 3 - 2 * (target / 32),
        .feedback = target / 32,
        .meshes = target / 32,
        .scene = target / 4,
        .live = target / 4,
    };
}

static void evict_lists(NvnReplay *replay, ListTrim *trim, size_t keep_count, size_t keep_bytes, size_t visits)
{
    while (replay->tail && replay->list_count > LIST_CACHE_KEEP && visits && trim->remaining &&
           (replay->list_count > keep_count || replay->list_bytes > keep_bytes)) {
        --visits;
        --trim->remaining;
        RecordedList *list = replay->tail;
        const uint64_t idle = replay->use_clock - list->last_use;
        /* A nearby character can first use a different set of skinning
         * lists millions of handles after loading. Losing the writers
         * leaves the mesh drawing its last pose. Reserve part of the
         * reuse budget for these small lists, even before first use. */
        /* Each pose feeds several passes. Keep their readers in a
         * separate allowance so they cannot displace the pose writers. */
        size_t *allowance = list->feedback_list ? &trim->feedback : &trim->meshes;
        const bool callable = list->handle && !list->overwritten;
        const bool character = (list->feedback_list || list->skinned_mesh) && callable &&
                               list->bytes <= *allowance;
        if (character)
            *allowance -= list->bytes;
        const bool scene = !character && callable && list->scene_list && list->bytes <= trim->scene;
        if (scene)
            trim->scene -= list->bytes;
        const bool reuse = !character && !scene && callable && list->bytes <= trim->reuse &&
            (list->handle < replay->bootstrap_end || retain_small_list(list, replay->next_handle) ||
             (list->uses >= 2 && idle < (UINT64_C(1) << 23)) ||
             retain_frequent_list(list, replay->next_handle));
        if (reuse)
            trim->reuse -= list->bytes;
        /* The game can still call this list, however long ago it was
         * recorded or last used. The allowances above only decide which
         * lists stay when there are too many of these. */
        const bool live = !character && !scene && !reuse && callable && list->home && list->bytes <= trim->live;
        if (live)
            trim->live -= list->bytes;
        if (__atomic_load_n(&list->pinned, __ATOMIC_ACQUIRE) || idle < trim->age || character || scene || reuse || live) {
            if (list == replay->lists)
                break;
            /* unlink from the tail, relink at the head */
            RecordedList **link = list->pprev;
            replay->tail = (RecordedList *)((char *)link - offsetof(RecordedList, next));
            *link = NULL;
            list->next = replay->lists;
            list->pprev = &replay->lists;
            replay->lists->pprev = &list->next;
            replay->lists = list;
            continue;
        }
        mark_retired(replay, list->handle, list->count ? RETIRED_OPS : RETIRED_EMPTY);
        remove_list(replay, list->pprev);
        ++nvn_replay_lists_evicted;
    }
}

/* A failed allocation still needs immediate reclamation. */
static void evict_lists_for_heap(NvnReplay *replay)
{
    stream_pool_drain();
    ListTrim emergency = begin_list_trim(replay, 0);
    replay->trim.remaining = 0;
    evict_lists(replay, &emergency, replay->list_count / 2, SIZE_MAX, SIZE_MAX);
}

extern FILE *nvn_replay_error_log;

/* Previously the first recording over 192 MiB freed 24 MiB while every
 * other encoder waited. Start earlier, amortizing the scan over the next
 * recordings. A large burst can still trigger immediate reclamation. */
enum {
    LIST_TRIM_START = LIST_CACHE_BYTES - (8u << 20),
    LIST_TRIM_TARGET = LIST_CACHE_BYTES - (16u << 20),
    LIST_TRIM_VISITS = 12,
};

static void trim_lists(NvnReplay *replay)
{
    if (!replay->trim.remaining) {
        if (replay->list_bytes <= LIST_TRIM_START)
            return;
        replay->trim = begin_list_trim(replay, LIST_TRIM_TARGET);
    }
    const bool pressure = replay->list_bytes > LIST_CACHE_BYTES;
    struct timespec t0, t1;
    if (pressure)
        clock_gettime(CLOCK_MONOTONIC, &t0);
    const size_t before = replay->list_count;
    const uint64_t evicted_before = nvn_replay_lists_evicted;
    evict_lists(replay, &replay->trim, SIZE_MAX, LIST_TRIM_TARGET, pressure ? SIZE_MAX : LIST_TRIM_VISITS);
    if (replay->list_bytes <= LIST_TRIM_TARGET || replay->list_count <= LIST_CACHE_KEEP)
        replay->trim.remaining = 0;
    if (!pressure)
        return;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    static unsigned logged;
    if (ms > 20 && logged < 20 && nvn_replay_error_log) {   /* Z-A bring-up */
        ++logged;
        fprintf(nvn_replay_error_log, "List trim %.1f ms lists %zu -> %zu evicted %llu\n", ms, before,
                replay->list_count, (unsigned long long)(nvn_replay_lists_evicted - evicted_before));
        fflush(nvn_replay_error_log);
    }
}

void nvn_replay_destroy(NvnReplay *replay)
{
    if (!replay)
        return;
    while (replay->recordings)
        remove_recording(&replay->recordings);
    while (replay->lists)
        remove_list(replay, &replay->lists);
    while (replay->spare_count) {
        Recording *spare = replay->spare_recordings[--replay->spare_count];
        stream_release(spare->stream, spare->capacity);
        free(spare);
    }
    free(replay);
}

static Recording **find_recording(NvnReplay *replay, uint64_t encoder)
{
    Recording **link = &replay->recordings;
    while (*link && (*link)->encoder != encoder)
        link = &(*link)->next;
    return link;
}

bool nvn_replay_take_memory_request(NvnReplay *replay, NvnReplayMemoryRequest *request)
{
    if (!replay || !request || !replay->memory_request.function)
        return false;
    *request = replay->memory_request;
    replay->memory_request = (NvnReplayMemoryRequest){0};
    return true;
}

enum { CONTROL_JUMP_RESERVE = 16, MIN_CONTROL_BLOCK = 256, MIN_COMMAND_BLOCK = 512 };

static NvnReplayMemoryRequest make_memory_request(const NvnReplayConfig *config, uint64_t encoder,
    const NvnFrontCommandBufferInfo *command, NvnReplayMemoryEvent event, size_t bytes)
{
    const bool control = event == NVN_REPLAY_MEMORY_CONTROL;
    const size_t reserve = control ? CONTROL_JUMP_RESERVE : 0;
    const size_t minimum = control ? MIN_CONTROL_BLOCK : MIN_COMMAND_BLOCK;
    if (!command->memory_callback || bytes > SIZE_MAX - reserve)
        return (NvnReplayMemoryRequest){0};
    const uint8_t *enabled = config->read_guest(config->opaque, encoder + 0x14 + event, 1);
    if (!enabled || !*enabled)
        return (NvnReplayMemoryRequest){0};
    bytes += reserve;
    return (NvnReplayMemoryRequest){
        .encoder = encoder, .function = command->memory_callback, .data = command->memory_callback_data,
        .minimum_bytes = bytes < minimum ? minimum : bytes, .event = event,
        .revision = control ? command->control_revision : command->command_revision, .native = command->native,
    };
}

static bool control_fits(NvnReplay *replay, uint64_t encoder, const NvnFrontCommandBufferInfo *command,
                         size_t bytes)
{
    const uint64_t free = command->control_size - command->control_used;
    if (!bytes || (free >= CONTROL_JUMP_RESERVE && bytes <= free - CONTROL_JUMP_RESERVE))
        return true;
    /* The SDK keeps the tail for AddControlMemory's jump record. */
    replay->memory_request = make_memory_request(&replay->config, encoder, command, NVN_REPLAY_MEMORY_CONTROL, bytes);
    return false;
}

static bool charge_memory(NvnReplay *replay, uint64_t encoder, size_t command_bytes, size_t control_bytes)
{
    NvnFront *front = replay->config.front;
    NvnFrontCommandBufferInfo command;
    if (!nvn_front_get_command_buffer(front, encoder, &command))
        return false;
    if (command_bytes > command.command_size - command.command_used) {
        Recording *recording = *find_recording(replay, encoder);
        if (recording && recording->shared)
            return false; /* the call is made again with the recorder to itself, which asks the game for memory */
        const NvnReplayMemoryRequest request = make_memory_request(&replay->config, encoder, &command,
                                                                    NVN_REPLAY_MEMORY_COMMAND, command_bytes);
        if (!request.function)
            return false;
        if (recording && recording->command_segment) {
            /* A replacement command span closes the old segment. Account for
             * its control record before the callback can recycle that span. */
            if (!control_fits(replay, encoder, &command, 32) ||
                !nvn_front_charge_command_memory(front, encoder, 0, 32))
                return false;
            reuse_control_memory(replay, command.control_address + command.control_used, 32);
            recording->command_segment = false;
        }
        replay->memory_request = request;
        return false;
    }
    if (!control_fits(replay, encoder, &command, control_bytes) ||
        !nvn_front_charge_command_memory(front, encoder, command_bytes, control_bytes))
        return false;
    reuse_control_memory(replay, command.control_address + command.control_used, control_bytes);
    return true;
}

static NvnFrontReplyKind begin_recording(NvnReplay *replay, uint64_t encoder)
{
    NvnFrontCommandBufferInfo command;
    if (!nvn_front_get_command_buffer(replay->config.front, encoder, &command) ||
        *find_recording(replay, encoder))
        return NVN_FRONT_INVALID_GUEST;
    if (!command.command_size || !command.control_size)
        return NVN_FRONT_BOUNDARY;
    Recording *recording = take_spare(replay);
    if (!recording)
        recording = calloc(1, sizeof *recording);
    if (!recording)
        return NVN_FRONT_BOUNDARY;
    if (!charge_memory(replay, encoder, 0, 16)) {
        keep_spare(replay, recording);
        return NVN_FRONT_BOUNDARY;
    }
    recording->device = command.device;
    recording->encoder = encoder;
    recording->home = command.control_address + command.control_used;
    recording->depth_range[1] = 1.0f;
    memset(recording->stencil[STENCIL_VALUE_MASK], 0xff, sizeof recording->stencil[STENCIL_VALUE_MASK]);
    memset(recording->stencil[STENCIL_WRITE_MASK], 0xff, sizeof recording->stencil[STENCIL_WRITE_MASK]);
    recording->next = replay->recordings;
    replay->recordings = recording;
#if defined(__PROSPERO__)
    pokopia_trace_producer("rec-open", 0, encoder, 0);
#endif
    return NVN_FRONT_HANDLED;
}

static bool resolve_copy(NvnReplay *replay, uint64_t device, Copy copy, const void **source, void **destination)
{
    const NvnReplayConfig *config = &replay->config;
    NvnFrontPoolHit hit;
    if (!nvn_front_resolve_pool(config->front, device, copy.source, copy.size, &hit) ||
        !nvn_front_resolve_pool(config->front, device, copy.destination, copy.size, &hit))
        return false;
    *source = config->read_guest(config->opaque, copy.source, copy.size);
    *destination = config->write_guest(config->opaque, copy.destination, copy.size);
    return *source && *destination;
}

static void evict_lists_for_heap(NvnReplay *replay);

/* A full Draw includes space for every NVN binding, most of which is zero.
 * Reusable secondary lists were evicted before their first call during scene
 * loading. Encode a mask per 64 words and copy the compact record directly
 * when flattening command lists. Keep dense records in their native form. */
enum { DRAW_WORDS = sizeof(Draw) / 8, DRAW_MASKS = (DRAW_WORDS + 63) / 64 };
_Static_assert(sizeof(Draw) % 8 == 0, "draw is an integral number of words");

static size_t pack_draw(const Draw *draw, uint64_t *out)
{
    size_t n = DRAW_MASKS + 1;
    memset(out + 1, 0, DRAW_MASKS * 8);
    size_t i = 0;
#if defined(__AVX2__)
    /* Scan the wide binding tables in groups of four. Compare as integers
     * so every bit (including negative zero) survives the round trip. */
    for (; i + 4 <= DRAW_WORDS; i += 4) {
        __m256i words;
        memcpy(&words, (const uint8_t *)draw + i * 8, sizeof words);
        const __m256i empty = _mm256_cmpeq_epi64(words, _mm256_setzero_si256());
        unsigned mask = (unsigned)_mm256_movemask_pd(_mm256_castsi256_pd(empty)) ^ 15u;
        if (!mask)
            continue;
        out[1 + i / 64] |= (uint64_t)mask << (i % 64);
        do {
            if (n >= DRAW_WORDS - 1)
                return 0;
            memcpy(out + n++, (const uint8_t *)draw + 8 * (i + __builtin_ctz(mask)), 8);
            mask &= mask - 1;
        } while (mask);
    }
#endif
    for (; i < DRAW_WORDS; ++i) {
        uint64_t word;
        memcpy(&word, (const uint8_t *)draw + i * 8, 8);
        if (word) {
            if (n >= DRAW_WORDS - 1)
                return 0;
            out[1 + i / 64] |= UINT64_C(1) << (i % 64);
            out[n++] = word;
        }
    }
    out[0] = n * 8;
    return n * 8;
}

/* Generic draws need no object lookups in the submit check. Validate all
 * mask bits and the exact payload length, then locate just the generic
 * byte. A non-generic record still takes the normal full check. */
static bool packed_generic_draw(const uint8_t *data, size_t size)
{
    const size_t field = offsetof(Draw, generic);
    const size_t word = field / 8;
    const uint64_t bit = UINT64_C(1) << (word % 64);
    size_t words = DRAW_MASKS + 1, index = 0;
    if (size < words * 8 || size >= sizeof(Draw) || (size & 7))
        return false;
    for (size_t i = 0; i < DRAW_MASKS; ++i) {
        uint64_t mask;
        memcpy(&mask, data + 8 * (1 + i), 8);
        if (i == DRAW_MASKS - 1 && (mask & ~(UINT64_MAX >> (DRAW_MASKS * 64 - DRAW_WORDS))))
            return false;
        if (i == word / 64) {
            if (!(mask & bit))
                return false;
            index = words + __builtin_popcountll(mask & (bit - 1));
        }
        words += __builtin_popcountll(mask);
    }
    return size == words * 8 && data[index * 8 + field % 8] == 1;
}

static bool unpack_draw(Draw *draw, const uint8_t *data, size_t size)
{
    size_t pos = 8 * (DRAW_MASKS + 1);
    if (size < pos || size >= sizeof *draw || (size & 7))
        return false;
    memset(draw, 0, sizeof *draw);
    for (size_t i = 0; i < DRAW_MASKS; ++i) {
        uint64_t mask;
        memcpy(&mask, data + 8 * (1 + i), 8);
        while (mask) {
            const size_t j = i * 64 + __builtin_ctzll(mask);
            if (j >= DRAW_WORDS || pos >= size)
                return false;
            memcpy((uint8_t *)draw + 8 * j, data + pos, 8);
            pos += 8;
            mask &= mask - 1;
        }
    }
    return pos == size;
}

static const uint8_t *next_payload(const RecordedList *list, size_t *offset, OperationKind *kind, size_t *payload)
{
    if (!list->operations || *offset >= list->used || *offset > SIZE_MAX - 8)
        return NULL;
    *kind = (OperationKind)list->operations[*offset];
    size_t start = operation_data_offset(*offset, *kind);
    if (start > list->used)
        return NULL;
    const uint8_t *data = list->operations + start;
    if (*kind == OP_PACKED_DRAW) {
        uint64_t bytes;
        if (list->used - start < 8)
            return NULL;
        memcpy(&bytes, data, 8);
        if (bytes < (DRAW_MASKS + 1) * 8 || bytes >= sizeof(Draw) || (bytes & 7))
            return NULL;
        *payload = (size_t)bytes;
    } else {
        *payload = operation_payload_size(*kind);
    }
    if (!*payload || *payload > list->used - start)
        return NULL;
    *offset = start + *payload;
    return data;
}

static bool reserve_payload(NvnReplay *replay, Recording *recording, size_t need)
{
    if (recording->used > recording->capacity || need > SIZE_MAX - recording->used ||
        (!recording->stream && (recording->used || recording->capacity)))
        return false;
    if (recording->shared && (!recording->stream || recording->capacity - recording->used < need))
        return false; /* the streams' pool belongs to all encoders */
    if (!recording->stream) {
        size_t pooled = 0;
        uint8_t *data = stream_take(need, &pooled);
        if (data) {
            recording->stream = data;
            recording->capacity = pooled;
            recording->used = 0;
        }
    }
    if (!recording->stream || recording->capacity - recording->used < need) {
        if (recording->capacity > SIZE_MAX / 4)
            return false;
        /* Grow by half: a long recording's doubling needed twice its size at once. */
        size_t capacity = recording->capacity ? recording->capacity + recording->capacity / 2 : 16384;
        if (capacity - recording->used < need)
            capacity = recording->used + need;
        uint8_t *stream = realloc(recording->stream, capacity);
        if (!stream) {
            evict_lists_for_heap(replay);
            stream = realloc(recording->stream, capacity);
        }
        if (!stream && need <= (SIZE_MAX - recording->used) / 64 && recording->used + need * 64 < capacity) {
            capacity = recording->used + need * 64;
            stream = realloc(recording->stream, capacity);
        }
        if (!stream)
            return false;
        recording->stream = stream;
        recording->capacity = capacity;
    }
    return true;
}

static bool append_payload(NvnReplay *replay, Recording *recording, OperationKind kind, const void *data, size_t payload)
{
    if (!data || !payload || recording->used > SIZE_MAX - 8 || payload > SIZE_MAX - recording->used - 8)
        return false;
    const size_t data_offset = operation_data_offset(recording->used, kind);
    const size_t need = data_offset - recording->used + payload;
    if (!reserve_payload(replay, recording, need))
        return false;
    if (kind == OP_DRAW)
        recording->aligned_draws = true;
    recording->stream[recording->used] = (uint8_t)kind;
    memcpy(recording->stream + data_offset, data, payload);
    recording->used += need;
    recording->last_size = need;
    ++recording->count;
    return true;
}

/* A sealed host stream with only byte-packed payloads is position
 * independent. Copy it once, including nested lists, and still validate it
 * in run_list before submitting. Raw draws need offset-dependent padding. */
static bool append_packed_list(NvnReplay *replay, Recording *r, const RecordedList *list)
{
    if (list->aligned_draws || !list->operations || list->used > list->capacity ||
        !list->count || list->count > list->used || list->count > SIZE_MAX - r->count ||
        !reserve_payload(replay, r, list->used))
        return false;
    memcpy(r->stream + r->used, list->operations, list->used);
    r->used += list->used;
    r->count += list->count;
    r->last_size = 0; /* CallCommands charges its segment before appending. */
    return true;
}

static bool append_operation(NvnReplay *replay, Recording *recording, const Operation *operation)
{
    if (operation->kind == OP_DRAW) {
        uint64_t packed[DRAW_WORDS];
        const size_t n = pack_draw(&operation->data.draw, packed);
        if (n)
            return append_payload(replay, recording, OP_PACKED_DRAW, packed, n);
    }
    return append_payload(replay, recording, operation->kind, &operation->data, operation_payload_size(operation->kind));
}

static bool charge_recording(NvnReplay *replay, Recording *recording, size_t command_bytes, size_t control_bytes)
{
    if (control_bytes && !command_bytes && recording->command_segment) {
        /* The SDK emits the pending segment first. A callback for the following
         * control packet must see the bytes already spent on that segment. */
        if (!charge_memory(replay, recording->encoder, 0, 32))
            return false;
        recording->command_segment = false;
    }
    const bool combined_segment = control_bytes && command_bytes;
    if (!charge_memory(replay, recording->encoder, command_bytes, control_bytes + (combined_segment ? 32 : 0)))
        return false;
    recording->command_segment = !control_bytes && (command_bytes || recording->command_segment);
    return true;
}

static NvnFrontReplyKind append_metered(NvnReplay *replay, Recording *recording, const Operation *operation,
                                       size_t command_bytes, size_t control_bytes)
{
    if (!append_operation(replay, recording, operation))
        return NVN_FRONT_BOUNDARY;
    if (charge_recording(replay, recording, command_bytes, control_bytes))
        return NVN_FRONT_HANDLED;
    --recording->count;
    recording->used -= recording->last_size;
    recording->last_size = 0;
    return NVN_FRONT_BOUNDARY;
}

static NvnFrontReplyKind record_copy(NvnReplay *replay, const uint64_t x[32])
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording || x[3] > SIZE_MAX)
        return NVN_FRONT_INVALID_GUEST;
    if ((uint32_t)x[4])
        return NVN_FRONT_BOUNDARY;
    if (!x[3])
        return NVN_FRONT_HANDLED;
    const Copy copy = { .source = x[1], .destination = x[2], .size = (size_t)x[3] };
    const void *source;
    void *destination;
    if (!resolve_copy(replay, recording->device, copy, &source, &destination))
        return NVN_FRONT_INVALID_GUEST;
    NvnFrontCommandBufferInfo command;
    if (!nvn_front_get_command_buffer(replay->config.front, x[0], &command))
        return NVN_FRONT_INVALID_GUEST;
    Operation operation = { .kind = OP_COPY, .data.copy = copy };
    if (command.recording_mode == 1 || command.recording_mode == 4)
        return append_metered(replay, recording, &operation, 0, 32);
    const size_t packets = (copy.size - 1) / 0x3fffff + 1;
    return append_metered(replay, recording, &operation, 36 * packets + (command.recording_mode <= 4 ? 8 : 0), 0);
}

static CounterReport *resolve_counter_report(const NvnReplayConfig *config, uint64_t device, uint64_t address)
{
    NvnFrontPoolHit hit;
    if (!address || (address & (sizeof(CounterReport) - 1)) ||
        !nvn_front_resolve_pool(config->front, device, address, sizeof(CounterReport), &hit))
        return NULL;
    return config->write_guest(config->opaque, address, sizeof(CounterReport));
}

static NvnFrontReplyKind record_timestamp(NvnReplay *replay, const uint64_t x[32])
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    if ((uint32_t)x[1] != 0 && replay->config.timestamp_ns) {
        /* Z-A: other counters (samples passed for occlusion queries, primitive counts) are not measured: the
         * report says 1 (visible, the safe answer) with the current time. */
        CounterReport *destination = resolve_counter_report(&replay->config, recording->device, x[2]);
        if (!destination)
            return NVN_FRONT_INVALID_GUEST;
        const CounterReport report = { .counter = 1, .timestamp = replay->config.timestamp_ns() };
        memcpy(destination, &report, sizeof report);
        static bool noted; /* once: about 100 a frame, from all recording threads */
        if (!__atomic_exchange_n(&noted, true, __ATOMIC_RELAXED))
            note_skip("counter report written immediately (not measured)");
        return NVN_FRONT_HANDLED;
    }
    if ((uint32_t)x[1] != 0 || !replay->config.timestamp_ns)
        return NVN_FRONT_BOUNDARY;
    if (!resolve_counter_report(&replay->config, recording->device, x[2]))
        return NVN_FRONT_INVALID_GUEST;
    const Operation operation = { .kind = OP_TIMESTAMP, .data.timestamp_address = x[2] };
    /* A report semaphore packet carries four words after the method header. */
    const NvnFrontReplyKind result = append_metered(replay, recording, &operation, 20, 0);
    if (result != NVN_FRONT_BOUNDARY || replay->memory_request.function)
        return result; /* recorded, or the loader will grow command memory and retry */
    /* R62: R61 stopped here with no memory request pending. A timestamp only
     * feeds GPU timing, so write it now instead of stopping the game. */
    CounterReport *destination = resolve_counter_report(&replay->config, recording->device, x[2]);
    const CounterReport report = { .timestamp = replay->config.timestamp_ns() };
    memcpy(destination, &report, sizeof report);
    note_skip("timestamp written immediately: recording it failed without a memory request");
    return NVN_FRONT_HANDLED;
}

enum { TARGET_2D = 1, TARGET_3D = 2, TARGET_2D_ARRAY = 4, TARGET_CUBE = 8, FORMAT_RGBA8 = 0x25, FORMAT_D16 = 0x32, FORMAT_D24S8 = 0x35 };

/* R50 skip-and-log. Counters are touched only under the loader's kernel
 * lock (all NVN dispatch holds it), so plain variables suffice. */
enum { SKIP_HASHES = 96 };
typedef enum { SKIP_BIND, SKIP_RECORD, SKIP_RUN, SKIP_CLEAR, SKIP_COPY, SKIP_KINDS } SkipKind;
static uint64_t skip_counts[SKIP_KINDS], skip_totals[SKIP_KINDS];
/* A missing secondary list never reaches submit or draw replay. Count
 * these references separately even when the reason table is full. */
static uint64_t missing_list_refs;
/* R53: short reason notes for skipped commands. R62: counted, and every
 * report prints the running total of each note that grew since the last one,
 * so the log shows which reasons are common rather than only that they occur. */
enum { SKIP_NOTES = 96 };
static char skip_notes[SKIP_NOTES][160];
static uint64_t skip_note_counts[SKIP_NOTES], skip_note_printed[SKIP_NOTES];
static size_t skip_note_count;

/* R79: recording (recording lock) and the replay worker (graphics lock) both
 * add notes, so appends take this lock. */
static pthread_mutex_t note_mutex = PTHREAD_MUTEX_INITIALIZER;

static void note_skip(const char *text)
{
    pthread_mutex_lock(&note_mutex);
    for (size_t i = 0; i < skip_note_count; ++i)
        if (!strcmp(skip_notes[i], text)) {
            ++skip_note_counts[i];
            pthread_mutex_unlock(&note_mutex);
            return;
        }
    if (skip_note_count < SKIP_NOTES) {
        snprintf(skip_notes[skip_note_count], sizeof skip_notes[0], "%s", text);
        skip_note_counts[skip_note_count++] = 1;
    }
    pthread_mutex_unlock(&note_mutex);
}
/* R73: frame trace. The loader sets nvn_replay_trace_submits (from the debug
 * mailbox) and every executed operation of that many submits is written to
 * nvn_replay_trace_log. */
FILE *nvn_replay_trace_log;
volatile int nvn_replay_trace_submits;
/* R73: after the next general draw whose fragment (or vertex) hash matches,
 * its targets and sampled textures are dumped to the debug mailbox. */
char nvn_replay_dump_hash[24];
unsigned nvn_replay_dump_width; /* R82: only a draw sampling a texture this wide */
unsigned nvn_replay_dump_height; /* R91: ... and this tall (0: any) */
/* R91: skip the first N distinct matching textures (several share a size). */
unsigned nvn_replay_dump_skip, nvn_replay_dump_seen_count;
char nvn_replay_skip_hash[24]; /* R95 */
static const void *dump_seen[16];
volatile int nvn_replay_dump_pending;
static bool tracing;
#define TRACE(...) do { if (tracing) fprintf(nvn_replay_trace_log, __VA_ARGS__); } while (0)

static void trace_texture(const char *label, const PokopiaVkTexture *texture)
{
    if (!tracing)
        return;
    if (!texture)
        fprintf(nvn_replay_trace_log, " %s=-", label);
    else
        fprintf(nvn_replay_trace_log, " %s=%p:f%d:%ux%ux%u", label, (const void *)texture, (int)texture->format,
                texture->extent.width, texture->extent.height, texture->array_layers);
}

static struct { char hash[24]; unsigned stage; uint64_t uses; bool reported; } skip_hashes[SKIP_HASHES];
static size_t skip_hash_count;

static void note_skipped_shader(unsigned stage, const char *hash)
{
    if (!hash)
        hash = "(no-hash)";
    pthread_mutex_lock(&note_mutex);
    for (size_t i = 0; i < skip_hash_count; ++i) {
        if (skip_hashes[i].stage == stage && !strcmp(skip_hashes[i].hash, hash)) {
            ++skip_hashes[i].uses;
            pthread_mutex_unlock(&note_mutex);
            return;
        }
    }
    if (skip_hash_count == SKIP_HASHES) {
        pthread_mutex_unlock(&note_mutex);
        return;
    }
    size_t bytes = strlen(hash);
    if (bytes >= sizeof skip_hashes[0].hash)
        bytes = sizeof skip_hashes[0].hash - 1;
    memcpy(skip_hashes[skip_hash_count].hash, hash, bytes);
    skip_hashes[skip_hash_count].hash[bytes] = 0;
    skip_hashes[skip_hash_count].stage = stage;
    skip_hashes[skip_hash_count].uses = 1;
    ++skip_hash_count;
    pthread_mutex_unlock(&note_mutex);
}

void nvn_replay_report_skips(FILE *log)
{
    static const char *const kinds[] = {"bind", "record", "run", "clear", "copy"};
    if (!log)
        return;
    const uint64_t missing = __atomic_exchange_n(&missing_list_refs, 0, __ATOMIC_RELAXED);
    bool any = missing != 0;
    for (size_t i = 0; i < skip_note_count; ++i)
        any = any || skip_note_counts[i] != skip_note_printed[i];
    for (unsigned i = 0; i < SKIP_KINDS; ++i)
        any = any || skip_counts[i];
    for (size_t i = 0; i < skip_hash_count; ++i)
        any = any || !skip_hashes[i].reported;
    if (!any)
        return;
    fputs("Graphics skipped", log);
    for (unsigned i = 0; i < SKIP_KINDS; ++i) {
        skip_totals[i] += skip_counts[i];
        fprintf(log, " %s=%llu(total %llu)", kinds[i], (unsigned long long)skip_counts[i],
                (unsigned long long)skip_totals[i]);
        skip_counts[i] = 0;
    }
    fprintf(log, " unsupported_shaders=%zu lists=%zu/%zuKiB evicted=%llu evicted_submits=%llu", skip_hash_count,
            nvn_replay_cached_lists, nvn_replay_cached_list_bytes / 1024,
            (unsigned long long)nvn_replay_lists_evicted, (unsigned long long)nvn_replay_evicted_submits);
    fprintf(log, " missing_list_refs=%llu", (unsigned long long)missing);
    for (size_t i = 0; i < skip_hash_count; ++i) {
        if (!skip_hashes[i].reported) {
            fprintf(log, " new:%s/stage%u", skip_hashes[i].hash, skip_hashes[i].stage);
            skip_hashes[i].reported = true;
        }
    }
    for (size_t i = 0; i < skip_note_count; ++i)
        if (skip_note_counts[i] != skip_note_printed[i]) {
            fprintf(log, " note[%llu]:[%s]", (unsigned long long)skip_note_counts[i], skip_notes[i]);
            skip_note_printed[i] = skip_note_counts[i];
        }
    fputc('\n', log);
}

static uint32_t mip_size(uint32_t size, uint32_t level)
{
    size = level < 32 ? size >> level : 0;
    return size ? size : 1;
}

static bool get_attachment(NvnReplay *replay, uint64_t device, uint64_t address, NvnFrontTextureInfo *target)
{
    /* R64: mipmapped textures are accepted; the host attachment view
     * (PokopiaVkTexture.view) always selects mip level 0. R63 showed the scene
     * colour buffer has 9 levels, so every 3D draw was rejected here. */
    return nvn_front_get_texture(replay->config.front, address, target) && target->native &&
           target->create_info.config.device == device && target->create_info.config.levels >= 1;
}

/* R64: colour targets the general path can draw to: 2D, or one layer of a 2D
 * array texture in any colour format (get_color_target only allows RGBA8 arrays). */
static bool get_layered_color_target(NvnReplay *replay, uint64_t device, uint64_t address,
                                     NvnFrontTextureInfo *target)
{
    if (!get_attachment(replay, device, address, target))
        return false;
    const PokopiaVkTexture *texture = target->native;
    if (texture->aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
        (texture->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && texture->format <= VK_FORMAT_BC7_SRGB_BLOCK))
        return false;
    const NvnFrontTextureConfig *config = &target->create_info.config;
    /* R87: a cube map renders one face (a layer) at a time; the outdoor
     * environment map (256x256x6, 7 levels) the lighting pass samples for the
     * sky was never drawn, so the sky came out black. */
    return (config->target == TARGET_2D && config->depth == 1) ||
           (config->target == TARGET_3D && texture->volume_layers && texture->volume_layers == config->depth) ||
           (config->target == TARGET_2D_ARRAY && config->depth >= 1 && texture->array_layers == config->depth) ||
           (config->target == TARGET_CUBE && config->depth == 6 && texture->array_layers == 6);
}

static bool get_color_target(NvnReplay *replay, uint64_t device, uint64_t address, NvnFrontTextureInfo *target)
{
    if (!get_attachment(replay, device, address, target))
        return false;
    const PokopiaVkTexture *texture = target->native;
    if (texture->aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
        (texture->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && texture->format <= VK_FORMAT_BC7_SRGB_BLOCK))
        return false;
    const NvnFrontTextureConfig *config = &target->create_info.config;
    return (config->target == TARGET_2D && config->depth == 1) ||
           (config->target == TARGET_2D_ARRAY && config->format == FORMAT_RGBA8 && config->depth > 1);
}

static bool get_depth_target(NvnReplay *replay, uint64_t device, uint64_t address, NvnFrontTextureInfo *target)
{
    if (!get_attachment(replay, device, address, target))
        return false;
    const NvnFrontTextureConfig *config = &target->create_info.config;
    const PokopiaVkTexture *texture = target->native;
    return (texture->aspects & VK_IMAGE_ASPECT_DEPTH_BIT) &&
           ((config->target == TARGET_2D && config->depth == 1) ||
            (config->target == TARGET_2D_ARRAY && config->depth && texture->array_layers == config->depth));
}

/* R73: a view may also pick one mip level; the intro's bloom/exposure chain
 * renders into levels 1..9 of a 10-level texture. R64-R72 rejected those views
 * but still recorded the texture, so the downsample draws went to level 0. */
static bool select_target_layer(NvnReplay *replay, uint64_t address, const NvnFrontTextureInfo *target,
                                uint32_t *selected_layer, uint32_t *selected_level)
{
    const NvnFrontTextureConfig *config = &target->create_info.config;
    *selected_layer = 0;
    *selected_level = 0;
    if (config->target == TARGET_3D)
        return !address; /* full volume only, with the layer selected by the vertex shader */
    if (!address) {
        /* Z-A binds its three-slice HDR post-process target without a
         * view. The fullscreen vertices do not export Layer, so raster
         * outputs address slice zero. Separate storage writes address all
         * three slices explicitly. Keep other array targets opt-in. */
        return config->depth == 1 ||
               (config->target == TARGET_2D_ARRAY && config->format == 0x3f &&
                config->depth == 3 && config->levels == 1 && config->samples <= 1);
    }
    const uint8_t *view = replay->config.read_guest(replay->config.opaque, address, 16);
    if (!view)
        return false;
    uint16_t layer, layers;
    uint32_t format;
    memcpy(&layer, view, sizeof layer);
    memcpy(&layers, view + 2, sizeof layers);
    memcpy(&format, view + 8, sizeof format);
    const uint8_t fields = view[7];
    if (((fields & 1u) && (view[5] != 1 || view[4] >= config->levels)) ||
        ((fields & 4u) && format != config->format) ||
        ((fields & 32u) && view[6] != TARGET_2D && view[6] != config->target &&
         !(config->target == TARGET_CUBE && view[6] == TARGET_2D_ARRAY)))
        return false;
    if (fields & 1u)
        *selected_level = view[4];
    if (!(fields & 2u))
        return config->depth == 1;
    if (layers != 1 || layer >= config->depth)
        return false;
    *selected_layer = layer;
    return true;
}

static NvnFrontReplyKind set_render_targets(NvnReplay *replay, const uint64_t x[32])
{
    Recording *recording = *find_recording(replay, x[0]);
    uint32_t count = (uint32_t)x[1];
    if (!recording || count > COLOR_TARGETS)
        return NVN_FRONT_INVALID_GUEST;
    uint64_t targets[COLOR_TARGETS] = {0}, views[COLOR_TARGETS] = {0};
    uint32_t layers[COLOR_TARGETS] = {0}, levels[COLOR_TARGETS] = {0};
    const NvnReplayConfig *config = &replay->config;
    if (count) {
        size_t bytes = count * sizeof targets[0];
        const void *colors = config->read_guest(config->opaque, x[2], bytes);
        const void *view_array = x[3] ? config->read_guest(config->opaque, x[3], bytes) : NULL;
        if (!colors || (x[3] && !view_array))
            return NVN_FRONT_INVALID_GUEST;
        memcpy(targets, colors, bytes);
        if (view_array)
            memcpy(views, view_array, bytes);
    }
    NvnFrontTextureInfo target;
    uint32_t present = 0;
    /* R54: record targets the bridge cannot render to anyway, noting why. Draws
     * against them fail get_color_target()/get_depth_target() in record_draw()
     * and are skipped there, so the game keeps running. */
    bool unsupported = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (targets[i]) {
            if (!get_layered_color_target(replay, recording->device, targets[i], &target) ||
                !select_target_layer(replay, views[i], &target, &layers[i], &levels[i])) {
                char note[160];
                /* R63: say why: unknown texture, no host image, or mipmapped. */
                const bool known = nvn_front_get_texture(config->front, targets[i], &target);
                snprintf(note, sizeof note, "render-target color%u %s format=%#x target=%u depth=%u levels=%u view=%d",
                         i, !known ? "unknown-texture" : !target.native ? "no-host-image" :
                            target.create_info.config.levels != 1 ? "mipmapped" : "rejected",
                         known ? (unsigned)target.create_info.config.format : 0u,
                         known ? (unsigned)target.create_info.config.target : 0u,
                         known ? (unsigned)target.create_info.config.depth : 0u,
                         known ? (unsigned)target.create_info.config.levels : 0u, views[i] != 0);
                note_skip(note);
                layers[i] = 0;
                levels[i] = 0;
                unsupported = true;
            }
            ++present;
        }
    }
    uint32_t depth_layer = 0, depth_level = 0;
    bool invalid_depth_view = false;
    if (x[4]) {
        if (!get_depth_target(replay, recording->device, x[4], &target) ||
            !select_target_layer(replay, x[5], &target, &depth_layer, &depth_level)) {
            invalid_depth_view = true;
            char note[160];
            const bool known = nvn_front_get_texture(config->front, x[4], &target);
            snprintf(note, sizeof note, "render-target depth %s format=%#x target=%u depth=%u levels=%u view=%d",
                     !known ? "unknown-texture" : !target.native ? "no-host-image" :
                        target.create_info.config.levels != 1 ? "mipmapped" : "rejected",
                     known ? (unsigned)target.create_info.config.format : 0u,
                     known ? (unsigned)target.create_info.config.target : 0u,
                     known ? (unsigned)target.create_info.config.depth : 0u,
                     known ? (unsigned)target.create_info.config.levels : 0u, x[5] != 0);
            note_skip(note);
            unsupported = true;
        }
    }
    if (unsupported)
        ++skip_counts[SKIP_CLEAR];
    /* The NVN2 depth attachment path replaces 16 bytes of
     * disable commands with 124 bytes, then records its 16-byte control entry. */
    Operation op = {.kind = OP_TARGETS, .data.targets = {
        .count = (uint8_t)count, .depth = x[4], .unsupported = unsupported,
        .depth_level = depth_level, .depth_layer = depth_layer,
    }};
    memcpy(op.data.targets.colors, targets, sizeof targets);
    for (uint32_t i = 0; i < count; ++i) {
        if (layers[i] > UINT8_MAX || levels[i] > UINT8_MAX)
            op.data.targets.unsupported = true;
        op.data.targets.layers[i] = (uint8_t)layers[i];
        op.data.targets.levels[i] = (uint8_t)levels[i];
    }
    if (append_metered(replay, recording, &op, 76 + 32 * present + (x[4] ? 108 : 0),
                       x[4] ? 16 : 0) != NVN_FRONT_HANDLED)
        return NVN_FRONT_BOUNDARY;
    memcpy(recording->targets, targets, sizeof targets);
    memcpy(recording->target_layers, layers, sizeof layers);
    memcpy(recording->target_levels, levels, sizeof levels);
    recording->target_count = count;
    recording->depth_target = x[4];
    recording->depth_level = depth_level;
    recording->depth_layer = depth_layer;
    recording->invalid_depth_view = invalid_depth_view;
    if (present || x[4]) {
        replay->inherit.targets_valid = true;
        replay->inherit.device = recording->device;
        memcpy(replay->inherit.targets, targets, sizeof targets);
        memcpy(replay->inherit.target_layers, layers, sizeof layers);
        memcpy(replay->inherit.target_levels, levels, sizeof levels);
        replay->inherit.target_count = count;
        replay->inherit.depth_target = invalid_depth_view ? 0 : x[4];
        replay->inherit.depth_level = depth_level;
        replay->inherit.depth_layer = depth_layer;
    }
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind set_scratch(NvnReplay *replay, const uint64_t x[32])
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording || x[2] > INT64_MAX || x[3] > SIZE_MAX)
        return NVN_FRONT_INVALID_GUEST;
    NvnFrontPoolConfig pool;
    if (!nvn_front_get_pool(replay->config.front, x[1], &pool) || pool.device != recording->device ||
        x[2] > pool.size || x[3] > pool.size - x[2] || x[2] > UINT64_MAX - pool.storage)
        return NVN_FRONT_INVALID_GUEST;
    if (!charge_recording(replay, recording, 0, 16))
        return NVN_FRONT_BOUNDARY;
    /* The guest owns this allocation. Vulkan derives scratch for the translated
       shader from its pipeline, with no application scratch binding. */
    recording->scratch = (BufferRange){pool.storage + x[2], (size_t)x[3]};
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind set_descriptor_pool(NvnReplay *replay, const uint64_t x[32], bool sampler)
{
    Recording *recording = *find_recording(replay, x[0]);
    NvnFrontDescriptorPoolInfo pool;
    if (!recording || !nvn_front_get_descriptor_pool(replay->config.front, x[1], sampler, &pool) ||
        pool.device != recording->device)
        return NVN_FRONT_INVALID_GUEST;
    const Operation op = {.kind = sampler ? OP_SAMPLER_POOL : OP_TEXTURE_POOL, .data.pool = x[1]};
    if (append_metered(replay, recording, &op, 0, 16) != NVN_FRONT_HANDLED)
        return NVN_FRONT_BOUNDARY;
    if (sampler)
        recording->sampler_pool = replay->inherit.sampler_pool = x[1];
    else
        recording->texture_pool = replay->inherit.texture_pool = x[1];
    return NVN_FRONT_HANDLED;
}

typedef enum { COMPUTE_UNSUPPORTED, COMPUTE_RESET_COUNTER, COMPUTE_CLUSTERED_LIGHTS } ComputeAbi;

static ComputeAbi compute_abi(const PokopiaVkProgramStage *stage)
{
    if (!stage->hash || !stage->resources)
        return COMPUTE_UNSUPPORTED;
    /* The pinned Switch 2 c[0] table places the first UBO descriptor at
       0x10 and SSBOs 0 and 1 at 0x20 and 0x30. The texture handles begin
       at 0x40. Cache resource offsets are word indices. */
    if (!strcmp(stage->hash, "082274fc8b17c887") &&
        !strcmp(stage->resources, "cb3=s0b4 sb[c0+0xc]=s1b0"))
        return COMPUTE_RESET_COUNTER;
    if (!strcmp(stage->hash, "b81c48ff486acef4") &&
        !strcmp(stage->resources, "cb3=s0b4 sb[c0+0xc]=s1b0 sb[c0+0x8]=s1b1 "
                                 "texTextureBuffer[c0:16]=s2b64 texTextureBuffer[c0:18]=s2b65"))
        return COMPUTE_CLUSTERED_LIGHTS;
    return COMPUTE_UNSUPPORTED;
}

static bool get_program(NvnFront *front, uint64_t device, uint64_t address, NvnFrontProgramInfo *program)
{
    return nvn_front_get_program(front, address, program) && program->device == device &&
           (program->linked || program->has_unavailable_shader);
}

static bool require_program_stage(NvnFront *front, uint64_t device, uint64_t address, NvnShaderStage stage,
                                  NvnFrontProgramInfo *program, PokopiaVkProgramStage *info)
{
    return get_program(front, device, address, program) &&
           pokopia_vk_program_require_stage(program->native, stage, info);
}

/* R74: set by the loader; bind_compute_program says why it declines. */
FILE *nvn_replay_error_log;

static NvnFrontReplyKind bind_compute_program(NvnReplay *replay, Recording *recording,
                                             uint64_t address, uint32_t stages, const PokopiaVkProgram *program)
{
    NvnFrontCommandBufferInfo command;
    if (!nvn_front_get_command_buffer(replay->config.front, recording->encoder, &command))
        return NVN_FRONT_INVALID_GUEST;
    PokopiaVkProgramStage stage;
    if (stages != (1u << NVN_SHADER_COMPUTE))
        return NVN_FRONT_BOUNDARY;
    if (!pokopia_vk_program_stage(program, NVN_SHADER_COMPUTE, &stage)) {
        /* R74: a compute shader missing from the translated cache (the game
         * world uses some) is bound anyway; its dispatches are dropped at
         * record time. R73 stopped the game here. */
        note_skip("compute program not translated; its dispatches are skipped");
        ++skip_counts[SKIP_BIND];
    } else {
        /* R55: bind compute programs whose resource layout the bridge does not
         * model; record_dispatch()/run_compute() skip their dispatches. */
        /* 1.3.2: only when the general path cannot take it either; it runs most of these, and the count made
         * every player's log list ~26 "unsupported" compute shaders. run_compute_generic() counts its own skips. */
        if (compute_abi(&stage) == COMPUTE_UNSUPPORTED && (!stage.resources || !replay->config.compute_generic)) {
            note_skipped_shader(NVN_SHADER_COMPUTE, stage.hash);
            ++skip_counts[SKIP_BIND];
        }
        for (unsigned i = 0; i < NVN_SHADER_COMPUTE; ++i)
            if (pokopia_vk_program_stage(program, i, &stage)) {
                if (nvn_replay_error_log)
                    fprintf(nvn_replay_error_log, "bind compute program %#llx: also has stage %u\n",
                            (unsigned long long)address, i);
                return NVN_FRONT_BOUNDARY;
            }
    }

    const uint8_t *encoder = replay->config.read_guest(replay->config.opaque, recording->encoder, 0xa9);
    if (!encoder)
        return NVN_FRONT_INVALID_GUEST;
    /* SDK 0x5ff6e0 writes a 16-byte program control record in the
       ordinary recording mode. Inline compute programs need distinct
       packets and remain a boundary. */
    /* R74: the game world binds compute programs in recording modes 1 and 4
     * (control-record modes) too; charged as the same 16-byte control record
     * (inferred). Other modes still decline. */
    const bool control_mode = !command.recording_mode || command.recording_mode == 1 || command.recording_mode == 4;
    if (control_mode && command.recording_mode)
        note_skip("compute program bound in recording mode 1/4, charged 16 control bytes (inferred)");
    if (encoder[NVN_FRONT_CB_DEVICE_FLAG] || !control_mode || !charge_recording(replay, recording, 0, 16)) {
        /* A pending memory request is the normal grow-and-retry path, not a decline. */
        if (nvn_replay_error_log && !replay->memory_request.function) {
            fprintf(nvn_replay_error_log, "bind compute program %#llx declined: inline=%u recording_mode=%u%s\n",
                    (unsigned long long)address, encoder[NVN_FRONT_CB_DEVICE_FLAG], (unsigned)command.recording_mode,
                    encoder[NVN_FRONT_CB_DEVICE_FLAG] || command.recording_mode ? "" : " (command memory charge failed)");
            fflush(nvn_replay_error_log);
        }
        return NVN_FRONT_BOUNDARY;
    }
    recording->program[NVN_SHADER_COMPUTE] = address;
    return NVN_FRONT_HANDLED;
}

static bool supported_graphics_shader(unsigned stage, const char *hash)
{
    if (stage == NVN_SHADER_VERTEX)
        return !strcmp(hash, "821538a4398f85a7") || !strcmp(hash, "70b2ae4bef0dfe46") ||
               !strcmp(hash, "a26763a4bdd7b361");
    if (stage == NVN_SHADER_FRAGMENT)
        return !strcmp(hash, "7587f31f1945afaf") || !strcmp(hash, "9f3f4772c2ad7edc") ||
               !strcmp(hash, "42c917e6eb2c6411") || !strcmp(hash, "1c913e7b97e7e999") ||
               !strcmp(hash, "ff03fa7b63a79526") || !strcmp(hash, "c4664b38f6a87835") ||
               !strcmp(hash, "2db3327d9fbc5bb3");
    return false;
}

static NvnFrontReplyKind bind_program(NvnReplay *replay, const uint64_t x[32])
{
    Recording *recording = *find_recording(replay, x[0]);
    uint32_t stages = (uint32_t)x[2];
    NvnFrontProgramInfo program = {0};
    if (!recording || (stages & ~((1u << PROGRAM_STAGES) - 1)) ||
        (x[1] && !get_program(replay->config.front, recording->device, x[1], &program)))
        return NVN_FRONT_INVALID_GUEST;
    /* Supported graphics pairs bind the pinned SDK's vertex and
       fragment program packets. No compute packet is emitted here. */
    const size_t enable_bytes[] = {28, 60};
    const size_t disable_bytes[] = {4, 8, 8, 20, 4, 0};
    if (x[1] && (stages & (1u << NVN_SHADER_COMPUTE)))
        return bind_compute_program(replay, recording, x[1], stages, program.native);
    size_t bytes = 0;
    uint32_t bound_stages = 0;
    bool skipped = false;
    for (unsigned stage = 0; stage < PROGRAM_STAGES; ++stage) {
        PokopiaVkProgramStage info;
        const bool registered = x[1] && pokopia_vk_program_stage(program.native, stage, &info);
        const bool requested = (stages & (1u << stage)) != 0;
        /* R50: bind unsupported shaders anyway. run_draw() skips any draw
         * that uses one, so the game keeps running with that draw missing. */
        /* R78: no per-bind check against the strict path's shader list (a
         * linear note search on every bind); draws go to the general path. */
        if (!requested)
            continue;
        if (registered) {
            if (stage > NVN_SHADER_FRAGMENT)
                return NVN_FRONT_BOUNDARY;
            bound_stages |= 1u << stage;
            bytes += enable_bytes[stage];
        } else {
            bytes += disable_bytes[stage];
        }
    }
    if (!charge_recording(replay, recording, bytes, 0))
        return NVN_FRONT_BOUNDARY;
    if (skipped)
        ++skip_counts[SKIP_BIND];
    for (unsigned stage = 0; stage < PROGRAM_STAGES; ++stage)
        if (stages & (1u << stage))
            recording->program[stage] = bound_stages & (1u << stage) ? x[1] : 0;
    return NVN_FRONT_HANDLED;
}

/* Encoders on several threads record at once (nvn_replay_record_shared) and leave their bindings here for the
 * others. Most repeat what is there; those must not take the cache line from the other threads. */
static void inherit_word(uint64_t *slot, uint64_t value)
{
    if (__atomic_load_n(slot, __ATOMIC_RELAXED) != value)
        __atomic_store_n(slot, value, __ATOMIC_RELAXED);
}

static void inherit_range(BufferRange *slot, BufferRange value)
{
    inherit_word(&slot->address, value.address);
    inherit_word((uint64_t *)&slot->size, value.size);
}

static BufferRange inherited_range(const BufferRange *slot)
{
    return (BufferRange){__atomic_load_n(&slot->address, __ATOMIC_RELAXED),
                         __atomic_load_n(&slot->size, __ATOMIC_RELAXED)};
}

static NvnFrontReplyKind bind_texture(NvnReplay *replay, const uint64_t x[32])
{
    Recording *r = *find_recording(replay, x[0]);
    const uint32_t stage = (uint32_t)x[1], slot = (uint32_t)x[2];
    if (!r || stage >= PROGRAM_STAGES || slot >= TEXTURE_SLOTS)
        return NVN_FRONT_INVALID_GUEST;
    const uint8_t *encoder = replay->config.read_guest(replay->config.opaque, x[0], 0xa9);
    if (!encoder)
        return NVN_FRONT_INVALID_GUEST;
    /* NVN2 BindTexture 0x6022e0 writes 16 bytes for a graphics stage,
       plus a command word when encoder flag 0x13 bit 3 is set.
       Compute uses an inline command or a control record. */
    const bool compute = stage == NVN_SHADER_COMPUTE;
    const size_t command_bytes = compute ? (encoder[NVN_FRONT_CB_DEVICE_FLAG] ? 12 : 0) : (encoder[0x13] & 8 ? 20 : 16);
    const TextureBinding binding = {.handle = x[3], .stage = (uint8_t)stage, .slot = (uint8_t)slot};
    const size_t used = r->used, last = r->last_size;
    if (!append_payload(replay, r, OP_TEXTURE_HANDLE, &binding, TEXTURE_BINDING_BYTES))
        return NVN_FRONT_BOUNDARY;
    if (!charge_recording(replay, r, command_bytes, compute && !command_bytes ? 16 : 0)) {
        r->used = used;
        --r->count;
        r->last_size = last;
        return NVN_FRONT_BOUNDARY;
    }
    r->textures_bound[stage] |= 1u << slot;
    r->textures[stage][slot] = x[3];
    if (stage < NVN_SHADER_COMPUTE)
        inherit_word(&replay->inherit.textures[stage][slot], x[3]);
    return NVN_FRONT_HANDLED;
}

/* BindImage has the same guest charge as BindTexture. Fragment image
 * setters must reach cached draws in submission order, including unbinds. */
static NvnFrontReplyKind bind_image(NvnReplay *replay, const uint64_t x[32])
{
    Recording *r = *find_recording(replay, x[0]);
    const uint32_t stage = (uint32_t)x[1], slot = (uint32_t)x[2];
    if (!r || stage >= PROGRAM_STAGES || slot >= TEXTURE_SLOTS)
        return NVN_FRONT_INVALID_GUEST;
    const uint8_t *encoder = replay->config.read_guest(replay->config.opaque, x[0], 0xa9);
    if (!encoder)
        return NVN_FRONT_INVALID_GUEST;
    const bool compute = stage == NVN_SHADER_COMPUTE;
    const size_t command_bytes = compute ? (encoder[NVN_FRONT_CB_DEVICE_FLAG] ? 12 : 0) : (encoder[0x13] & 8 ? 20 : 16);
    if (stage == NVN_SHADER_FRAGMENT && slot < 8) {
        const Operation op = {.kind = OP_PASS_IMAGE, .data.image = {
            .handle = x[3], .stage = NVN_SHADER_FRAGMENT, .slot = (uint8_t)slot}};
        if (append_metered(replay, r, &op, command_bytes, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
    } else if (!charge_recording(replay, r, command_bytes, compute && !command_bytes ? 16 : 0)) {
        return NVN_FRONT_BOUNDARY;
    }
    /* R73: compute images are bound for the general compute path. */
    if (compute && slot < 8) {
        r->compute_images[slot] = x[3];
    } else if (stage == NVN_SHADER_FRAGMENT && slot < 8) {
        r->fragment_images[slot] = replay->inherit.fragment_images[slot] = x[3];
        r->fragment_image_mask |= (uint8_t)(1u << slot);
        replay->inherit.fragment_image_mask |= (uint8_t)(1u << slot);
        static unsigned logged;
        if (nvn_replay_error_log && logged < 8) {
            ++logged;
            fprintf(nvn_replay_error_log, "NVN fragment BindImage slot=%u id=%u\n", slot, (uint32_t)x[3]);
        }
    } else {
        note_skip("BindImage: unsupported shader stage or image slot");
    }
    return NVN_FRONT_HANDLED;
}

/* Record explicit unbinds as well. A secondary list may be reused with
 * several sets of constants. Only a missing setter can use the snapshot.
 * Treat an array as one transaction if a memory callback requests a retry. */
static bool record_uniform_ranges(NvnReplay *replay, Recording *r, unsigned stage, unsigned first,
                                  const BufferRange *ranges, unsigned count, size_t commands, size_t controls)
{
    const size_t used = r->used, entries = r->count, last = r->last_size;
    Operation op = {.kind = OP_UNIFORM};
    op.data.binding.stage = stage;
    for (unsigned i = 0; i < count; ++i) {
        op.data.binding.slot = first + i;
        op.data.binding.range = ranges[i];
        if (!append_operation(replay, r, &op))
            goto rollback;
    }
    if (charge_recording(replay, r, commands, controls))
        return true;
rollback:
    r->used = used;
    r->count = entries;
    r->last_size = last;
    return false;
}

static NvnFrontReplyKind bind_compute_buffer(NvnReplay *replay, Recording *recording,
                                            const uint64_t x[32], bool uniform)
{
    const uint32_t slot = (uint32_t)x[2];
    if (!recording || slot >= (uniform ? UNIFORM_BUFFERS : COMPUTE_STORAGE_SLOTS) || x[4] > UINT32_MAX)
        return NVN_FRONT_INVALID_GUEST;
    const uint8_t *encoder = replay->config.read_guest(replay->config.opaque, recording->encoder, 0xa9);
    if (!encoder)
        return NVN_FRONT_INVALID_GUEST;
    /* Both SDK compute binds reserve 20 inline command bytes or a
       24-byte control record. The native packets carry a 32-bit size. */
    const BufferRange range = {x[3], (size_t)x[4]};
    const size_t cmd = encoder[NVN_FRONT_CB_DEVICE_FLAG] ? 20 : 0;
    const size_t ctl = cmd ? 0 : 24;
    if (uniform ? !record_uniform_ranges(replay, recording, NVN_SHADER_COMPUTE, slot, &range, 1, cmd, ctl) :
                  !charge_recording(replay, recording, cmd, ctl))
        return NVN_FRONT_BOUNDARY;
    BufferRange *slots = uniform ? recording->uniform[NVN_SHADER_COMPUTE] : recording->compute_storage;
    slots[slot] = (BufferRange){x[3], (size_t)x[4]};
    return NVN_FRONT_HANDLED;
}

/* Keep the guest's slots distinct from the translator's Vulkan binding numbers. */
static NvnFrontReplyKind bind_storage_buffers(NvnReplay *replay, const uint64_t x[32], bool array)
{
    Recording *r = *find_recording(replay, x[0]);
    const uint32_t stage = (uint32_t)x[1], first = (uint32_t)x[2], count = array ? (uint32_t)x[3] : 1;
    if (!r || stage >= PROGRAM_STAGES || first > COMPUTE_STORAGE_SLOTS || count > COMPUTE_STORAGE_SLOTS - first)
        return NVN_FRONT_INVALID_GUEST;
    if (stage == NVN_SHADER_COMPUTE && !array)
        return bind_compute_buffer(replay, r, x, false);
    BufferRange pending[COMPUTE_STORAGE_SLOTS];
    if (array && count) {
        const uint8_t *ranges = replay->config.read_guest(replay->config.opaque, x[4], count * 16u);
        if (!ranges)
            return NVN_FRONT_INVALID_GUEST;
        for (uint32_t i = 0; i < count; ++i) {
            uint64_t address, size;
            memcpy(&address, ranges + i * 16u, 8);
            memcpy(&size, ranges + i * 16u + 8, 8);
            if (size > UINT32_MAX)
                return NVN_FRONT_INVALID_GUEST;
            pending[i] = (BufferRange){address, (size_t)size};
        }
    } else if (!array) {
        if (x[4] > UINT32_MAX)
            return NVN_FRONT_INVALID_GUEST;
        pending[0] = (BufferRange){x[3], (size_t)x[4]};
    }
    /* Keep the existing graphics command charge. A compute array records one range per slot. */
    size_t command = 16u * count, control = 0;
    if (stage == NVN_SHADER_COMPUTE && count) {
        const uint8_t *encoder = replay->config.read_guest(replay->config.opaque, r->encoder, 0xa9);
        if (!encoder)
            return NVN_FRONT_INVALID_GUEST;
        command = encoder[NVN_FRONT_CB_DEVICE_FLAG] ? 20u * count : 0;
        control = command ? 0 : 24u * count;
    }
    if (count && !charge_recording(replay, r, command, control))
        return NVN_FRONT_BOUNDARY;
    if (stage == NVN_SHADER_COMPUTE) {
        memcpy(r->compute_storage + first, pending, count * sizeof pending[0]);
    } else if (stage <= NVN_SHADER_FRAGMENT) {
        memcpy(r->graphics_storage[stage] + first, pending, count * sizeof pending[0]);
        memcpy(replay->inherit.graphics_storage[stage] + first, pending, count * sizeof pending[0]);
        r->graphics_storage_bound[stage] |= (uint16_t)(((1u << count) - 1u) << first);
    } else {
        note_skip("storage binding for unsupported graphics stage");
    }
    return NVN_FRONT_HANDLED;
}

static void snapshot_draw_storage(const NvnReplay *replay, const Recording *r, Draw *draw)
{
    draw->fragment_image_mask = r->fragment_image_mask | replay->inherit.fragment_image_mask;
    for (unsigned i = 0; i < 8; ++i)
        draw->fragment_images[i] = (r->fragment_image_mask & (1u << i)) ?
            r->fragment_images[i] : replay->inherit.fragment_images[i];
    for (unsigned stage = 0; stage < 2; ++stage)
        for (unsigned i = 0; i < COMPUTE_STORAGE_SLOTS; ++i)
            draw->graphics_storage[stage][i] = (r->graphics_storage_bound[stage] & (1u << i)) ?
                r->graphics_storage[stage][i] : replay->inherit.graphics_storage[stage][i];
}

static NvnFrontReplyKind bind_buffers(NvnReplay *replay, const uint64_t x[32], bool uniform, bool array)
{
    Recording *recording = *find_recording(replay, x[0]);
    uint32_t stage = uniform ? (uint32_t)x[1] : 0;
    const uint64_t *args = x + (uniform ? 2 : 1);
    uint32_t first = (uint32_t)args[0], count = array ? (uint32_t)args[1] : 1;
    uint32_t slots = uniform ? UNIFORM_BUFFERS : VERTEX_BUFFERS;
    if (!recording || stage >= PROGRAM_STAGES || first > slots || count > slots - first)
        return NVN_FRONT_INVALID_GUEST;
    if (uniform && stage == NVN_SHADER_COMPUTE)
        return array ? NVN_FRONT_BOUNDARY : bind_compute_buffer(replay, recording, x, true);
    BufferRange *bindings = uniform ? recording->uniform[stage] : recording->vertex;
    if (!count) {
        if (uniform && !charge_recording(replay, recording, 8, 0))
            return NVN_FRONT_BOUNDARY;
        return NVN_FRONT_HANDLED;
    }
    if (!array) {
        if (args[2] > SIZE_MAX)
            return NVN_FRONT_INVALID_GUEST;
        const size_t bytes = uniform ? (args[2] ? 20 : 12) : 24;
        const BufferRange range = {args[1], (size_t)args[2]};
        if (uniform ? !record_uniform_ranges(replay, recording, stage, first, &range, 1, bytes, 0) :
                      !charge_recording(replay, recording, bytes, 0))
            return NVN_FRONT_BOUNDARY;
        bindings[first] = range;
        if (uniform)
            inherit_range(&replay->inherit.uniform[stage][first], range);
        return NVN_FRONT_HANDLED;
    }
    const uint8_t *ranges = replay->config.read_guest(replay->config.opaque, args[2], count * 16u);
    if (!ranges)
        return NVN_FRONT_INVALID_GUEST;
    BufferRange pending[VERTEX_BUFFERS > UNIFORM_BUFFERS ? VERTEX_BUFFERS : UNIFORM_BUFFERS];
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t address, size;
        memcpy(&address, ranges + i * 16u, sizeof address);
        memcpy(&size, ranges + i * 16u + sizeof address, sizeof size);
        if (size > SIZE_MAX)
            return NVN_FRONT_INVALID_GUEST;
        pending[i] = (BufferRange){address, (size_t)size};
    }
    if (uniform ? !record_uniform_ranges(replay, recording, stage, first, pending, count, 8 + 8 * count, 0) :
                  !charge_recording(replay, recording, 8 + 16 * count, 0))
        return NVN_FRONT_BOUNDARY;
    memcpy(bindings + first, pending, count * sizeof pending[0]);
    if (uniform)
        memcpy(replay->inherit.uniform[stage] + first, pending, count * sizeof pending[0]);
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind set_rectangle(NvnReplay *replay, const uint64_t x[32], bool viewport, bool array)
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    /* Z-A sets several viewports/scissors at once; the port renders with one, so the first is used. */
    if (array && (uint32_t)x[1] != 0)   /* Z-A: only viewport/scissor 0 is used; others are accepted */
        return charge_recording(replay, recording, 16, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    if (array && (uint32_t)x[2] == 0)
        return NVN_FRONT_BOUNDARY;
    if (viewport) {
        float next[4];
        if (array) {
            const void *rect = replay->config.read_guest(replay->config.opaque, x[3], sizeof recording->viewport);
            if (!rect)
                return NVN_FRONT_INVALID_GUEST;
            memcpy(next, rect, sizeof next);
        } else {
            for (unsigned i = 0; i < 4; ++i)
                next[i] = (float)(int32_t)x[i + 1];
        }
        Operation op = {.kind = OP_VIEWPORT};
        memcpy(op.data.viewport, next, sizeof next);
        if (append_metered(replay, recording, &op, 36, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
        memcpy(recording->viewport, next, sizeof next);
        recording->viewport_set = true;
        memcpy(replay->inherit.viewport, next, sizeof next);
        memcpy(replay->inherit.depth_range, recording->depth_range, sizeof recording->depth_range);
        replay->inherit.viewport_valid = true;
    } else {
        int32_t next[4];
        if (array) {
            const void *rect = replay->config.read_guest(replay->config.opaque, x[3], sizeof recording->scissor);
            if (!rect)
                return NVN_FRONT_INVALID_GUEST;
            memcpy(next, rect, sizeof next);
        } else {
            for (unsigned i = 0; i < 4; ++i)
                next[i] = (int32_t)x[i + 1];
        }
        Operation op = {.kind = OP_SCISSOR};
        memcpy(op.data.scissor, next, sizeof next);
        if (append_metered(replay, recording, &op, 12, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
        memcpy(recording->scissor, next, sizeof next);
        recording->scissor_set = true;
        memcpy(replay->inherit.scissor, next, sizeof next);
        replay->inherit.scissor_valid = true;
    }
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind bind_vertex_state(NvnReplay *replay, const uint64_t x[32], bool stream)
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    uint32_t count = (uint32_t)x[1];
    if (!count)
        return NVN_FRONT_HANDLED;
    const size_t rounded = (count + UINT64_C(1)) & ~UINT64_C(1);
    if (stream) {
        NvnFrontVertexStreamInfo streams[NVN_FRONT_MAX_VERTEX_STREAMS];
        if (!nvn_front_read_vertex_streams(replay->config.front, x[2], count, streams))
            return NVN_FRONT_INVALID_GUEST;
        uint32_t divisors = count;
        while (divisors && !streams[divisors - 1].divisor)
            --divisors;
        if (!charge_recording(replay, recording, 4 * (4 + rounded + ((divisors + 1u) & ~1u)), 0))
            return NVN_FRONT_BOUNDARY;
        memcpy(recording->streams, streams, count * sizeof streams[0]);
        recording->stream_count = count;
    } else {
        NvnFrontVertexAttribInfo attributes[NVN_FRONT_MAX_VERTEX_ATTRIBS];
        if (!nvn_front_read_vertex_attribs(replay->config.front, x[2], count, attributes))
            return NVN_FRONT_INVALID_GUEST;
        if (!charge_recording(replay, recording, 4 * (2 + rounded), 0))
            return NVN_FRONT_BOUNDARY;
        memcpy(recording->attributes, attributes, count * sizeof attributes[0]);
        recording->attribute_count = count;
    }
    return NVN_FRONT_HANDLED;
}

/* Name tests in the dispatch chains: the length first (one integer compare rejects nearly every name), then the
 * bytes. The chains ran ~70 libc strcmp calls on names sharing the 16-character "nvnCommandBuffer" prefix,
 * ~15% of the render thread's own time on the game's critical path (12-07). Needs name_len in scope. */
#define NAME_IS(lit) (name_len == sizeof(lit) - 1 && !memcmp(name, lit, sizeof(lit) - 1))

static NvnFrontReplyKind bind_raster_state(NvnReplay *replay, HotReplayCommand command, const uint64_t x[32])
{
    NvnFront *front = replay->config.front;
    Recording *r = *find_recording(replay, x[0]);
    if (command == HOT_BIND_COLOR) {
        NvnFrontColorInfo state;
        if (!r || !nvn_front_read_color(front, x[1], &state))
            return NVN_FRONT_INVALID_GUEST;
        const size_t bytes = (state.logic_op == 3 ? 8 : 12) + (state.alpha_func == 8 ? 4 : 8);
        const Operation op = {.kind = OP_PASS_COLOR, .data.color = {
            (uint8_t)state.blend_mask, state.logic_op != 3 || state.alpha_func != 8,
        }};
        if (append_metered(replay, r, &op, bytes, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
        r->blend_enable = (state.blend_mask & 1) != 0;
        r->blend_mask = state.blend_mask;
        r->unsupported_color = state.logic_op != 3 || state.alpha_func != 8;
        r->raster_bound |= 1;
        inherit_word(&replay->inherit.raster[RASTER_COLOR],
                     (RasterWord){.color = {1, r->blend_mask, r->unsupported_color}}.word);
    } else if (command == HOT_BIND_CHANNEL_MASK) {
        uint32_t masks;
        if (!r || !nvn_front_read_channel_masks(front, x[1], &masks))
            return NVN_FRONT_INVALID_GUEST;
        const Operation op = {.kind = OP_PASS_MASK, .data.masks = masks};
        if (append_metered(replay, r, &op, 20, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
        r->color_write_mask = masks & 15;
        r->color_write_masks = masks;
        r->raster_bound |= 2;
        inherit_word(&replay->inherit.raster[RASTER_CHANNELS], (RasterWord){.channels = {1, masks}}.word);
    } else if (command == HOT_BIND_POLYGON) {
        NvnFrontPolygonInfo state;
        if (!r || !nvn_front_read_polygon(front, x[1], &state))
            return NVN_FRONT_INVALID_GUEST;
        if (!charge_recording(replay, r, state.cull_face ? 24 : 20, 0))
            return NVN_FRONT_BOUNDARY;
        r->cull = state.cull_face;
        r->front_face = state.front_face;
        r->polygon_mode = state.mode;
        /* R73: NVN PolygonOffsetEnable POINT 1, LINE 2, FILL 4. Only filled
         * polygons are drawn, so the fill offset becomes a depth bias in the
         * general path; the pinned path still declines any offset. */
        r->polygon_offset_fill = (state.offset_enables & 4u) != 0;
        r->unsupported_polygon = false;
        r->raster_bound |= 4;
        inherit_word(&replay->inherit.raster[RASTER_POLYGON],
                     (RasterWord){.polygon = {1, r->cull, r->front_face, r->polygon_mode, r->polygon_offset_fill}}.word);
    } else if (command == HOT_BIND_DEPTH_STENCIL) {
        NvnFrontDepthStencilInfo state;
        if (!r || !nvn_front_read_depth_stencil(front, x[1], &state))
            return NVN_FRONT_INVALID_GUEST;
        const size_t bytes = (state.depth_test ? 12 : 4) + (state.stencil_test ? 8 : 4);
        const Operation op = {.kind = OP_PASS_DEPTH, .data.depth = {
            state.depth_test, state.depth_write, (uint8_t)state.depth_func,
        }};
        if (append_metered(replay, r, &op, bytes, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
        r->depth_test = state.depth_test;
        r->depth_write = state.depth_write;
        r->depth_func = state.depth_func;
        r->stencil_test = state.stencil_test;
        r->stencil_faces[0] = state.front;
        r->stencil_faces[1] = state.back;
        r->raster_bound |= 8;
        inherit_word(&replay->inherit.raster[RASTER_DEPTH],
                     (RasterWord){.depth = {1, r->depth_test, r->depth_write, r->stencil_test, r->depth_func,
                                            pack_stencil(state.front), pack_stencil(state.back)}}.word);
    } else if (command == HOT_BIND_MULTISAMPLE) {
        NvnFrontMultisampleInfo state;
        if (!r || !nvn_front_read_multisample(front, x[1], &state))
            return NVN_FRONT_INVALID_GUEST;
        /* Single-sample targets still use alpha-to-coverage. It contributes
         * a one-bit coverage mask. Keep the setter in submission order so
         * secondary lists can both inherit and turn it off. */
        const Operation op = {.kind = OP_PASS_COVERAGE, .data.coverage = state.alpha_to_coverage};
        if (append_metered(replay, r, &op, state.raster_samples > state.samples ? 92 : 80, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
        r->unsupported_multisample = state.samples > 1 || state.raster_samples > 1;
        if (r->unsupported_multisample) {
            char note[128];
            snprintf(note, sizeof note, "multisample enabled=%u alpha=%u samples=%u raster=%u",
                     (unsigned)state.enabled, (unsigned)state.alpha_to_coverage,
                     (unsigned)state.samples, (unsigned)state.raster_samples);
            note_skip(note);
        }
    } else if (command == HOT_BIND_BLEND) {
        NvnFrontBlendInfo state;
        if (!r || !nvn_front_read_blend(front, x[1], &state))
            return NVN_FRONT_INVALID_GUEST;
        const Operation op = {.kind = OP_PASS_BLEND, .data.blend = {
            (uint8_t)state.target, (uint8_t)state.src_rgb, (uint8_t)state.dst_rgb,
            (uint8_t)state.src_alpha, (uint8_t)state.dst_alpha,
            (uint8_t)state.rgb_equation, (uint8_t)state.alpha_equation,
        }};
        if (state.advanced_mode || state.target >= COLOR_TARGETS ||
            append_metered(replay, r, &op, 40, 0) != NVN_FRONT_HANDLED)
            return NVN_FRONT_BOUNDARY;
        if (!state.target) {
            r->blend = state;
            r->blend_bound = true;
            inherit_word(&replay->inherit.blend_device, r->device);
            inherit_word(&replay->inherit.raster[RASTER_BLEND],
                         (RasterWord){.blend = {1, state.src_rgb, state.dst_rgb, state.src_alpha, state.dst_alpha,
                                                state.rgb_equation, state.alpha_equation}}.word);
        }
    } else {
        return NVN_FRONT_NOT_OURS;
    }
    return NVN_FRONT_HANDLED;
}

/* The colour state controls enable/masks independently of BindBlendState.
 * Secondary buffers may omit the latter even when blending is enabled. */
static NvnFrontBlendInfo snapshot_blend(const NvnReplay *replay, const Recording *r)
{
    if (r->blend_bound)
        return r->blend;
    const RasterWord last = {__atomic_load_n(&replay->inherit.raster[RASTER_BLEND], __ATOMIC_RELAXED)};
    if (last.blend.bound && __atomic_load_n(&replay->inherit.blend_device, __ATOMIC_RELAXED) == r->device)
        return (NvnFrontBlendInfo){ .src_rgb = last.blend.src_rgb, .dst_rgb = last.blend.dst_rgb,
                                    .src_alpha = last.blend.src_alpha, .dst_alpha = last.blend.dst_alpha,
                                    .rgb_equation = last.blend.rgb_equation,
                                    .alpha_equation = last.blend.alpha_equation };
    /* BLEND_DEFAULTS in nvn_front.c (0x01020102110c0000): ONE, ZERO, ADD. */
    return (NvnFrontBlendInfo){ .src_rgb = 2, .dst_rgb = 1, .src_alpha = 2, .dst_alpha = 1,
                               .rgb_equation = 1, .alpha_equation = 1 };
}

static NvnFrontReplyKind set_depth_range(NvnReplay *replay, const uint64_t x[32], const uint32_t float_args[2])
{
    Recording *r = *find_recording(replay, x[0]);
    if (!r)
        return NVN_FRONT_INVALID_GUEST;
    const void *range = float_args;
    if (!range) {
        if ((uint32_t)x[1] != 0 || (uint32_t)x[2] != 1)
            return NVN_FRONT_BOUNDARY;
        range = replay->config.read_guest(replay->config.opaque, x[3], sizeof r->depth_range);
    }
    if (!range)
        return NVN_FRONT_INVALID_GUEST;
    Operation op = {.kind = OP_DEPTH_RANGE};
    memcpy(op.data.depth_range, range, sizeof op.data.depth_range);
    if (append_metered(replay, r, &op, 28, 0) != NVN_FRONT_HANDLED)
        return NVN_FRONT_BOUNDARY;
    memcpy(r->depth_range, range, sizeof r->depth_range);
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind record_barrier(NvnReplay *replay, const uint64_t x[32])
{
    enum {
        ORDER_PRIMITIVES = 0x1, ORDER_FRAGMENTS = 0x2,
        ORDER_INDIRECT_DATA = 0x8, INVALIDATE_TEXTURE = 0x10, INVALIDATE_SHADER = 0x20,
    };
    Recording *r = *find_recording(replay, x[0]);
    NvnFrontCommandBufferInfo command;
    if (!r || !nvn_front_get_command_buffer(replay->config.front, x[0], &command))
        return NVN_FRONT_INVALID_GUEST;
    const uint32_t flags = (uint32_t)x[1];
    /* R56: accept any mix of the ordering and invalidation bits. The SDK sizes
     * below were confirmed for 0, 0x3, 0x10, 0x12 and 0x21; every confirmed
     * case fits "an extra word when an ordering bit meets an invalidation
     * bit", which is assumed for the rest (first seen 0x11) and noted. */
    const uint32_t ordering = ORDER_PRIMITIVES | ORDER_FRAGMENTS, invalidation = INVALIDATE_TEXTURE | INVALIDATE_SHADER;
    const bool confirmed = !flags || flags == (ORDER_PRIMITIVES | ORDER_FRAGMENTS) || flags == INVALIDATE_TEXTURE ||
        flags == (ORDER_FRAGMENTS | INVALIDATE_TEXTURE) || flags == (ORDER_PRIMITIVES | INVALIDATE_SHADER) ||
        flags == ORDER_INDIRECT_DATA;
    /* R75: the world also sends ORDER_INDIRECT_DATA mixed with other bits
     * (first seen 0x39). Sized as the other bits' packet plus the indirect
     * split below (inferred). */
    const bool indirect_mix = (flags & ORDER_INDIRECT_DATA) && flags != ORDER_INDIRECT_DATA &&
        !(flags & ~(ordering | invalidation | ORDER_INDIRECT_DATA));
    if (!confirmed && !indirect_mix && (flags & ~(ordering | invalidation)))
        return NVN_FRONT_BOUNDARY;
    if (command.recording_mode == 1 || command.recording_mode == 4) {
        /* R74: the game world records barriers in the control-record modes;
         * a boundary here stopped the game. Charged as one 16-byte control
         * record, like the compute program bind (inferred, not confirmed
         * against the SDK writer). Replay already orders every operation. */
        note_skip("barrier in recording mode 1/4 charged 16 control bytes (inferred)");
        return charge_recording(replay, r, 0, 16) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    if (!confirmed) {
        char note[112];
        snprintf(note, sizeof note, "barrier flags=%#x sized by the inferred extra-word rule", flags);
        note_skip(note);
    }
    /* Each preceding draw or transfer retires before replay executes the next
       operation. Image operations establish their own access scope. Shader code
       is immutable on the host, and replay uploads shader buffers per operation. */
    /* The native writer at sdk+0x61cb70 emits an extra word for either of
       these flag pairs. The primitives/fragments pair uses the base size. */
    /* An empty mask skips the ordering word, but still emits the SDK's
       barrier prologue and epilogue. */
    const size_t base_bytes = (command.recording_mode > 4 ? 16 : 24) - (flags ? 0 : 4);
    const bool extra_word = (flags & ordering) && (flags & invalidation);
    const size_t bytes = command.recording_mode == 2 ? 0 : base_bytes + (extra_word ? 4 : 0);
    if ((flags == ORDER_INDIRECT_DATA || indirect_mix) && bytes) {
        /* SDK bit 3 splits the commands around an 8-byte control record
           and closes two segments, leaving the final packet in a new segment.
           Replay waits for GPU writes and copies them to canonical guest
           memory before any following operation can read indirect data. */
        if (!charge_memory(replay, r->encoder, bytes, 2 * 32 + 8))
            return NVN_FRONT_BOUNDARY;
        r->command_segment = true;
        return NVN_FRONT_HANDLED;
    }
    return charge_recording(replay, r, bytes, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
}

static NvnFrontReplyKind disable_tiled_cache(NvnReplay *replay, const uint64_t x[32])
{
    Recording *r = *find_recording(replay, x[0]);
    if (!r)
        return NVN_FRONT_INVALID_GUEST;
    if ((uint32_t)x[1] > 8)   /* Z-A: every tiled-cache action (enable, flush, ...) is accepted; there is no tiled cache */
        return NVN_FRONT_BOUNDARY;
    /* NVN disables its tile cache here. Our draws use separate rendering
       scopes and retire their attachment writes between operations. */
    return charge_recording(replay, r, 4, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
}

static NvnFrontReplyKind set_stencil_value(NvnReplay *replay, const uint64_t x[32], unsigned field)
{
    Recording *r = *find_recording(replay, x[0]);
    uint32_t faces = (uint32_t)x[1];
    if (!r || (faces & ~3u))
        return NVN_FRONT_INVALID_GUEST;
    size_t bytes = (faces & 1 ? 4 : 0) + (faces & 2 ? 4 : 0);
    if (!charge_recording(replay, r, bytes, 0))
        return NVN_FRONT_BOUNDARY;
    for (unsigned face = 0; face < 2; ++face)
        if (faces & (1u << face))
            r->stencil[field][face] = (uint8_t)x[2];
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind disable_raster_option(NvnReplay *replay, const uint64_t x[32], size_t bytes)
{
    Recording *r = *find_recording(replay, x[0]);
    if (!r)
        return NVN_FRONT_INVALID_GUEST;
    if ((uint8_t)x[1])
        return NVN_FRONT_BOUNDARY;
    return charge_recording(replay, r, bytes, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
}

static NvnFrontReplyKind set_polygon_offset(NvnReplay *replay, uint64_t encoder, const uint32_t float_args[3])
{
    Recording *r = *find_recording(replay, encoder);
    if (!r || !float_args)
        return NVN_FRONT_INVALID_GUEST;
    if (!charge_recording(replay, r, 24, 0))
        return NVN_FRONT_BOUNDARY;
    memcpy(r->polygon_offset, float_args, sizeof r->polygon_offset);
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind set_patch_size(NvnReplay *replay, const uint64_t x[32])
{
    Recording *r = *find_recording(replay, x[0]);
    uint32_t size = (uint32_t)x[1];
    if (!r || !size || size > 32)
        return NVN_FRONT_INVALID_GUEST;
    if (!charge_recording(replay, r, 4, 0))
        return NVN_FRONT_BOUNDARY;
    r->patch_size = size;
    return NVN_FRONT_HANDLED;
}

static VkRect2D clear_area(const Recording *recording, const NvnFrontTextureConfig *config);

/* Render resolution: a private copy of a vertex uniform buffer with its first
 * vec4 replaced (screen constants); one per uniform slot and thread, reused. */
static void patched_uniform(PokopiaGenericUniform *uniform, unsigned slot, const float first[4])
{
    static _Thread_local uint8_t *copies[POKOPIA_GENERIC_UNIFORMS];
    static _Thread_local size_t copy_bytes[POKOPIA_GENERIC_UNIFORMS];
    const size_t bytes = uniform->data.bytes;
    if (slot >= POKOPIA_GENERIC_UNIFORMS || bytes > 64 * 1024)
        return;
    if (bytes > copy_bytes[slot]) {
        uint8_t *grown = realloc(copies[slot], bytes);
        if (!grown)
            return;
        copies[slot] = grown;
        copy_bytes[slot] = bytes;
    }
    memcpy(copies[slot], uniform->data.data, bytes);
    memcpy(copies[slot], first, 4 * sizeof(float));
    uniform->data.data = copies[slot];
}

static NvnFrontReplyKind record_clear(NvnReplay *replay, const uint64_t x[32])
{
    Recording *recording = *find_recording(replay, x[0]);
    uint32_t index = (uint32_t)x[1], mask = (uint32_t)x[3];
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    if (!mask)
        return NVN_FRONT_HANDLED;
    if (mask > 15)
        return NVN_FRONT_BOUNDARY;
    /* Z-A: a clear the bridge cannot do (unbound index, unsupported or layered target, partial lower-left area)
     * is skipped with a note instead of stopping the game. */
    const char *skip = NULL;
    NvnFrontTextureInfo texture;
    if (index >= recording->target_count || !recording->targets[index])
        skip = "clear of an unbound colour target skipped";
    else if (!get_color_target(replay, recording->device, recording->targets[index], &texture))
        skip = "clear of an unsupported colour target skipped";
    else if (texture.create_info.config.depth != 1)
        skip = "clear of a layered colour target skipped";
    const NvnFrontTextureConfig *config = skip ? NULL : &texture.create_info.config;
    const VkRect2D area = skip ? (VkRect2D){0} : clear_area(recording, config);
    if (!skip && (area.offset.x || area.offset.y || area.extent.width != config->width ||
                  area.extent.height != config->height)) {
        NvnFrontDeviceModes modes;
        if (!nvn_front_get_device_modes(replay->config.front, recording->device, &modes) ||
            modes.window_origin != NVN_FRONT_WINDOW_ORIGIN_UPPER_LEFT)
            skip = "partial clear with a lower-left origin skipped";
    }
    if (skip) {
        note_skip(skip);
        ++skip_counts[SKIP_CLEAR];
        return charge_recording(replay, recording, 28, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    Operation operation = { .kind = OP_CLEAR, .data.clear = {
        .address = recording->targets[index], .native = texture.native, .mask = mask, .area = area,
    } };
    const void *rgba = replay->config.read_guest(replay->config.opaque, x[2], sizeof operation.data.clear.rgba);
    if (!rgba)
        return NVN_FRONT_INVALID_GUEST;
    memcpy(operation.data.clear.rgba, rgba, sizeof operation.data.clear.rgba);
    NvnFrontCommandBufferInfo command;
    if (!nvn_front_get_command_buffer(replay->config.front, x[0], &command))
        return NVN_FRONT_INVALID_GUEST;
    const uint32_t command_bytes = command.recording_mode <= 4 ? 56 : 48;
    if (!area.extent.width || !area.extent.height)
        return charge_recording(replay, recording, command_bytes, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    return append_metered(replay, recording, &operation, command_bytes, 0);
}

static VkRect2D clear_area(const Recording *recording, const NvnFrontTextureConfig *config)
{
    if (!recording->scissor_set)
        return (VkRect2D){{0, 0}, {config->width, config->height}};
    const int32_t *scissor = recording->scissor;
    const int32_t x = scissor[0] < 0 ? 0 : scissor[0];
    const int32_t y = scissor[1] < 0 ? 0 : scissor[1];
    int64_t end_x = (int64_t)scissor[0] + scissor[2];
    int64_t end_y = (int64_t)scissor[1] + scissor[3];
    if (end_x > config->width)
        end_x = config->width;
    if (end_y > config->height)
        end_y = config->height;
    return (VkRect2D){{x, y}, {end_x > x ? (uint32_t)(end_x - x) : 0, end_y > y ? (uint32_t)(end_y - y) : 0}};
}

enum {
    COPY_LINEAR_FILTER = 0x1, COPY_MIRROR_MASK = 0x1c,
    /* An estimate: the SDK sizes this 2D-engine packet at run time. Like a
     * buffer copy, recording modes 1 and 4 spend control memory instead. */
    COPY_TEXTURE_COMMAND_BYTES = 128, COPY_TEXTURE_CONTROL_BYTES = 32,
};

/* Resolves one side of a texture copy. Returns false for a malformed guest
 * argument; sets *reason (and returns true) for a copy the bridge skips. */
static bool resolve_copy_side(NvnReplay *replay, uint64_t device, uint64_t texture, uint64_t view_address,
                              uint64_t region_address, NvnReplayTextureCopySide *side, const char **reason)
{
    *side = (NvnReplayTextureCopySide){0};
    if (!nvn_front_get_texture(replay->config.front, texture, &side->texture) ||
        side->texture.create_info.config.device != device)
        return false;
    const NvnFrontTextureConfig *config = &side->texture.create_info.config;
    if (!side->texture.native) {
        *reason = "copy texture: texture has no Vulkan image";
        return true;
    }
    side->volume = config->target == TARGET_3D;
    if (view_address) {
        const uint8_t *view = replay->config.read_guest(replay->config.opaque, view_address, 16);
        if (!view)
            return false;
        uint16_t layer;
        uint32_t format;
        memcpy(&layer, view, sizeof layer);
        memcpy(&format, view + 8, sizeof format);
        const uint8_t fields = view[7];
        if (fields & 1u)
            side->level = view[4];
        if (fields & 2u)
            side->layer = layer;
        if (side->level >= 32 || side->level >= (config->levels ? config->levels : 1))
            return false;
        if (side->level >= nvn_guest_texture_levels(config)) {
            *reason = "copy texture: the texture is too small for this mip level";
            return true;
        }
        if ((fields & 4u) && format != config->format) {
            *reason = "copy texture: view changes the format";
            return true;
        }
    }
    const int32_t width = (int32_t)(config->width >> side->level ? config->width >> side->level : 1);
    const int32_t height = (int32_t)(config->height >> side->level ? config->height >> side->level : 1);
    const int32_t depth = side->volume ? (int32_t)(config->depth >> side->level ? config->depth >> side->level : 1) : 1;
    int32_t region[6] = {0, 0, 0, width, height, side->volume ? depth : 1};
    if (region_address) {
        const void *guest = replay->config.read_guest(replay->config.opaque, region_address, sizeof region);
        if (!guest)
            return false;
        memcpy(region, guest, sizeof region);
    }
    if (region[0] < 0 || region[1] < 0 || region[2] < 0 || region[3] < 0 || region[4] < 0 || region[5] < 0)
        return false;
    /* Clip x/y (and z of a 3D level) to the level. For layered targets z and
     * depth select array layers after the view's first layer. */
    side->x = region[0];
    side->y = region[1];
    side->width = region[0] >= width ? 0 : (region[3] < width - region[0] ? region[3] : width - region[0]);
    side->height = region[1] >= height ? 0 : (region[4] < height - region[1] ? region[4] : height - region[1]);
    if (side->volume) {
        side->z = region[2];
        side->depth = region[2] >= depth ? 0 : (region[5] < depth - region[2] ? region[5] : depth - region[2]);
        side->layers = 1;
    } else {
        side->depth = 1;
        side->layer += (uint32_t)region[2];
        side->layers = region[5] ? (uint32_t)region[5] : 1;
        const uint32_t available = config->target == TARGET_CUBE ? 6 : (config->depth ? config->depth : 1);
        if (side->layer >= available || side->layers > available - side->layer)
            return false;
    }
    return true;
}

/* ClearTexture addresses the image directly. Unlike ClearColor it is
 * independent of the bound framebuffer and current scissor. */
static NvnFrontReplyKind record_clear_texture(NvnReplay *replay, const uint64_t x[32])
{
    Recording *r = *find_recording(replay, x[0]);
    if (!r || (uint32_t)x[5] > 15)
        return NVN_FRONT_INVALID_GUEST;
    if (!(uint32_t)x[5])
        return NVN_FRONT_HANDLED;
    NvnReplayTextureCopySide side;
    const char *reason = NULL;
    if (!resolve_copy_side(replay, r->device, x[1], x[2], x[3], &side, &reason))
        return NVN_FRONT_INVALID_GUEST;
    const NvnFrontTextureConfig *c = &side.texture.create_info.config;
    const PokopiaVkTexture *native = side.texture.native;
    const uint32_t w = c->width >> side.level, h = c->height >> side.level;
    const bool whole = !side.x && !side.y && (uint32_t)side.width == (w ? w : 1) && (uint32_t)side.height == (h ? h : 1);
    const bool range = whole && !side.volume && (uint32_t)x[5] == 15 && replay->config.clear_texture;
    static unsigned logged;
    if (nvn_replay_error_log && logged < 8) {
        ++logged;
        fprintf(nvn_replay_error_log, "ClearTexture fmt=%u target=%u mip=%u layer=%u+%u rect=%d,%d %dx%d mask=%u\n",
                c->format, c->target, side.level, side.layer, side.layers, side.x, side.y,
                side.width, side.height, (unsigned)x[5]);
    }
    if (reason || !native || !native->backing.image || native->aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
        (native->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && native->format <= VK_FORMAT_BC7_SRGB_BLOCK) ||
        (!range && (side.volume || side.level || side.layer || side.layers != 1 ||
                    c->target != TARGET_2D || (uint32_t)x[5] != 15))) {
        note_skip("ClearTexture: unsupported color subregion, mask or format");
        ++skip_counts[SKIP_CLEAR];
        return charge_recording(replay, r, 56, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    if (!side.width || !side.height)
        return NVN_FRONT_HANDLED;
    Operation op = {.kind = OP_CLEAR, .data.clear = {
        .native = side.texture.native, .address = x[1], .mask = (uint32_t)x[5],
        .area = {{side.x, side.y}, {side.width, side.height}},
        .level = side.level, .layer = side.layer, .layers = range ? side.layers : 0,
    }};
    const void *value = replay->config.read_guest(replay->config.opaque, x[4], sizeof op.data.clear.rgba);
    if (!value)
        return NVN_FRONT_INVALID_GUEST;
    memcpy(op.data.clear.rgba, value, sizeof op.data.clear.rgba);
    return append_metered(replay, r, &op, 56, 0);
}

static NvnFrontReplyKind record_copy_texture(NvnReplay *replay, const uint64_t x[32])
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    NvnFrontCommandBufferInfo command;
    if (!nvn_front_get_command_buffer(replay->config.front, x[0], &command))
        return NVN_FRONT_INVALID_GUEST;
    const bool control = command.recording_mode == 1 || command.recording_mode == 4;
    const size_t command_bytes = control ? 0 : COPY_TEXTURE_COMMAND_BYTES + (command.recording_mode <= 4 ? 8 : 0);
    const size_t control_bytes = control ? COPY_TEXTURE_CONTROL_BYTES : 0;

    Operation operation = {.kind = OP_COPY_TEXTURE};
    TextureCopy *copy = &operation.data.copy_texture;
    const char *reason = NULL;
    const uint32_t flags = (uint32_t)x[7];
    if (!resolve_copy_side(replay, recording->device, x[1], x[2], x[3], &copy->copy.source, &reason) ||
        !resolve_copy_side(replay, recording->device, x[4], x[5], x[6], &copy->copy.destination, &reason))
        return NVN_FRONT_INVALID_GUEST;
    const NvnReplayTextureCopySide *from = &copy->copy.source, *to = &copy->copy.destination;
    if (!reason && (flags & COPY_MIRROR_MASK))
        reason = "copy texture: mirrored copy";
    if (!reason && !replay->config.copy_texture)
        reason = "copy texture: no host copy callback";
    if (!reason && (from->layers != to->layers || (from->volume != to->volume && from->depth != to->depth)))
        reason = "copy texture: layer counts differ";
    const bool empty = !from->width || !from->height || !from->depth || !to->width || !to->height || !to->depth;
    if (reason || empty) {
        if (!charge_recording(replay, recording, command_bytes, control_bytes))
            return NVN_FRONT_BOUNDARY;
        if (reason) {
            ++skip_counts[SKIP_COPY];
            note_skip(reason);
        }
        return NVN_FRONT_HANDLED;
    }
    copy->source = x[1];
    copy->destination = x[4];
    copy->source_native = from->texture.native;
    copy->destination_native = to->texture.native;
    copy->copy.linear = (flags & COPY_LINEAR_FILTER) != 0;
    return append_metered(replay, recording, &operation, command_bytes, control_bytes);
}

/* R96: nvnCommandBufferSetCopyRowStride / SetCopyImageStride: the buffer
 * layout of later texture<->buffer copies (0: tightly packed). */
static NvnFrontReplyKind set_copy_stride(NvnReplay *replay, const uint64_t x[32], bool image)
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    if (!charge_recording(replay, recording, 8, 0))
        return NVN_FRONT_BOUNDARY;
    if (image)
        recording->copy_image_stride = x[1];
    else
        recording->copy_row_stride = x[1];
    return NVN_FRONT_HANDLED;
}

/* R96: nvnCommandBufferCopyTextureToBuffer(cmd, texture, view, region, buffer
 * address, flags). Saving a Pokemon reads a 1920x1080 frame back for its save
 * thumbnail. nvnCommandBufferCopyBufferToTexture is still skipped (counted). */
static NvnFrontReplyKind record_copy_to_buffer(NvnReplay *replay, const uint64_t x[32], bool to_buffer)
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    NvnFrontCommandBufferInfo command;
    if (!nvn_front_get_command_buffer(replay->config.front, x[0], &command))
        return NVN_FRONT_INVALID_GUEST;
    const bool control = command.recording_mode == 1 || command.recording_mode == 4;
    const size_t command_bytes = control ? 0 : COPY_TEXTURE_COMMAND_BYTES + (command.recording_mode <= 4 ? 8 : 0);
    const size_t control_bytes = control ? COPY_TEXTURE_CONTROL_BYTES : 0;
    Operation operation = {.kind = OP_COPY_TO_BUFFER};
    TextureBufferCopy *copy = &operation.data.copy_to_buffer;
    const char *reason = NULL;
    if (!to_buffer) {
        reason = "copy buffer to texture: not supported";
    } else {
        if (!resolve_copy_side(replay, recording->device, x[1], x[2], x[3], &copy->side, &reason))
            return NVN_FRONT_INVALID_GUEST;
        if (!reason && ((uint32_t)x[5] & COPY_MIRROR_MASK))
            reason = "copy texture to buffer: mirrored copy";
        if (!reason && !replay->config.copy_texture_to_buffer)
            reason = "copy texture to buffer: no host callback";
    }
    const bool empty = !reason && (!copy->side.width || !copy->side.height || !copy->side.depth);
    if (reason || empty) {
        if (!charge_recording(replay, recording, command_bytes, control_bytes))
            return NVN_FRONT_BOUNDARY;
        if (reason) {
            ++skip_counts[SKIP_COPY];
            note_skip(reason);
        }
        return NVN_FRONT_HANDLED;
    }
    copy->texture = x[1];
    copy->native = copy->side.texture.native;
    copy->buffer = x[4];
    copy->row_stride = recording->copy_row_stride;
    copy->image_stride = recording->copy_image_stride;
    return append_metered(replay, recording, &operation, command_bytes, control_bytes);
}

static NvnFrontReplyKind run_copy_to_buffer(NvnReplay *replay, uint64_t device, const TextureBufferCopy *recorded,
                                            bool execute)
{
    NvnReplayTextureCopySide side = recorded->side;
    if (!nvn_front_get_texture(replay->config.front, recorded->texture, &side.texture) ||
        side.texture.native != recorded->native)
        return NVN_FRONT_INVALID_GUEST;
    if (execute && !replay->config.copy_texture_to_buffer(replay->config.opaque, device, &side, recorded->buffer,
                                                          recorded->row_stride, recorded->image_stride)) {
        ++skip_counts[SKIP_COPY];
        note_skip("copy texture to buffer: host copy failed");
    }
    return NVN_FRONT_HANDLED;
}

static uint64_t replay_now_ns(void);

static NvnFrontReplyKind run_copy_texture(NvnReplay *replay, const TextureCopy *recorded, bool execute)
{
    NvnReplayTextureCopy copy = recorded->copy;
    if (!nvn_front_get_texture(replay->config.front, recorded->source, &copy.source.texture) ||
        !nvn_front_get_texture(replay->config.front, recorded->destination, &copy.destination.texture) ||
        copy.source.texture.native != recorded->source_native ||
        copy.destination.texture.native != recorded->destination_native)
        return NVN_FRONT_INVALID_GUEST;
    if (execute && tracing) {
        fprintf(nvn_replay_trace_log, "copy-texture");
        trace_texture("src", copy.source.texture.native);
        trace_texture("dst", copy.destination.texture.native);
        fputc('\n', nvn_replay_trace_log);
    }
    const uint64_t copy_start = execute ? replay_now_ns() : 0;
    if (execute && !replay->config.copy_texture(replay->config.opaque, &copy)) {
        ++skip_counts[SKIP_COPY];
        note_skip("copy texture: host copy failed");
    }
    if (execute) {   /* Z-A bring-up: copies that hold the graphics lock for long */
        const uint64_t took = replay_now_ns() - copy_start;
        static unsigned logged;
        if (took > UINT64_C(20000000) && logged < 20 && nvn_replay_error_log) {
            ++logged;
            const NvnFrontTextureConfig *s = &copy.source.texture.create_info.config;
            const NvnFrontTextureConfig *d = &copy.destination.texture.create_info.config;
            fprintf(nvn_replay_error_log, "Slow texture copy %.1f ms %ux%ux%u fmt=%#x target=%u levels=%u -> "
                    "%ux%ux%u fmt=%#x target=%u levels=%u region %dx%dx%d linear=%d\n", took / 1e6, s->width,
                    s->height, s->depth, s->format, s->target, s->levels, d->width, d->height, d->depth, d->format,
                    d->target, d->levels, copy.source.width, copy.source.height, copy.source.depth, copy.linear);
            fflush(nvn_replay_error_log);
        }
    }
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind record_depth_clear_strict(NvnReplay *replay, const uint64_t x[32],
                                                   const uint32_t *float_args);

/* R53: a depth/stencil clear the bridge cannot translate is dropped with its
 * 24-byte control record still charged, and the reason noted. */
static NvnFrontReplyKind record_depth_clear(NvnReplay *replay, const uint64_t x[32], const uint32_t *float_args)
{
    const NvnFrontReplyKind result = record_depth_clear_strict(replay, x, float_args);
    if (result != NVN_FRONT_BOUNDARY)
        return result;
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording || !charge_recording(replay, recording, 0, 24))
        return NVN_FRONT_BOUNDARY;
    NvnFrontTextureInfo texture;
    float depth = 0;
    if (float_args)
        memcpy(&depth, float_args, sizeof depth);
    const bool bound = recording->depth_target &&
        get_depth_target(replay, recording->device, recording->depth_target, &texture);
    char note[112];
    snprintf(note, sizeof note, "depth-clear bound=%d format=%#x depth_mask=%u depth=%g stencil_mask=%#x",
             bound, bound ? (unsigned)texture.create_info.config.format : 0u, (unsigned)(uint8_t)x[1],
             (double)depth, (unsigned)((uint32_t)x[3] & 0xff));
    note_skip(note);
    ++skip_counts[SKIP_CLEAR];
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind record_depth_clear_strict(NvnReplay *replay, const uint64_t x[32],
                                                   const uint32_t *float_args)
{
    Recording *recording = *find_recording(replay, x[0]);
    if (!recording || !float_args)
        return NVN_FRONT_INVALID_GUEST;
    NvnFrontTextureInfo texture;
    NvnFrontDeviceModes modes;
    if (recording->invalid_depth_view || !replay->config.clear_depth_stencil ||
        !get_depth_target(replay, recording->device, recording->depth_target, &texture) ||
        !nvn_front_get_device_modes(replay->config.front, recording->device, &modes) ||
        modes.window_origin != NVN_FRONT_WINDOW_ORIGIN_UPPER_LEFT)
        return NVN_FRONT_BOUNDARY;

    /* R73: the game clears depth and stencil (mask 0xff) together even on D16
     * targets. D16 has no stencil, so that part is ignored; R53-R72 dropped the
     * whole clear and the intro's D16 depth buffer was never reset. */
    const PokopiaVkTexture *native = texture.native;
    const bool has_stencil = (native->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    const uint32_t stencil_mask = has_stencil ? (uint32_t)x[3] & 0xff : 0;
    float depth;
    memcpy(&depth, float_args, sizeof depth);
    if ((stencil_mask && stencil_mask != 0xff) ||
        ((uint8_t)x[1] && !(depth >= 0 && depth <= 1)))
        return NVN_FRONT_BOUNDARY;
    const VkImageAspectFlags aspects = ((uint8_t)x[1] ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                      (stencil_mask ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    NvnFrontTextureConfig view = texture.create_info.config;
    if (recording->depth_level >= view.levels || recording->depth_layer >= native->array_layers ||
        ((recording->depth_level || native->array_layers > 1) && !replay->config.clear_depth_view))
        return NVN_FRONT_BOUNDARY;
    view.width = mip_size(view.width, recording->depth_level);
    view.height = mip_size(view.height, recording->depth_level);
    const VkRect2D area = clear_area(recording, &view);
    if (!aspects || !area.extent.width || !area.extent.height)
        return charge_recording(replay, recording, 0, 24) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    const Operation operation = {.kind = OP_DEPTH_CLEAR, .data.depth_clear = {
        .address = recording->depth_target, .native = texture.native,
        .level = recording->depth_level, .layer = recording->depth_layer,
        .area = area, .aspects = aspects, .value = {depth, (uint32_t)x[2] & 0xff},
    }};
    return append_metered(replay, recording, &operation, 0, 24);
}

static bool valid_stencil_enum(uint32_t value)
{
    return value >= 1 && value <= 8;
}

static bool snapshot_stencil(const Recording *r, unsigned face, VkStencilOpState *out)
{
    const NvnFrontStencilInfo state = r->stencil_faces[face];
    if (!valid_stencil_enum(state.func) || !valid_stencil_enum(state.fail) ||
        !valid_stencil_enum(state.depth_pass) || !valid_stencil_enum(state.depth_fail))
        return false;
    /* NVN compare and stencil op enums have the same order as Vulkan, starting at one. */
    *out = (VkStencilOpState){
        .compareOp = (VkCompareOp)(state.func - 1),
        .failOp = (VkStencilOp)(state.fail - 1),
        .passOp = (VkStencilOp)(state.depth_pass - 1),
        .depthFailOp = (VkStencilOp)(state.depth_fail - 1),
        .compareMask = r->stencil[STENCIL_VALUE_MASK][face],
        .writeMask = r->stencil[STENCIL_WRITE_MASK][face],
        .reference = r->stencil[STENCIL_REFERENCE][face],
    };
    return true;
}

/* Comparing every input binding with 128 writer ranges is only useful
 * during a trace. This gate never controls recording or playback of the
 * actual feedback commands. Bit 28 is the loader's frame trace switch. */
static inline bool trace_xfb_ranges(void)
{
    return nvn_replay_trace_submits > 0 || (pokopia_debug_flags & (1u << 28));
}

/* Correlate intended outputs at record time with
 * vertex bindings on submitted draws. An overlap is evidence of resource use,
 * not proof of execution order or data content. Never inspect guest bytes. */
static pthread_mutex_t xfb_mutex = PTHREAD_MUTEX_INITIALIZER;

static void probe_xfb_writer(NvnReplay *replay, const Recording *r, const uint64_t x[32],
                             bool indexed, bool base_vertex, bool instanced)
{
    FILE *log = nvn_replay_error_log;
    if (!log || (!r->xfb_active && !r->xfb_discard))
        return;
    NvnFrontProgramInfo program;
    PokopiaVkProgramStage stage = {0};
    const bool registered = get_program(replay->config.front, r->device, r->program[NVN_SHADER_VERTEX], &program) &&
        pokopia_vk_program_stage(program.native, NVN_SHADER_VERTEX, &stage);
    const char *vs = registered && stage.hash ? stage.hash : "-";
    const uint32_t count = (uint32_t)x[3], instances = instanced ? (uint32_t)x[7] : 1;
    const uint64_t vertices = (uint64_t)count * instances;
    pthread_mutex_lock(&xfb_mutex);
    unsigned w = 0;
    while (w < replay->xfb_writer_count && strcmp(replay->xfb_writers[w], vs))
        ++w;
    const bool first = w == replay->xfb_writer_count && w < XFB_SAMPLES;
    if (first) {
        snprintf(replay->xfb_writers[replay->xfb_writer_count++], 17, "%.16s", vs);
        fprintf(log, "XFB candidate vs=%s cached=%d active=%d discard=%d fs=%d mode=%u indexed=%d firstOrType=%u"
                " count=%u instances=%u base=%d ctrl=%#llx encoder=%#llx resources=%.220s\n",
                vs, stage.resources != NULL, r->xfb_active, r->xfb_discard, !!r->program[NVN_SHADER_FRAGMENT],
                (uint32_t)x[1], indexed, (uint32_t)x[2], count, instances, base_vertex ? (int32_t)x[5] : 0,
                (unsigned long long)r->xfb_control, (unsigned long long)r->encoder,
                stage.resources ? stage.resources : "-");
        for (unsigned i = 0; i < r->attribute_count && i < NVN_FRONT_MAX_VERTEX_ATTRIBS; ++i) {
            const NvnFrontVertexAttribInfo *a = &r->attributes[i];
            if (!a->enabled || a->stream >= VERTEX_BUFFERS || a->stream >= r->stream_count)
                continue;
            const BufferRange in = r->vertex[a->stream];
            fprintf(log, "XFB input vs=%s attr=%u stream=%u fmt=%u offset=%u stride=%u divisor=%u in=%#llx+%zu\n",
                    vs, i, a->stream, a->format, a->offset, r->streams[a->stream].stride & 0xfff,
                    r->streams[a->stream].divisor, (unsigned long long)in.address, in.size);
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        const BufferRange out = r->xfb_outputs[i];
        if (!out.address || !out.size || out.size > UINT64_MAX - out.address)
            continue;
        if (first)
            fprintf(log, "XFB output vs=%s slot=%u out=%#llx+%zu count=%u bytesPerVertex=%llu remainder=%llu\n",
                    vs, i, (unsigned long long)out.address, out.size, count,
                    (unsigned long long)(vertices ? out.size / vertices : 0),
                    (unsigned long long)(vertices ? out.size % vertices : 0));
        if (!r->xfb_active)
            continue;
        XfbProbe *p = &replay->xfb_history[replay->xfb_next++ % XFB_HISTORY];
        *p = (XfbProbe){ .device = r->device, .range = out, .slot = i, .count = count };
        snprintf(p->vs, sizeof p->vs, "%.16s", vs);
        if (replay->xfb_used < XFB_HISTORY)
            ++replay->xfb_used;
    }
    pthread_mutex_unlock(&xfb_mutex);
}

static void probe_xfb_consumer(NvnReplay *replay, uint64_t device, const Draw *record,
                               const PokopiaGenericDraw *draw, const char *vs)
{
    FILE *log = nvn_replay_error_log;
    if (!log || !vs || !draw->binding_count)
        return;
    pthread_mutex_lock(&xfb_mutex);
    for (unsigned i = 0; i < draw->binding_count && replay->xfb_sample_count < XFB_SAMPLES; ++i) {
        const unsigned stream = draw->bindings[i].binding, stride = draw->bindings[i].stride;
        if (stream >= GENERIC_STREAM_SLOTS)
            continue;
        const BufferRange in = record->streams[stream];
        if (!in.address || !in.size || in.size > UINT64_MAX - in.address)
            continue;
        const XfbProbe *best = NULL;
        for (unsigned h = 0; h < replay->xfb_used; ++h) {
            const XfbProbe *p = &replay->xfb_history[(replay->xfb_next - 1 - h) % XFB_HISTORY];
            if (p->device != device || p->range.address >= in.address + in.size ||
                in.address >= p->range.address + p->range.size)
                continue;
            if (!best)
                best = p;
            if (p->range.address == in.address) {
                best = p;
                break;
            }
        }
        if (!best)
            continue;
        unsigned j = 0;
        for (; j < replay->xfb_sample_count; ++j) {
            const XfbMatch *m = &replay->xfb_samples[j];
            if (m->slot == best->slot && m->input == stream && m->stride == stride &&
                !strcmp(m->producer, best->vs) && !strcmp(m->consumer, vs))
                break;
        }
        if (j < replay->xfb_sample_count)
            continue;
        XfbMatch *m = &replay->xfb_samples[replay->xfb_sample_count++];
        *m = (XfbMatch){ .slot = best->slot, .input = stream, .stride = stride };
        snprintf(m->producer, sizeof m->producer, "%.16s", best->vs);
        snprintf(m->consumer, sizeof m->consumer, "%.16s", vs);
        fprintf(log, "XFB submitted writer=%s slot=%u out=%#llx+%zu count=%u reader=%s stream=%u in=%#llx+%zu"
                " stride=%u indexed=%d base=%d first=%u depthWrite=%d attrs=",
                best->vs, best->slot, (unsigned long long)best->range.address, best->range.size, best->count,
                vs, stream, (unsigned long long)in.address, in.size, stride, !!record->index_size,
                record->state.base_vertex, record->state.first_vertex, draw->depth_write);
        for (unsigned a = 0; a < record->attribute_count; ++a)
            if (record->attributes[a].enabled && record->attributes[a].stream == stream)
                fprintf(log, "%u:%u@%u,", a, record->attributes[a].format, record->attributes[a].offset);
        fprintf(log, "\n");
    }
    pthread_mutex_unlock(&xfb_mutex);
}

static bool feedback_range(BufferRange range)
{
    return range.address && !(range.address & 3) && range.size && range.size <= 16u * 1024 * 1024 &&
           range.size <= UINT64_MAX - range.address;
}

static bool feedback_overlaps(BufferRange a, BufferRange b)
{
    return a.address <= b.address ? b.address - a.address < a.size : a.address - b.address < b.size;
}

/* The observed pass is a single non-indexed point draw per Begin/End, writing
 * three independent streams. No resume, byte-count draw or interleaving. */
static NvnFrontReplyKind record_feedback(NvnReplay *replay, Recording *r, uint32_t count)
{
    Operation operation = {.kind = OP_DRAW};
    Draw *d = &operation.data.draw;
    d->generic = true;
    d->program[0] = r->program[NVN_SHADER_VERTEX];
    d->state.extent = (VkExtent2D){1, 1};
    d->state.viewport = (VkViewport){0, 0, 1, 1, 0, 1};
    d->state.scissor = (VkRect2D){{0, 0}, {1, 1}};
    d->state.vertex_count = count;
    d->state.instance_count = 1;
    for (unsigned i = 0; i < 3; ++i) {
        const BufferRange out = r->xfb_outputs[i];
        if (!feedback_range(out) || out.size != (uint64_t)count * (i ? 4 : 12))
            goto unsupported;
        for (unsigned j = 0; j < i; ++j)
            if (feedback_overlaps(out, d->feedback[j]))
                goto unsupported;
        d->feedback[i] = out;
    }
    if (r->xfb_outputs[3].address || r->xfb_outputs[3].size)
        goto unsupported;
    for (unsigned a = 0; a < r->attribute_count && a < NVN_FRONT_MAX_VERTEX_ATTRIBS; ++a) {
        const NvnFrontVertexAttribInfo attr = r->attributes[a];
        if (!attr.enabled)
            continue;
        const unsigned stream = attr.stream;
        if (a >= GENERIC_ATTRIBUTE_SLOTS || stream >= GENERIC_STREAM_SLOTS || stream >= r->stream_count ||
            r->streams[stream].divisor)
            goto unsupported;
        const BufferRange in = r->vertex[stream];
        const unsigned stride = r->streams[stream].stride & 0xfff;
        const unsigned width = nvn_guest_buffer_texel_bytes(attr.format);
        if (!feedback_range(in) || !width || width > stride || attr.offset > stride - width ||
            (uint64_t)count * stride > in.size)
            goto unsupported;
        for (unsigned i = 0; i < 3; ++i)
            if (feedback_overlaps(in, d->feedback[i]))
                goto unsupported;
        d->attributes[a] = attr;
        d->attribute_count = (uint8_t)(a + 1);
        d->streams[stream] = in;
        d->stream_info[stream] = r->streams[stream];
    }
    if (!d->attribute_count)
        goto unsupported;
    memcpy(d->uniforms[0], r->uniform[NVN_SHADER_VERTEX], sizeof d->uniforms[0]);
    memcpy(d->vertex_textures, r->textures[NVN_SHADER_VERTEX], sizeof d->vertex_textures);
    d->texture_pool = r->texture_pool;
    d->sampler_pool = r->sampler_pool;
    snapshot_draw_storage(replay, r, d);
    const NvnFrontReplyKind result = append_metered(replay, r, &operation, 16, 0);
    if (result == NVN_FRONT_HANDLED) {
        r->xfb_written = true;
        r->recorded_feedback = true;
    }
    return result;
unsupported:
    note_skip("feedback: unsupported input or output range");
    return NVN_FRONT_BOUNDARY;
}

static NvnFrontReplyKind record_draw_strict(NvnReplay *replay, const uint64_t x[32], bool indexed,
                                            bool base_vertex, bool instanced);

/* Match the position, normal and tangent streams emitted by record_feedback.
 * This is only a cache hint. Do not look up or read the guest buffers. */
static bool skinned_mesh_draw(const Draw *draw)
{
    if (!draw->state.index_count || draw->indirect || draw->attribute_count < 4 ||
        (draw->stream_info[0].stride & 0xfff) != 12)
        return false;
    const size_t bytes = draw->streams[1].size;
    if (!bytes || (bytes & 3) || bytes > SIZE_MAX / 3 ||
        draw->streams[0].size != 3 * bytes || draw->streams[2].size != bytes)
        return false;
    for (unsigned i = 0; i < 3; ++i) {
        const NvnFrontVertexAttribInfo *a = &draw->attributes[i == 2 ? 3 : i];
        if (!a->enabled || a->stream != i || a->offset || draw->stream_info[i].divisor ||
            (i && (draw->stream_info[i].stride & 0xfff) != 4) || !feedback_range(draw->streams[i]))
            return false;
    }
    return true;
}

/* R50: a draw whose state the bridge does not model is dropped, but the
 * guest's command memory is charged exactly as for a recorded draw. */
/* R61: record a draw for the general path. It keeps the full binding state
 * (every uniform slot, vertex and fragment textures, all streams and
 * attributes) so run_draw_generic() can build the draw from the shaders' own
 * resource lists. Anything still outside it returns BOUNDARY, and the caller
 * skips the draw with its command memory charged. */
static NvnFrontReplyKind record_draw_general(NvnReplay *replay, const uint64_t x[32], bool indexed,
                                             bool base_vertex, bool instanced, bool indirect)
{
    Recording *r = *find_recording(replay, x[0]);
    const uint32_t count = indirect ? 0 : (uint32_t)x[3];
    /* R65: instanced draws are supported (DrawElementsInstanced: x[6] base
     * instance, x[7] instance count). */
    if (!r || count > INT32_MAX || (!count && !indirect) || (instanced && !(uint32_t)x[7]) || !r->program[NVN_SHADER_VERTEX])
        { note_skip("general record: empty draw or no vertex program"); return NVN_FRONT_BOUNDARY; }
    for (unsigned i = 2; i < NVN_SHADER_COMPUTE; ++i)
        if (r->program[i])
            { note_skip("general record: geometry or tessellation stage bound"); return NVN_FRONT_BOUNDARY; }
    NvnFrontDeviceModes modes;
    const uint32_t mode = (uint32_t)x[1];
    /* NVN DrawPrimitive: POINTS 0, LINES 1, LINE_LOOP 2, LINE_STRIP 3, TRIANGLES 4, TRIANGLE_STRIP 5, TRIANGLE_FAN 6 */
    if (mode > 6 || mode == 2 ||
        !nvn_front_get_device_modes(replay->config.front, r->device, &modes) ||
        modes.window_origin != NVN_FRONT_WINDOW_ORIGIN_UPPER_LEFT || modes.depth_mode != NVN_FRONT_DEPTH_NEAR_IS_ZERO)
        { note_skip("general record: primitive mode or device mode unsupported"); return NVN_FRONT_BOUNDARY; }
    /* NVN IndexType: UNSIGNED_BYTE 0, UNSIGNED_SHORT 1, UNSIGNED_INT 2 */
    const uint32_t index_type = indexed ? (uint32_t)x[2] : 0;
    if (indexed && index_type != 1 && index_type != 2)
        { note_skip("general record: 8-bit indices"); return NVN_FRONT_BOUNDARY; }
    if (r->target_count == 0 && !r->depth_target && replay->inherit.targets_valid &&
        replay->inherit.device == r->device) {   /* Z-A: secondary command buffer */
        memcpy(r->targets, replay->inherit.targets, sizeof r->targets);
        memcpy(r->target_layers, replay->inherit.target_layers, sizeof r->target_layers);
        memcpy(r->target_levels, replay->inherit.target_levels, sizeof r->target_levels);
        r->target_count = replay->inherit.target_count;
        r->depth_target = replay->inherit.depth_target;
        r->depth_level = replay->inherit.depth_level;
        r->depth_layer = replay->inherit.depth_layer;
        static bool noted; /* once: the note's lock would stop the other recording threads at every short list */
        if (!__atomic_exchange_n(&noted, true, __ATOMIC_RELAXED))
            note_skip("general record: render targets inherited from the last bound (secondary command buffer)");
    }
    if (!r->viewport_set && replay->inherit.viewport_valid) {
        memcpy(r->viewport, replay->inherit.viewport, sizeof r->viewport);
        memcpy(r->depth_range, replay->inherit.depth_range, sizeof r->depth_range);
        r->viewport_set = true;
    }
    if (!r->scissor_set && replay->inherit.scissor_valid) {
        memcpy(r->scissor, replay->inherit.scissor, sizeof r->scissor);
        r->scissor_set = true;
    }
    for (unsigned i = RASTER_COLOR; i <= RASTER_DEPTH; ++i) {
        const RasterWord last = {r->raster_bound & 1u << i ? 0 :
                                 __atomic_load_n(&replay->inherit.raster[i], __ATOMIC_RELAXED)};
        if (!last.word)
            continue;
        r->raster_bound |= 1u << i;
        if (i == RASTER_COLOR) {
            r->blend_mask = last.color.blend_mask;
            r->blend_enable = (last.color.blend_mask & 1) != 0;
            r->unsupported_color = last.color.unsupported;
        } else if (i == RASTER_CHANNELS) {
            r->color_write_masks = last.channels.masks;
            r->color_write_mask = last.channels.masks & 15;
        } else if (i == RASTER_POLYGON) {
            r->cull = last.polygon.cull;
            r->front_face = last.polygon.front_face;
            r->polygon_mode = last.polygon.mode;
            r->polygon_offset_fill = last.polygon.offset_fill;
            r->unsupported_polygon = false;
        } else {
            r->depth_test = last.depth.test;
            r->depth_write = last.depth.write;
            r->depth_func = last.depth.func;
            r->stencil_test = last.depth.stencil;
            r->stencil_faces[0] = unpack_stencil(last.depth.front);
            r->stencil_faces[1] = unpack_stencil(last.depth.back);
        }
    }
    for (unsigned stage = 0; stage < NVN_SHADER_COMPUTE; ++stage)   /* Z-A: uniform buffers bound by the caller */
        for (unsigned slot = 0; slot < UNIFORM_BUFFERS; ++slot)
            if (!r->uniform[stage][slot].address) {
                const BufferRange range = inherited_range(&replay->inherit.uniform[stage][slot]);
                if (range.address)
                    r->uniform[stage][slot] = range;
            }
    if (!r->texture_pool)
        r->texture_pool = replay->inherit.texture_pool;
    if (!r->sampler_pool)
        r->sampler_pool = replay->inherit.sampler_pool;
    for (unsigned stage = 0; stage < NVN_SHADER_COMPUTE; ++stage)
        for (unsigned slot = 0; slot < TEXTURE_SLOTS; ++slot)
            if (!(r->textures_bound[stage] & (1u << slot)) && !r->textures[stage][slot])
                r->textures[stage][slot] = __atomic_load_n(&replay->inherit.textures[stage][slot], __ATOMIC_RELAXED);
    if (indirect && (!indexed || !x[3] || !x[4] || (x[4] & 3) || r->xfb_active || r->xfb_discard))
        return NVN_FRONT_BOUNDARY;
    if (!indirect && trace_xfb_ranges())
        probe_xfb_writer(replay, r, x, indexed, base_vertex, instanced);
    if (r->xfb_active || r->xfb_discard) {
        if (r->xfb_active && r->xfb_discard && !r->xfb_written && !r->program[NVN_SHADER_FRAGMENT] &&
            !mode && !indexed && !instanced && !(uint32_t)x[2])
            return record_feedback(replay, r, count);
        note_skip("feedback: unsupported draw mode or repeated draw");
        return NVN_FRONT_BOUNDARY;
    }
    /* The snapshot inherited from another recording is only a fallback.
     * Validate the effective attachments and rectangles at execution. In
     * particular a depth-only list may be recorded while a colour target
     * happens to be current on another encoder. */
    const uint32_t target_count = r->target_count > 8 ? 8 : r->target_count;
    bool has_color = false;
    for (uint32_t i = 0; i < target_count; ++i)
        has_color |= r->targets[i] != 0;
    if ((r->raster_bound & 15) != 15)
        { note_skip("general record: colour, mask, polygon or depth state never bound"); return NVN_FRONT_BOUNDARY; }
    if (r->unsupported_polygon || r->polygon_mode != 2)
        { note_skip("general record: non-fill polygon mode"); return NVN_FRONT_BOUNDARY; }
    if (r->unsupported_multisample)
        { note_skip("general record: multisample state unsupported"); return NVN_FRONT_BOUNDARY; }
    Operation operation = {.kind = OP_DRAW};
    Draw *draw = &operation.data.draw;
    draw->generic = true;
    draw->target = has_color ? r->targets[0] : 0;
    draw->target_count = has_color ? (uint8_t)target_count : 0;
    for (uint32_t i = 0; has_color && i < target_count; ++i) {
        draw->target_layers[i] = (uint8_t)r->target_layers[i];
        draw->target_levels[i] = (uint8_t)r->target_levels[i];
    }
    for (uint32_t i = 1; has_color && i < target_count; ++i)
        draw->more_targets[i - 1] = r->targets[i];
    draw->blend_mask = (uint8_t)r->blend_mask;
    draw->color_write_masks = r->color_write_masks;
    draw->unsupported_color = r->unsupported_color;
    draw->depth_bias = r->polygon_offset_fill && (r->polygon_offset[0] != 0.0f || r->polygon_offset[1] != 0.0f);
    draw->depth_bias_values[0] = r->polygon_offset[0];
    draw->depth_bias_values[1] = r->polygon_offset[1];
    draw->depth_target = r->depth_target;
    draw->depth_level = r->depth_level;
    draw->depth_layer = r->depth_layer;
    draw->program[0] = r->program[NVN_SHADER_VERTEX];
    draw->program[1] = r->program[NVN_SHADER_FRAGMENT];
    draw->texture_pool = r->texture_pool;
    draw->sampler_pool = r->sampler_pool;
    memcpy(draw->fragment_textures, r->textures[NVN_SHADER_FRAGMENT], sizeof draw->fragment_textures);
    memcpy(draw->vertex_textures, r->textures[NVN_SHADER_VERTEX], sizeof draw->vertex_textures);
    for (unsigned stage = 0; stage < 2; ++stage)
        memcpy(draw->uniforms[stage], r->uniform[stage], sizeof draw->uniforms[stage]);
    snapshot_draw_storage(replay, r, draw);
    memcpy(draw->streams, r->vertex, sizeof draw->streams);
    for (unsigned i = 0; i < r->attribute_count; ++i) {
        const NvnFrontVertexAttribInfo *attribute = &r->attributes[i];
        if (!attribute->enabled)
            continue;
        if (i >= GENERIC_ATTRIBUTE_SLOTS)
            { note_skip("general record: vertex attribute beyond 16"); return NVN_FRONT_BOUNDARY; }
        if (attribute->stream >= GENERIC_STREAM_SLOTS || attribute->stream >= r->stream_count)
            { note_skip("general record: vertex stream outside snapshot or not set"); return NVN_FRONT_BOUNDARY; }
        /* R65: divisor 1 is a per-instance stream; larger divisors need an extension. */
        if (r->streams[attribute->stream].divisor > 1)
            { note_skip("general record: instanced stream divisor above 1"); return NVN_FRONT_BOUNDARY; }
        draw->attribute_count = (uint8_t)(i + 1);
    }
    memcpy(draw->attributes, r->attributes, draw->attribute_count * sizeof draw->attributes[0]);
    memcpy(draw->stream_info, r->streams, sizeof draw->stream_info);
    draw->nvn_topology = (uint8_t)mode;
    draw->index_size = indexed ? (index_type == 1 ? 2 : 4) : 0;
    draw->cull = r->cull;
    draw->depth_func = r->depth_func;
    if (indirect) {
        /* DrawElementsIndirect(mode, type, indices, command). Only resolve
         * the base of the index buffer. The GPU selects firstIndex and
         * indexCount later, so this path must never upload a sliced copy. */
        draw->index = (BufferRange){x[3], draw->index_size};
        draw->indirect = x[4];
    } else {
        draw->index = indexed ? (BufferRange){x[4], (size_t)count * draw->index_size} : (BufferRange){0};
    }
    PokopiaLiveDraw *state = &draw->state;
    state->viewport = (VkViewport){r->viewport[0], r->viewport[1] + r->viewport[3], r->viewport[2],
                                   -r->viewport[3], r->depth_range[0], r->depth_range[1]};
    if (r->scissor[2] > 0 && r->scissor[3] > 0)
        state->scissor = (VkRect2D){{r->scissor[0], r->scissor[1]}, {(uint32_t)r->scissor[2], (uint32_t)r->scissor[3]}};
    state->color_write_mask = r->color_write_mask;
    state->front_face = r->front_face ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    state->blend_enable = r->blend_enable;
    state->blend = snapshot_blend(replay, r);
    state->depth_test = r->depth_test;
    state->depth_write = r->depth_write;
    state->stencil_test = r->stencil_test;
    if (state->stencil_test && (!snapshot_stencil(r, 0, &state->stencil[0]) || !snapshot_stencil(r, 1, &state->stencil[1])))
        { note_skip("general record: stencil state not mapped"); return NVN_FRONT_BOUNDARY; }
    state->vertex_count = indexed ? 0 : count;
    state->first_vertex = indexed ? 0 : (uint32_t)x[2];
    state->index_count = indexed ? count : 0;
    state->base_vertex = base_vertex ? (int32_t)x[5] : 0;
    state->instance_count = instanced ? (uint32_t)x[7] : 1;
    state->first_instance = instanced ? (uint32_t)x[6] : 0;
    const size_t bytes = indirect ? 32 : !indexed ? 16 : !base_vertex ? 24 : (state->base_vertex ? 72 : 48);
    const NvnFrontReplyKind result = append_metered(replay, r, &operation, bytes, 0);
    if (result == NVN_FRONT_HANDLED && !r->recorded_skinned_mesh && skinned_mesh_draw(draw))
        r->recorded_skinned_mesh = true;
    return result;
}

static NvnFrontReplyKind record_draw(NvnReplay *replay, const uint64_t x[32], bool indexed,
                                     bool base_vertex, bool instanced)
{
    /* R78: the general path first. The strict path submits and waits for
     * every draw; it remains for draws the general path does not take. */
    NvnFrontReplyKind result = record_draw_general(replay, x, indexed, base_vertex, instanced, false);
    if (result != NVN_FRONT_BOUNDARY || replay->memory_request.function) /* the latter: made again with more memory */
        return result;
    result = record_draw_strict(replay, x, indexed, base_vertex, instanced);
    if (result != NVN_FRONT_BOUNDARY)
        return result;
    Recording *r = *find_recording(replay, x[0]);
    const size_t bytes = !indexed ? 16 : !base_vertex ? 24 : ((int32_t)x[5] ? 72 : 48);
    if (!r || !charge_recording(replay, r, bytes, 0))
        return NVN_FRONT_BOUNDARY;
    ++skip_counts[SKIP_RECORD];
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind record_draw_strict(NvnReplay *replay, const uint64_t x[32], bool indexed,
                                            bool base_vertex, bool instanced)
{
    Recording *r = *find_recording(replay, x[0]);
    uint32_t count = (uint32_t)x[3];
    if (!r || count > INT32_MAX || (!indexed && (uint32_t)x[2] > INT32_MAX))
        return NVN_FRONT_INVALID_GUEST;
    if (!count || (instanced && !(uint32_t)x[7]))
        return NVN_FRONT_HANDLED;
    PokopiaVkProgramStage stages[2] = {0};
    for (unsigned stage = NVN_SHADER_VERTEX; stage <= NVN_SHADER_FRAGMENT; ++stage) {
        NvnFrontProgramInfo program;
        if (r->program[stage] && !require_program_stage(replay->config.front, r->device, r->program[stage],
                                                          stage, &program, &stages[stage]))
            return NVN_FRONT_BOUNDARY;
    }
    const bool depth_only = r->target_count <= 1 && !r->targets[0] && r->depth_target &&
        stages[0].hash && !strcmp(stages[0].hash, "821538a4398f85a7") &&
        !r->program[NVN_SHADER_FRAGMENT] && indexed && r->depth_test && r->depth_write && r->depth_func == 8;
    NvnFrontDeviceModes modes;
    NvnFrontTextureInfo target = {0}, depth_target = {0};
    if (!nvn_front_get_device_modes(replay->config.front, r->device, &modes) ||
        modes.window_origin != NVN_FRONT_WINDOW_ORIGIN_UPPER_LEFT ||
        modes.depth_mode != NVN_FRONT_DEPTH_NEAR_IS_ZERO || (uint32_t)x[1] != 4 ||
        (indexed && (uint32_t)x[2] != 1) ||
        (!depth_only && (r->target_count != 1 || !get_color_target(replay, r->device, r->targets[0], &target))) ||
        (r->depth_target && !get_depth_target(replay, r->device, r->depth_target, &depth_target)) ||
        target.create_info.config.levels > 1 || depth_target.create_info.config.levels > 1 ||
        (!r->depth_target && target.create_info.config.depth != 1) ||
        !r->viewport_set || !r->scissor_set || r->scissor[2] <= 0 || r->scissor[3] <= 0 ||
        !r->stream_count || r->streams[0].divisor ||
        (indexed ? r->attribute_count < 3 : r->attribute_count != 1) ||
        (r->raster_bound & 15) != 15 || r->unsupported_color || r->unsupported_polygon ||
        r->polygon_offset_fill || r->unsupported_multisample || r->polygon_mode != 2 || r->cull)
        return NVN_FRONT_BOUNDARY;
    for (unsigned i = 2; i < NVN_SHADER_COMPUTE; ++i)
        if (r->program[i])
            return NVN_FRONT_BOUNDARY;

    const NvnFrontTextureConfig *attachment = depth_only ? &depth_target.create_info.config : &target.create_info.config;
    const PokopiaVkTexture *depth_texture = depth_target.native;
    const bool stencil_test = r->stencil_test && depth_texture &&
                              (depth_texture->aspects & VK_IMAGE_ASPECT_STENCIL_BIT);
    Operation operation = {.kind = OP_DRAW, .data.draw = {
        .target = r->targets[0], .depth_target = r->depth_target,
        .program = {r->program[0], r->program[1]},
        .texture_pool = r->texture_pool, .sampler_pool = r->sampler_pool,
        .vertex = r->vertex[0], .index = indexed ? (BufferRange){x[4], (size_t)count * 2} : (BufferRange){0},
        .uniform = {r->uniform[0][0], r->uniform[1][0]},
        .state = {
            .target = target.native, .depth_target = depth_target.native, .target_layer = r->target_layers[0],
            .extent = {attachment->width, attachment->height},
            .vertex_stride = r->streams[0].stride & 0xfff, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            .index_type = VK_INDEX_TYPE_UINT16,
            .viewport = {r->viewport[0], r->viewport[1] + r->viewport[3], r->viewport[2],
                         -r->viewport[3], r->depth_range[0], r->depth_range[1]},
            .scissor = {{r->scissor[0], r->scissor[1]}, {(uint32_t)r->scissor[2], (uint32_t)r->scissor[3]}},
            .color_write_mask = r->color_write_mask, .polygon_mode = VK_POLYGON_MODE_FILL,
            .cull_mode = VK_CULL_MODE_NONE,
            .front_face = r->front_face ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE,
            .blend_enable = r->blend_enable, .blend = snapshot_blend(replay, r),
            .depth_test = r->depth_test, .depth_write = r->depth_write, .stencil_test = stencil_test,
            .vertex_count = indexed ? 0 : count, .first_vertex = indexed ? 0 : (uint32_t)x[2],
            .index_count = indexed ? count : 0, .base_vertex = base_vertex ? (int32_t)x[5] : 0,
            .instance_count = instanced ? (uint32_t)x[7] : 1, .first_instance = instanced ? (uint32_t)x[6] : 0,
        },
    }};
    if (stencil_test && (!snapshot_stencil(r, 0, &operation.data.draw.state.stencil[0]) ||
                         !snapshot_stencil(r, 1, &operation.data.draw.state.stencil[1])))
        return NVN_FRONT_INVALID_GUEST;
    memcpy(operation.data.draw.fragment_textures, r->textures[NVN_SHADER_FRAGMENT],
           sizeof operation.data.draw.fragment_textures);
    const unsigned required_attributes = indexed ? 3 : 1;
    for (unsigned i = 0; i < r->attribute_count; ++i) {
        const NvnFrontVertexAttribInfo *attribute = &r->attributes[i];
        if (i >= 4 || !attribute->enabled) {
            if (attribute->enabled || i < required_attributes)
                return NVN_FRONT_BOUNDARY;
            continue;
        }
        if (attribute->stream)
            return NVN_FRONT_BOUNDARY;
        operation.data.draw.state.attributes[i] = (VkVertexInputAttributeDescription){
            i, 0, nvn_guest_texture_vk_format(attribute->format), attribute->offset,
        };
    }
    if (instanced)
        return NVN_FRONT_BOUNDARY;
    /* R62: keep the general path's binding state too, so run_draw() can fall
     * back to it when the pinned path rejects the draw at run time (R61's
     * tonemap pass, which puts every frame on screen, failed exactly there). */
    Draw *fallback = &operation.data.draw;
    memcpy(fallback->vertex_textures, r->textures[NVN_SHADER_VERTEX], sizeof fallback->vertex_textures);
    for (unsigned stage = 0; stage < 2; ++stage)
        memcpy(fallback->uniforms[stage], r->uniform[stage], sizeof fallback->uniforms[stage]);
    snapshot_draw_storage(replay, r, fallback);
    memcpy(fallback->streams, r->vertex, sizeof fallback->streams);
    const unsigned fallback_attributes = r->attribute_count < GENERIC_ATTRIBUTE_SLOTS ?
                                         r->attribute_count : GENERIC_ATTRIBUTE_SLOTS;
    memcpy(fallback->attributes, r->attributes, fallback_attributes * sizeof fallback->attributes[0]);
    fallback->attribute_count = (uint8_t)fallback_attributes;
    memcpy(fallback->stream_info, r->streams, sizeof fallback->stream_info);
    fallback->nvn_topology = 4; /* the pinned path records triangle lists only */
    fallback->index_size = indexed ? 2 : 0;
    fallback->cull = r->cull;
    fallback->depth_func = r->depth_func;
    if (!indexed)
        return append_metered(replay, r, &operation, 16, 0);
    const size_t bytes = !base_vertex ? 24 : (operation.data.draw.state.base_vertex ? 72 : 48);
    return append_metered(replay, r, &operation, bytes, 0);
}

static NvnFrontReplyKind record_dispatch_strict(NvnReplay *replay, const uint64_t x[32]);

/* R52: a compute dispatch the bridge cannot run (untranslated shader or
 * unknown resource layout) is dropped with its 16-byte control record still
 * charged, matching draws. */
static NvnFrontReplyKind record_dispatch(NvnReplay *replay, const uint64_t x[32])
{
    const NvnFrontReplyKind result = record_dispatch_strict(replay, x);
    if (result != NVN_FRONT_BOUNDARY)
        return result;
    Recording *r = *find_recording(replay, x[0]);
    if (!r || !charge_recording(replay, r, 0, 16))
        return NVN_FRONT_BOUNDARY;
    ++skip_counts[SKIP_RECORD];
    {
        /* R73: say which dispatch was dropped and why. */
        NvnFrontProgramInfo program;
        PokopiaVkProgramStage stage = {0};
        const bool linked = require_program_stage(replay->config.front, r->device, r->program[NVN_SHADER_COMPUTE],
                                                  NVN_SHADER_COMPUTE, &program, &stage);
        char note[128];
        snprintf(note, sizeof note, "record dispatch dropped %s: %s", stage.hash ? stage.hash : "-",
                 !linked ? "program not linked or not translated" : !stage.resources ? "no resource list" :
                                                                    "pinned layout rejected it");
        note_skip(note);
    }
    if (nvn_replay_trace_log && nvn_replay_trace_submits > 0) {
        NvnFrontProgramInfo program;
        PokopiaVkProgramStage stage = {0};
        require_program_stage(replay->config.front, r->device, r->program[NVN_SHADER_COMPUTE], NVN_SHADER_COMPUTE,
                              &program, &stage);
        fprintf(nvn_replay_trace_log, "rec dispatch SKIP %s %ux%ux%u\n", stage.hash ? stage.hash : "-",
                (unsigned)x[1], (unsigned)x[2], (unsigned)x[3]);
    }
    return NVN_FRONT_HANDLED;
}

static NvnFrontReplyKind record_dispatch_strict(NvnReplay *replay, const uint64_t x[32])
{
    Recording *r = *find_recording(replay, x[0]);
    if (!r)
        return NVN_FRONT_INVALID_GUEST;
    if (!replay->config.compute)
        return NVN_FRONT_BOUNDARY;
    NvnFrontProgramInfo program;
    PokopiaVkProgramStage stage;
    if (!require_program_stage(replay->config.front, r->device, r->program[NVN_SHADER_COMPUTE],
                               NVN_SHADER_COMPUTE, &program, &stage))
        return NVN_FRONT_BOUNDARY;
    const ComputeAbi abi = compute_abi(&stage);
    const uint32_t groups[] = {(uint32_t)x[1], (uint32_t)x[2], (uint32_t)x[3]};
    if (abi == COMPUTE_UNSUPPORTED && replay->config.compute_generic && stage.resources) {
        /* R73: keep every compute binding; run_compute_generic() maps the
         * shader's c[0] offsets to these slots when the list is submitted. */
        Operation operation = {.kind = OP_DISPATCH, .data.dispatch = {
            .generic = true, .program = r->program[NVN_SHADER_COMPUTE], .texture_pool = r->texture_pool,
            .sampler_pool = r->sampler_pool, .groups = {groups[0], groups[1], groups[2]},
        }};
        ComputeDispatch *d = &operation.data.dispatch;
        memcpy(d->images, r->compute_images, sizeof d->images);
        memcpy(d->uniforms, r->uniform[NVN_SHADER_COMPUTE], sizeof d->uniforms);
        for (unsigned i = 0; i < TEXTURE_SLOTS; ++i)
            d->textures[i] = r->textures[NVN_SHADER_COMPUTE][i];
        for (unsigned i = 0; i < COMPUTE_STORAGE_SLOTS; ++i)
            d->ssbo[i] = r->compute_storage[i];
        return append_metered(replay, r, &operation, 0, 16);
    }
    const size_t cluster_bytes = pokopia_cluster_output_bytes(groups);
    if (abi == COMPUTE_UNSUPPORTED ||
        (abi == COMPUTE_RESET_COUNTER && (groups[0] != 1 || groups[1] != 1 || groups[2] != 1)) ||
        (abi == COMPUTE_CLUSTERED_LIGHTS && (!cluster_bytes || r->compute_storage[0].size != cluster_bytes)))
        return NVN_FRONT_BOUNDARY;
    const Operation operation = {.kind = OP_DISPATCH, .data.dispatch = {
        .program = r->program[NVN_SHADER_COMPUTE], .texture_pool = r->texture_pool,
        .texture_handles = {r->textures[NVN_SHADER_COMPUTE][0], r->textures[NVN_SHADER_COMPUTE][1]},
        .uniform = r->uniform[NVN_SHADER_COMPUTE][0],
        .storage = {r->compute_storage[1], r->compute_storage[0]},
        .groups = {groups[0], groups[1], groups[2]},
    }};
    /* SDK 0x60d9c0 emits a 16-byte dispatch control record. */
    return append_metered(replay, r, &operation, 0, 16);
}

static PokopiaLiveDrawSpan draw_span(const NvnReplayConfig *config, uint64_t device, BufferRange range)
{
    NvnFrontPoolHit hit;
    if (!range.size || !nvn_front_resolve_pool(config->front, device, range.address, range.size, &hit))
        return (PokopiaLiveDrawSpan){0};
    return (PokopiaLiveDrawSpan){config->read_guest(config->opaque, range.address, range.size), range.size};
}

typedef struct {
    bool uniform0;
    int fragment_slots[POKOPIA_LIVE_DRAW_SAMPLE_COUNT];
} DrawAbi;

static bool draw_abi(const char *resources, unsigned stage, DrawAbi *abi)
{
    *abi = (DrawAbi){.fragment_slots = {-1, -1}};
    if (!resources)
        return false;

    const char *uniform = stage == NVN_SHADER_VERTEX ? "cb3=s0b4" : "cb3=s0b22";
    for (const char *token = resources; *token;) {
        const size_t length = strcspn(token, " ");
        if (length == strlen(uniform) && !strncmp(token, uniform, length) && !abi->uniform0) {
            abi->uniform0 = true;
        } else if (length) {
            /* NVN graphics c[2] stores one 64-bit handle per sampler
               slot, beginning at word 8. The cache writes c[2] as c-1. */
            const char prefix[] = "texTexture2D[c-1:";
            const char suffix[] = "]=s2b";
            const size_t prefix_length = sizeof prefix - 1, suffix_length = sizeof suffix - 1;
            if (stage != NVN_SHADER_FRAGMENT ||
                length <= prefix_length + suffix_length + 3 || strncmp(token, prefix, prefix_length))
                return false;
            const char *number = token + prefix_length;
            const size_t digits = strspn(number, "0123456789");
            if (!digits || digits > 2 || length != prefix_length + digits + suffix_length + 3 ||
                strncmp(number + digits, suffix, suffix_length))
                return false;
            const char *binding = number + digits + suffix_length;
            const unsigned word = (unsigned)strtoul(number, NULL, 10);
            if (word < 8 || (word - 8) % 2 || (word - 8) / 2 >= TEXTURE_SLOTS ||
                binding[0] != '1' || binding[1] != '2' || (binding[2] != '8' && binding[2] != '9'))
                return false;
            const unsigned sample = (unsigned)(binding[2] - '8');
            if (abi->fragment_slots[sample] >= 0)
                return false;
            abi->fragment_slots[sample] = (int)(word - 8) / 2;
        }
        token += length;
        if (*token)
            ++token;
    }
    return true;
}

/* Battle effects request a one-layer array view of a 2D image. The shader
 * determines which of the two compatible Vulkan view types is bound. Leave
 * the mip, format, aspect and swizzle checks to the usual resolver. */
static void normalize_single_layer_view(NvnFrontTextureDescriptorInfo *desc, uint32_t expected_target)
{
    const NvnFrontTextureConfig *cfg = &desc->texture.create_info.config;
    if ((expected_target != TARGET_2D_ARRAY && expected_target != TARGET_2D) ||
        cfg->target != TARGET_2D || cfg->depth != 1 || !desc->has_view ||
        (desc->view[7] & 34u) != 34u || desc->view[6] != TARGET_2D_ARRAY ||
        desc->view[0] || desc->view[1] || desc->view[2] != 1 || desc->view[3])
        return;
    desc->view[6] = TARGET_2D;
}

/* R66: swizzle_out (general draws only) accepts a component swizzle; the
 * pinned paths pass NULL and still require the identity. A view of the whole
 * mip chain is the same as no level selection. */
static bool resolve_sampled_view(const NvnFrontTextureDescriptorInfo *descriptor, PokopiaLiveDrawSample *sample,
                                 uint8_t swizzle_out[4])
{
    if (!descriptor->has_view)
        return true;
    const uint8_t *view = descriptor->view;
    const uint8_t fields = view[7];
    const NvnFrontTextureConfig *config = &descriptor->texture.create_info.config;
    uint16_t layer, layers;
    uint32_t format;
    const uint8_t identity[] = {2, 3, 4, 5};
    memcpy(&layer, view, sizeof layer);
    memcpy(&layers, view + 2, sizeof layers);
    memcpy(&format, view + 8, sizeof format);
    /* Zero counts span the rest of the image. Only whole ranges from zero
     * can use the default sampled view. */
    const bool all_levels = !view[4] && (!view[5] || view[5] == 1 || view[5] == config->levels);
    /* R66: a view of every layer of an array texture is the whole texture. */
    const uint32_t texture_layers = config->target == 4 || config->target == 9 ? config->depth :
                                    config->target == 8 ? 6 : 1;
    const bool all_layers = !layer && (!layers || layers == 1 || layers == texture_layers);
    if (((fields & 1u) && !all_levels) ||
        ((fields & 2u) && !all_layers) ||
        ((fields & 32u) && view[6] != config->target))
        return false;
    if ((fields & 8u) && memcmp(view + 12, identity, sizeof identity)) {
        if (!swizzle_out || view[12] > 5 || view[13] > 5 || view[14] > 5 || view[15] > 5)
            return false;
        memcpy(swizzle_out, view + 12, 4);
    }
    if ((fields & 4u) && format != config->format) {
        if (!sample)
            return false;
        const PokopiaVkTexture *texture = descriptor->texture.native;
        const VkFormat view_format = nvn_guest_texture_vk_format(format);
        if ((!texture->sample_alias_view && !texture->deferred) || view_format == VK_FORMAT_UNDEFINED ||
            view_format != texture->sample_alias_format)
            return false;
        sample->view_format = view_format;
    }
    return true;
}

static bool resolve_fragment_sample(NvnFront *front, uint64_t device, const Draw *record,
                                    unsigned slot, PokopiaLiveDrawSample *sample, NvnFrontTextureInfo *guest_info)
{
    const uint64_t handle = record->fragment_textures[slot];
    NvnFrontDescriptorPoolInfo texture_pool, sampler_pool;
    NvnFrontTextureDescriptorInfo desc;
    if (!nvn_front_get_descriptor_pool(front, record->texture_pool, false, &texture_pool) ||
        !nvn_front_get_descriptor_pool(front, record->sampler_pool, true, &sampler_pool) ||
        texture_pool.device != device || sampler_pool.device != device ||
        !nvn_front_get_texture_descriptor(front, record->texture_pool, (uint32_t)handle & 0xfffff, &desc) ||
        desc.image || !desc.texture.native ||
        !nvn_front_get_sampler_descriptor(front, record->sampler_pool, (uint32_t)(handle >> 20) & 0xfff,
                                          &sample->sampler))
        return false;
    const NvnFrontTextureConfig *texture = &desc.texture.create_info.config;
    if (texture->device != device || texture->target != 1 || texture->depth != 1 || texture->levels != 1)
        return false;
    if (!resolve_sampled_view(&desc, sample, NULL))
        return false;
    *guest_info = desc.texture;
    sample->texture = desc.texture.native;
    sample->guest_info = guest_info;
    return true;
}

/* R61: NVN blend, compare and face enums to Vulkan. NVN BlendFunc: ZERO 1, ONE 2,
 * SRC_COLOR 3 ... SRC_ALPHA_SATURATE 11, SRC1_* 16-19, CONSTANT_* 97-100. */
static NvnFrontBlendInfo expand_pass_blend(PassBlend b)
{
    return (NvnFrontBlendInfo){
        .target = b.target, .src_rgb = b.src_rgb, .dst_rgb = b.dst_rgb,
        .src_alpha = b.src_alpha, .dst_alpha = b.dst_alpha,
        .rgb_equation = b.rgb_equation, .alpha_equation = b.alpha_equation,
    };
}

static bool generic_blend_factor(uint32_t nvn, VkBlendFactor *out)
{
    static const VkBlendFactor basic[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
    };
    static const VkBlendFactor dual[] = {
        VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
        VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    static const VkBlendFactor constant[] = {
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
    };
    if (nvn >= 1 && nvn <= 11)
        *out = basic[nvn - 1];
    else if (nvn >= 16 && nvn <= 19)
        *out = dual[nvn - 16];
    else if (nvn >= 97 && nvn <= 100)
        *out = constant[nvn - 97];
    else
        return false;
    return true;
}

static bool generic_blend_op(uint32_t nvn, VkBlendOp *out)
{
    /* NVN BlendEquation: ADD 1, SUBTRACT 2, REVERSE_SUBTRACT 3, MIN 4, MAX 5. */
    static const VkBlendOp ops[] = {
        VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX,
    };
    if (nvn < 1 || nvn > 5)
        return false;
    *out = ops[nvn - 1];
    return true;
}

/* A texture binding from a resource token such as "texTexture2D|Array[c-1:22]=s2b129".
 * NVN graphics stages keep one 64-bit handle per texture slot in c[2] starting at
 * word 8, which the cache writes as c-1. Returns the slot, the binding and the
 * NVN texture target the shader expects. */
enum { GENERIC_TOKEN_IMAGE, GENERIC_TOKEN_SHADOW, GENERIC_TOKEN_BUFFER };

static bool generic_texture_token(const char *token, size_t length, unsigned *slot, unsigned *binding,
                                  uint32_t *nvn_target, unsigned *kind)
{
    /* R73: shadow (depth compare) and buffer textures. */
    static const struct { const char *type; uint32_t target; unsigned kind; } types[] = {
        {"texTexture2D[", 1, GENERIC_TOKEN_IMAGE}, {"texTexture2D|Array[", 4, GENERIC_TOKEN_IMAGE},
        {"texTexture3D[", 2, GENERIC_TOKEN_IMAGE}, {"texTextureCube[", 8, GENERIC_TOKEN_IMAGE},
        {"texTextureCube|Array[", 9, GENERIC_TOKEN_IMAGE},
        {"texTexture2D|Shadow[", 1, GENERIC_TOKEN_SHADOW}, {"texTexture2D|Array|Shadow[", 4, GENERIC_TOKEN_SHADOW},
        {"texTextureCube|Array|Shadow[", 9, GENERIC_TOKEN_SHADOW},
        {"texTextureBuffer[", 0xa, GENERIC_TOKEN_BUFFER},
    };
    for (size_t i = 0; i < sizeof types / sizeof types[0]; ++i) {
        const size_t prefix = strlen(types[i].type);
        if (length <= prefix || strncmp(token, types[i].type, prefix))
            continue;
        const char *cursor = token + prefix;
        if (strncmp(cursor, "c-1:", 4))
            return false;
        char *end;
        const unsigned long word = strtoul(cursor + 4, &end, 10);
        if (end == cursor + 4 || strncmp(end, "]=s2b", 5) || word < 8 || (word - 8) % 2 ||
            (word - 8) / 2 >= TEXTURE_SLOTS)
            return false;
        char *tail;
        const unsigned long bound = strtoul(end + 5, &tail, 10);
        if (tail == end + 5 || (size_t)(tail - token) != length)
            return false;
        *slot = (unsigned)(word - 8) / 2;
        *binding = (unsigned)bound;
        *nvn_target = types[i].target;
        *kind = types[i].kind;
        return true;
    }
    return false;
}

/* Maxwell c[0] descriptor offsets in shader metadata are word indices, four words per slot.
 * The NVN fragment stage uses hardware graphics stage four. Compute has a separate layout. */
enum { NVN1_VERTEX_SB = 0x44, NVN1_FRAGMENT_SB = 0x144, NVN1_COMPUTE_UB = 0x84, NVN1_COMPUTE_SB = 0xc4 };

/* The NVN1 fragment handle table starts at word 8 of c[2]. Its 32 texture
 * handles are followed by eight images. These are word offsets, not bytes.
 * The current translated shaders have one image declaration, set 3 binding 32. */
enum { FRAGMENT_IMAGE_WORD = 8 + TEXTURE_SLOTS * 2 };

static bool fragment_image_token(const char *token, size_t length, unsigned *slot, uint32_t *target)
{
    const char *prefix = "imgTexture2D[c2:";
    *target = 1;
    if (strncmp(token, prefix, strlen(prefix))) {
        prefix = "imgTexture2D|Array[c2:";
        *target = 4;
        if (strncmp(token, prefix, strlen(prefix)))
            return false;
    }
    const char *start = token + strlen(prefix);
    char *end;
    const unsigned long word = strtoul(start, &end, 10);
    if (start == end || word < FRAGMENT_IMAGE_WORD || word >= FRAGMENT_IMAGE_WORD + 16 ||
        (word - FRAGMENT_IMAGE_WORD) % 2 || (size_t)(end - token) + 7 != length || memcmp(end, "]=s3b32", 7))
        return false;
    *slot = (unsigned)(word - FRAGMENT_IMAGE_WORD) / 2;
    return true;
}

static PokopiaLiveDrawSpan fragment_handle_table(const Draw *record, uint64_t table[64])
{
    memset(table, 0, 64 * sizeof table[0]);
    memcpy(table + 4, record->fragment_textures, sizeof record->fragment_textures);
    memcpy(table + FRAGMENT_IMAGE_WORD / 2, record->fragment_images, sizeof record->fragment_images);
    return (PokopiaLiveDrawSpan){table, 64 * sizeof table[0]};
}

/* Only write through an explicitly registered image of the right shape. A
 * sampled view, a different mip or a subset of array layers is not equivalent. */
/* Rate limit per issue, shader and slot, so early menu draws cannot hide a later scene. */
enum { DIAG_IMAGE, DIAG_TEXTURE, DIAG_BLEND, DIAG_UNIFORM, DIAG_ATTACHMENT, DIAG_COUNT };
static bool replay_diagnostic(unsigned type, const char *hash, unsigned slot)
{
    static struct { char hash[20]; unsigned slot; } seen[DIAG_COUNT][32];
    static unsigned counts[DIAG_COUNT];
    if (!nvn_replay_error_log || !hash || counts[type] >= 32)
        return false;
    for (unsigned i = 0; i < counts[type]; ++i)
        if (seen[type][i].slot == slot && !strcmp(seen[type][i].hash, hash))
            return false;
    unsigned i = counts[type]++;
    snprintf(seen[type][i].hash, sizeof seen[type][i].hash, "%s", hash);
    seen[type][i].slot = slot;
    return true;
}

static const char *resolve_fragment_image(const NvnReplayConfig *config, uint64_t device, const Draw *record,
                                          unsigned slot, uint32_t target, const char *hash, PokopiaGenericDraw *draw)
{
    if (draw->fragment_image || slot >= 8 || !(record->fragment_image_mask & (1u << slot)))
        return "image slot not bound or repeated";
    NvnFrontDescriptorPoolInfo pool;
    NvnFrontTextureDescriptorInfo desc;
    const uint64_t handle = record->fragment_images[slot];
    if (handle > 0xfffff || !nvn_front_get_descriptor_pool(config->front, record->texture_pool, false, &pool) ||
        pool.device != device ||
        !nvn_front_get_texture_descriptor(config->front, record->texture_pool, (uint32_t)handle, &desc) ||
        !desc.image || !desc.texture.native)
        return "not a registered storage image";
    const NvnFrontTextureConfig *c = &desc.texture.create_info.config;
    PokopiaVkTexture *t = desc.texture.native;
    if (c->device != device || !t->storage_view || !t->backing.image || t->aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
        c->target != target || t->sample_view_type != (target == 4 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D))
        return "storage view missing or wrong dimension";
    if (desc.has_view) {
        const uint8_t *v = desc.view;
        uint16_t layer, count;
        uint32_t format;
        memcpy(&layer, v, 2);
        memcpy(&count, v + 2, 2);
        memcpy(&format, v + 8, 4);
        if (((v[7] & 1) && (v[4] || v[5] > 1)) || ((v[7] & 2) && (layer || (count && count != t->array_layers))) ||
            ((v[7] & 4) && format != c->format) || ((v[7] & 8) && memcmp(v + 12, (uint8_t[]){2,3,4,5}, 4)) ||
            ((v[7] & 32) && v[6] != target))
            return "unsupported mip, layer or format override";
    }
    /* Only one module in the current cache declares R32ui. Other active
     * fragment image stores are unformatted floating-point writes. */
    const bool integer = hash && !strcmp(hash, "91693f70713fbd64");
    /* This module only writes float +0 to the three layers. The resulting
     * bits are also integer zero, unlike an arbitrary float storage write. */
    const bool zero_fill = t->format == VK_FORMAT_R32_UINT && t->float_storage_view &&
                           hash && !strcmp(hash, "bd3595f5b8f9b324");
    if (integer ? t->format != VK_FORMAT_R32_UINT : !zero_fill &&
        (t->format != VK_FORMAT_R8G8B8A8_UNORM && t->format != VK_FORMAT_R8G8B8A8_SRGB &&
         t->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&
         t->format != VK_FORMAT_R16G16B16A16_SFLOAT && t->format != VK_FORMAT_R32G32B32A32_SFLOAT)) {
        if (replay_diagnostic(DIAG_IMAGE, hash, slot))
            fprintf(nvn_replay_error_log, "NVN image mismatch fs=%s slot=%u target=%u need=%s vk=%u nvn=%u extent=%ux%ux%u\n",
                    hash, slot, target, integer ? "R32ui" : "float", (unsigned)t->format, c->format,
                    t->extent.width, t->extent.height, t->array_layers);
        return "storage format does not match image type";
    }
    draw->fragment_image = t;
    draw->float_storage_alias = zero_fill;
    static unsigned logged;
    if (nvn_replay_error_log && logged < 8) {
        ++logged;
        fprintf(nvn_replay_error_log, "NVN fragment image resolved slot=%u binding=32 target=%u format=%u size=%ux%ux%u\n",
                slot, target, (unsigned)t->format, t->extent.width, t->extent.height, t->array_layers);
    }
    return NULL;
}

static bool storage_token(const char *token, size_t length, unsigned *word, unsigned *binding)
{
    if (length < 14 || strncmp(token, "sb[c0+0x", 8))
        return false;
    char *end;
    const unsigned long index = strtoul(token + 8, &end, 16);
    if (end == token + 8 || index > 0x3ff || strncmp(end, "]=s1b", 5))
        return false;
    char *tail;
    const unsigned long b = strtoul(end + 5, &tail, 10);
    if (tail == end + 5 || (size_t)(tail - token) != length || b > UINT32_MAX)
        return false;
    *word = (unsigned)index;
    *binding = (unsigned)b;
    return true;
}

static bool storage_slot(unsigned word, unsigned base, unsigned *slot)
{
    if (word < base || (word - base) % 4 || (word - base) / 4 >= COMPUTE_STORAGE_SLOTS)
        return false;
    *slot = (word - base) / 4;
    return true;
}

static bool resolve_draw_storage(const NvnReplayConfig *config, uint64_t device, const Draw *record,
                                 unsigned stage, unsigned word, unsigned binding, PokopiaGenericDraw *draw)
{
    unsigned slot;
    if (draw->storage_count >= POKOPIA_GENERIC_STORAGE ||
        !storage_slot(word, stage == NVN_SHADER_VERTEX ? NVN1_VERTEX_SB : NVN1_FRAGMENT_SB, &slot))
        return false;
    for (unsigned i = 0; i < draw->storage_count; ++i)
        if (draw->storage[i].binding == binding)
            return false; /* conflicting declarations cannot share a descriptor */
    const BufferRange range = record->graphics_storage[stage][slot];
    const PokopiaLiveDrawSpan span = draw_span(config, device, range);
    if (!span.data || config->write_guest(config->opaque, range.address, range.size) != span.data)
        return false;
    draw->storage[draw->storage_count++] = (PokopiaDrawStorage){
        binding, stage == NVN_SHADER_VERTEX ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT, span};
    return true;
}

/* c[0] is borrowed only until draw_generic returns, like the per-draw screen constants. */
static PokopiaLiveDrawSpan draw_driver_constants(const Draw *record, unsigned stage, uint8_t *c0)
{
    const unsigned base = stage == NVN_SHADER_VERTEX ? NVN1_VERTEX_SB : NVN1_FRAGMENT_SB;
    memset(c0, 0, 0x1000);
    for (unsigned i = 0; i < COMPUTE_STORAGE_SLOTS; ++i) {
        const BufferRange range = record->graphics_storage[stage][i];
        const uint32_t size = (uint32_t)range.size;
        memcpy(c0 + base * 4 + i * 16, &range.address, 8);
        memcpy(c0 + base * 4 + i * 16 + 8, &size, 4);
    }
    if (stage == NVN_SHADER_VERTEX)
        memcpy(c0 + 0x644, &record->state.first_instance, 4);
    return (PokopiaLiveDrawSpan){c0, 0x1000};
}

/* R66: detailed notes for draws the general path skips, capped so they never crowd out the other notes. */
static void note_skip_detail(const char *text)
{
    if (skip_note_count < SKIP_NOTES - 24)
        note_skip(text);
    else
        note_skip("general draw: (more skip details dropped)");
}

/* R87: set by the loader: an RGBA8 texel buffer of this many bytes. */
PokopiaVkTexture *(*nvn_replay_texel_placeholder)(uint64_t bytes);
/* R87: set by the loader (see pokopia_vk_volume_placeholder). */
void *(*nvn_replay_volume_placeholder)(const NvnFrontTextureConfig *like, uint32_t rgba8);

/* A view can override the plane set by the texture builder. Z-A binds
 * a D32S8 image twice to fetch material flags and depth independently.
 * Zero selects the original view, which also covers color descriptors
 * whose view builders unconditionally set a depth/stencil mode. */
static bool sampled_aspect(const NvnFrontTextureDescriptorInfo *desc, VkImageAspectFlags aspects,
                           VkImageAspectFlags *out)
{
    *out = 0;
    if (!desc->has_view || !(desc->view[7] & 16u) || !(aspects & VK_IMAGE_ASPECT_DEPTH_BIT))
        return true;
    const unsigned mode = desc->view[7] >> 6;
    const VkImageAspectFlags aspect = mode ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    if (mode > 1 || !(aspects & aspect))
        return false;
    if (mode != desc->texture.create_info.config.depth_stencil_mode)
        *out = aspect;
    return true;
}

static bool neutral_cube_signature(const NvnFrontTextureConfig *config, VkFormat native)
{
    return config->width == config->height &&
           ((config->width == 32 && config->format == 0x4d && native == VK_FORMAT_BC7_UNORM_BLOCK) ||
            ((config->width == 16 || config->width == 32) &&
             config->format == 0x49 && native == VK_FORMAT_BC4_UNORM_BLOCK));
}

static bool generic_resolve_texture(NvnFront *front, uint64_t device, uint64_t record_texture_pool,
                                    uint64_t record_sampler_pool, uint64_t handle,
                                    uint32_t expected_target, PokopiaGenericTexture *out, NvnFrontTextureInfo *info,
                                    bool execute)
{
    const struct { uint64_t texture_pool, sampler_pool; } pools = {record_texture_pool, record_sampler_pool},
                                                          *record = &pools;
#define note_skip_detail(text) do { if (execute) note_skip_detail(text); } while (0)
    NvnFrontDescriptorPoolInfo texture_pool, sampler_pool;
    NvnFrontTextureDescriptorInfo desc;
    char note[160];
    if (!nvn_front_get_descriptor_pool(front, record->texture_pool, false, &texture_pool) ||
        !nvn_front_get_descriptor_pool(front, record->sampler_pool, true, &sampler_pool) ||
        texture_pool.device != device || sampler_pool.device != device) {
        TRACE("pool miss texture=%llx sampler=%llx device=%llx\n", (unsigned long long)record_texture_pool,
              (unsigned long long)record_sampler_pool, (unsigned long long)device);
        note_skip_detail("general draw texture: descriptor pools unknown");
        return false;
    }
    if (!nvn_front_get_texture_descriptor(front, record->texture_pool, (uint32_t)handle & 0xfffff, &desc)) {
        note_skip_detail(handle ? "general draw texture: texture id not registered" :
                                  "general draw texture: handle is 0 (nothing bound)");
        return false;
    }
    if (desc.image || !desc.texture.native) {
        const NvnFrontTextureConfig *c = &desc.texture.create_info.config;
        snprintf(note, sizeof note, "general draw texture: %s target=%u fmt=%u %ux%ux%u",
                 desc.image ? "id is an image descriptor" : "no Vulkan backing", c->target, c->format,
                 c->width, c->height, c->depth);
        note_skip_detail(note);
        return false;
    }
    if (!nvn_front_get_sampler_descriptor(front, record->sampler_pool, (uint32_t)(handle >> 20) & 0xfff,
                                          &out->sampler)) {
        note_skip_detail("general draw texture: sampler id not registered");
        return false;
    }
    const NvnFrontTextureConfig *config = &desc.texture.create_info.config;
    const uint32_t target = config->target;
    /* A cube array texture also serves a cube view, and (R73) a 2D texture a
     * 2D array binding through a one-layer array view; otherwise the targets
     * must agree. The game binds 8x8 and 128x128 2D placeholders to array slots. */
    const bool as_array = expected_target == 4 && target == 1;
    const PokopiaVkTexture *native = desc.texture.native;
    const bool as_cube = expected_target == TARGET_CUBE && target == TARGET_2D_ARRAY &&
        config->depth == 6 && config->width == config->height &&
        native->array_layers == 6 && native->aspects == VK_IMAGE_ASPECT_COLOR_BIT;
    if (as_cube && desc.has_view && (desc.view[7] & 32u) && desc.view[6] == TARGET_CUBE)
        desc.view[6] = TARGET_2D_ARRAY; /* validated override on this local descriptor copy */
    /* R87: a shader sampling a 3D texture where the game bound its small 2D
     * placeholder (8x8 RGBA8; ~13 draws a frame outdoors, among them the sky's)
     * gets a 1x1x1 volume of the placeholder's first texel; the GPU would have
     * drawn them anyway. */
    if (expected_target == 2 && target == 1 && config->depth == 1 && config->width <= 64 && config->height <= 64 &&
        nvn_replay_volume_placeholder) {
        uint32_t rgba = UINT32_MAX;
        if (desc.texture.create_info.storage_address)
            memcpy(&rgba, (const void *)(uintptr_t)desc.texture.create_info.storage_address, sizeof rgba);
        void *volume = nvn_replay_volume_placeholder(config, rgba);
        PokopiaLiveDrawSample sample = {0};
        if (volume && resolve_sampled_view(&desc, &sample, out->swizzle)) {
            *info = desc.texture;
            out->texture = volume;
            out->guest_info = NULL;
            out->view_format = VK_FORMAT_UNDEFINED;
            out->as_array = false;
            return true;
        }
    }
    /* One-layer placeholders cannot be made into valid cube views.
     * The city pan uses a 16x16 RGTC1 image. The Battle Zone corners
     * and trainer introduction bind the 32x32 version to a cube slot. */
    if (expected_target == TARGET_CUBE && target == TARGET_2D && config->depth == 1 &&
        desc.has_view && desc.view[7] == 0x3f && native->array_layers == 1 &&
        neutral_cube_signature(config, native->format)) {
        out->neutral_cube = true;
        out->texture = NULL;
        out->guest_info = NULL;
        return true;
    }
    if (target != expected_target && !(expected_target == 8 && target == 9) && !as_array && !as_cube) {
        snprintf(note, sizeof note, "general draw texture: shader wants target %u, texture is %u fmt=%u %ux%ux%u view=%d",
                 expected_target, target, config->format, config->width, config->height, config->depth,
                 desc.has_view ? desc.view[7] : -1);
        note_skip_detail(note);
        return false;
    }
    PokopiaLiveDrawSample sample = {0};
    if (native->array_layers == 1)
        normalize_single_layer_view(&desc, expected_target);
    if (!resolve_sampled_view(&desc, &sample, out->swizzle)) {
        uint16_t layer, layers;
        uint32_t format;
        memcpy(&layer, desc.view, sizeof layer);
        memcpy(&layers, desc.view + 2, sizeof layers);
        memcpy(&format, desc.view + 8, sizeof format);
        snprintf(note, sizeof note,
                 "general draw texture: view rejected fields=0x%x level=%u+%u layer=%u+%u vtarget=%u fmt=%u->%u swz=%u%u%u%u tex target=%u levels=%u",
                 desc.view[7], desc.view[4], desc.view[5], layer, layers, desc.view[6], config->format, format,
                 desc.view[12], desc.view[13], desc.view[14], desc.view[15], target, config->levels);
        note_skip_detail(note);
        return false;
    }
#undef note_skip_detail
    *info = desc.texture;
    out->texture = desc.texture.native;
    out->guest_info = info;
    out->view_format = sample.view_format;
    if (!sampled_aspect(&desc, native->aspects, &out->view_aspect))
        return false;
    out->as_array = as_array;
    out->as_cube = as_cube;
    return true;
}

/* R73: a texTextureBuffer binding: the NVN buffer texture's texel backing
 * (registered when the texture was created) and its guest bytes. */
static bool generic_resolve_texel(const NvnReplayConfig *config, uint64_t device, uint64_t record_texture_pool,
                                  uint64_t handle, PokopiaGenericTexture *out, uint64_t *source, bool execute)
{
    const struct { uint64_t texture_pool; } pools = {record_texture_pool}, *record = &pools;
    NvnFrontDescriptorPoolInfo texture_pool;
    NvnFrontTextureDescriptorInfo desc;
    if (!nvn_front_get_descriptor_pool(config->front, record->texture_pool, false, &texture_pool) ||
        texture_pool.device != device ||
        !nvn_front_get_texture_descriptor(config->front, record->texture_pool, (uint32_t)handle & 0xfffff, &desc) ||
        desc.image || !desc.texture.native) {
        if (execute)
            note_skip(handle ? "general draw texel: texture id unknown" : "general draw texel: handle is 0");
        return false;
    }
    const NvnFrontTextureCreateInfo *info = &desc.texture.create_info;
    PokopiaVkTexture *texture = desc.texture.native;
    /* R87: a 2D placeholder (8x8 RGBA8) bound where the shader reads a buffer
     * texture: its bytes are read as RGBA8 texels, as the GPU would read them
     * (~11 draws a frame outdoors). */
    if (info->config.device == device && info->config.target == 1 && info->storage_size &&
        info->storage_size <= 0x10000 && nvn_replay_texel_placeholder) {
        PokopiaVkTexture *placeholder = nvn_replay_texel_placeholder(info->storage_size);
        if (placeholder) {
            out->texture = placeholder;
            out->texel = &placeholder->texel;
            out->guest_info = NULL;
            *source = info->storage_address;
            return true;
        }
    }
    if (info->config.device != device || info->config.target != 0xa || !texture->texel.device ||
        !texture->texel.bytes || texture->texel.bytes > info->storage_size) {
        if (execute) {
            char note[160];
            snprintf(note, sizeof note, "general draw texel: not a texel-backed buffer texture target=%u fmt=%u bytes=%#llx",
                     info->config.target, info->config.format, (unsigned long long)info->storage_size);
            note_skip(note);
        }
        return false;
    }
    out->texture = texture;
    out->texel = &texture->texel;
    out->guest_info = NULL;
    *source = info->storage_address;
    return true;
}

/* R73: bumped once per submit, so a texel buffer is copied from guest memory
 * by its first general draw in each submit rather than by every draw. */
static uint64_t texel_epoch = 1;

bool pokopia_live_generic_direct(const void *data, size_t bytes);
bool pokopia_live_generic_texel_direct(const void *data, size_t bytes);

/* R80: a shader's resource list parsed once (it was re-parsed with strcspn and
 * strtoul for every draw). Entries hold a copy of the string they parsed. */
typedef struct {
    uint8_t texture, storage, image; /* none: uniform buffer cbN */
    uint8_t kind;
    unsigned cb, binding, slot;
    uint32_t nvn_target;
} ParsedResource;
enum { PARSED_RESOURCES = 64, PARSED_CACHE = 512 };
typedef struct {
    const char *key;
    char *copy;
    unsigned count;
    ParsedResource items[PARSED_RESOURCES];
} ParsedResources;
static ParsedResources *parsed_cache[PARSED_CACHE];

static bool generic_texture_token(const char *token, size_t length, unsigned *slot, unsigned *binding,
                                  uint32_t *nvn_target, unsigned *kind);

/* NULL when any token is something the plain loop must judge (and note). */
static const ParsedResources *parsed_resources(const char *resources)
{
    const size_t at = (size_t)(((uintptr_t)resources >> 3) * UINT64_C(0x9e3779b97f4a7c15) >> 55) % PARSED_CACHE;
    ParsedResources *entry = parsed_cache[at];
    if (entry && entry->key == resources && !strcmp(entry->copy, resources))
        return entry->count == UINT_MAX ? NULL : entry;
    if (!entry) {
        entry = calloc(1, sizeof *entry);
        if (!entry)
            return NULL;
        parsed_cache[at] = entry;
    }
    free(entry->copy);
    entry->copy = strdup(resources);
    entry->key = entry->copy ? resources : NULL;
    entry->count = 0;
    bool ok = entry->copy != NULL;
    for (const char *token = resources; *token && ok;) {
        const size_t length = strcspn(token, " ");
        ParsedResource item = {0};
        if (length > 2 && !strncmp(token, "cb", 2)) {
            char *end;
            item.cb = (unsigned)strtoul(token + 2, &end, 10);
            ok = !strncmp(end, "=s0b", 4);
            item.binding = ok ? (unsigned)strtoul(end + 4, NULL, 10) : 0;
        } else if (length > 3 && !strncmp(token, "tex", 3)) {
            item.texture = 1;
            unsigned kind = 0;
            ok = generic_texture_token(token, length, &item.slot, &item.binding, &item.nvn_target, &kind);
            item.kind = (uint8_t)kind;
        } else if (length > 3 && !strncmp(token, "sb[", 3)) {
            item.storage = 1;
            ok = storage_token(token, length, &item.slot, &item.binding);
        } else if (length > 3 && !strncmp(token, "img", 3)) {
            item.image = 1;
            ok = fragment_image_token(token, length, &item.slot, &item.nvn_target);
        } else if (length) {
            ok = false;
        }
        if (ok && length) {
            ok = entry->count < PARSED_RESOURCES;
            if (ok)
                entry->items[entry->count++] = item;
        }
        token += length;
        if (*token)
            ++token;
    }
    if (!ok)
        entry->count = UINT_MAX;
    return ok ? entry : NULL;
}

/* 1.3.5: draws of the 3D world this frame (depth written at 1024x576 or more: the scene and its shadow map); the
 * loader reads and clears it at each present to keep frame generation off on loading screens. */
volatile unsigned nvn_replay_world_draws;

/* Particle meshes read positions and packed UVs from a short indexed
 * stream plus separate per-instance data. These variants do not consume
 * VertexIndex. Expand its mesh stream in index order for the PS5 fetch
 * path and keep the per-instance bindings intact. */
static bool expand_particle_mesh(const PokopiaGenericDraw *d, PokopiaGenericDraw *out, uint8_t **data,
                                 bool expandable)
{
    if (!d->index_count || !d->vertex_shader.hash)
        return true;
    const char *vs = d->vertex_shader.hash;
    /* Other shaders can share the uniform layout. Restrict the generic
     * path to the matching mesh followed by per-instance streams. */
    if (expandable) {
        expandable = d->binding_count >= 2 && !d->bindings[0].binding &&
            d->bindings[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX &&
            (d->bindings[0].stride == 16 || d->bindings[0].stride == 20 || d->bindings[0].stride == 24);
        for (unsigned i = 1; expandable && i < d->binding_count; ++i)
            expandable = d->bindings[i].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE;
    }
    if (!expandable && strcmp(vs, "3ce33b8eeb056ddc") && strcmp(vs, "972813ea03201cf3") &&
        strcmp(vs, "fc191c469c5461a8") && strcmp(vs, "413eefe35b70764f") &&
        strcmp(vs, "583233278c8fd69a") && strcmp(vs, "052cf9c6549b51a0"))
        return true;
    const unsigned stride = d->bindings[0].stride;
    if (!d->binding_count || d->bindings[0].binding || (stride != 16 && stride != 20 && stride != 24) ||
        d->bindings[0].inputRate != VK_VERTEX_INPUT_RATE_VERTEX || !d->streams[0].data || !d->indices.data ||
        d->index_count > 65536)
        return false;
    for (unsigned i = 1; i < d->binding_count; ++i)
        if (d->bindings[i].inputRate != VK_VERTEX_INPUT_RATE_INSTANCE)
            return false;
    const unsigned width = d->index_type == VK_INDEX_TYPE_UINT32 ? 4 : 2;
    if ((uint64_t)d->first_index + d->index_count > d->indices.bytes / width)
        return false;
    uint8_t *vertices = calloc(d->index_count, 32);
    if (!vertices)
        return false;
    for (size_t i = 0; i < d->index_count; ++i) {
        uint32_t index = 0;
        memcpy(&index, (const uint8_t *)d->indices.data + (d->first_index + i) * width, width);
        const int64_t at = (int64_t)index + d->base_vertex;
        if (at < 0 || (uint64_t)at >= d->streams[0].bytes / stride) {
            free(vertices);
            return false;
        }
        memcpy(vertices + i * 32, (const uint8_t *)d->streams[0].data + at * stride, stride);
    }
    *data = vertices;
    *out = *d;
    out->transient_mesh = true;
    out->bindings[0].stride = 32;
    out->streams[0] = (PokopiaLiveDrawSpan){vertices, d->index_count * 32};
    out->indices = (PokopiaLiveDrawSpan){0};
    out->vertex_count = d->index_count;
    out->first_vertex = out->base_vertex = out->first_index = out->index_count = 0;
    return true;
}

/* The narration overlay and broadcast fade sample the two neighbouring
 * alpha maps only when cb3[0].y is nonzero. In the one-image variant those slots can
 * still hold the 3D grading LUT from the preceding pass. Supply the
 * bound primary 2D texture for the inactive descriptors only. */
static uint64_t fragment_sample_handle(const Draw *record, const PokopiaGenericDraw *draw, const char *hash,
                                       unsigned slot)
{
    if ((slot == 1 || slot == 2) && hash && record->fragment_textures[0] &&
        (!strcmp(hash, "095e6de36398102d") || !strcmp(hash, "77b663b3b85ee276"))) {
        for (unsigned i = 0; i < draw->uniform_count; ++i) {
            const PokopiaGenericUniform *u = &draw->uniforms[i];
            if (u->binding == 22 && u->data.data && u->data.bytes >= 8) {
                uint32_t weight;
                memcpy(&weight, (const uint8_t *)u->data.data + 4, sizeof weight);
                if (!(weight & UINT32_C(0x7fffffff)))
                    return record->fragment_textures[0];
                break;
            }
        }
    }
    return record->fragment_textures[slot];
}

/* The first Z-A bloom upsample levels have no smaller input yet.
 * The shader always reads RGB from both optional slots. Reuse the
 * valid source with a constant black swizzle so it can still produce
 * the blurred image and the brightness threshold for the next level. */
static bool bloom_zero_input(const PokopiaGenericDraw *draw, const char *hash, unsigned slot,
                             PokopiaGenericTexture *out)
{
    if ((slot != 1 && slot != 2) || out->binding != 128 + slot || !draw->texture_count ||
        !hash || strcmp(hash, "0adde9799609e8c4"))
        return false;
    const PokopiaGenericTexture *source = &draw->textures[0];
    if (source->binding != 128 || !source->texture || source->texture->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32)
        return false;
    const uint32_t binding = out->binding;
    *out = *source;
    out->binding = binding;
    /* All four zeroes mean identity internally. The shader ignores alpha. */
    memcpy(out->swizzle, (const uint8_t[]){0, 0, 0, 1}, 4);
    return true;
}

/* These fragment stages only write through a storage image. In particular
 * the three-layer HDR target can itself be the storage destination. Use its
 * raster extent, but do not attach it while writing the same subresources. */
static void select_storage_output(PokopiaGenericDraw *draw)
{
    const char *fs = draw->fragment_shader.hash;
    if (!fs || !draw->fragment_image || !draw->target || draw->depth_target ||
        draw->target->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 || draw->target->array_layers != 3 ||
        (strcmp(fs, "bd3595f5b8f9b324") && strcmp(fs, "91693f70713fbd64") && strcmp(fs, "48888f26f34246cf")))
        return;
    for (unsigned i = 1; i < draw->color_count; ++i)
        if (draw->more_targets[i - 1])
            return;
    draw->target = NULL;
    draw->color_count = 0;
    draw->blend_enable = false;
}

static void trace_texture_miss(const PokopiaVkProgramStage *stages, unsigned stage, const Draw *record,
                               unsigned slot, uint64_t handle, unsigned target, VkExtent2D size)
{
    const char *hash = stages[stage].hash;
    if (!replay_diagnostic(DIAG_TEXTURE, hash, slot + (handle ? TEXTURE_SLOTS : 0)) && !tracing)
        return;
    uint32_t mask = 0;
    for (unsigned i = 0; i < TEXTURE_SLOTS; ++i)
        if (stage == NVN_SHADER_VERTEX ? record->vertex_textures[i] : record->fragment_textures[i])
            mask |= 1u << i;
    fprintf(tracing ? nvn_replay_trace_log : nvn_replay_error_log,
            "NVN texture miss stage=%u hash=%s slot=%u handle=%#llx want=%u bound=%#x rt=%ux%u\n",
            stage, hash ? hash : "-", slot, (unsigned long long)handle, target, mask, size.width, size.height);
}

/* The Vert District binds 1920x1080 color views and a 960x540 depth
 * view in one pass. The render area must fit every attachment. Keep
 * the game's viewport unchanged and clip the scissor to that area. */
static VkExtent2D shared_render_extent(VkExtent2D color, VkExtent2D depth)
{
    return (VkExtent2D){color.width < depth.width ? color.width : depth.width,
                        color.height < depth.height ? color.height : depth.height};
}

/* NVN scissor coordinates may start outside the render area. Vulkan
 * requires nonnegative offsets and signed 32-bit sums. Do the intersection
 * in wide arithmetic, keeping an empty clip empty. */
static VkRect2D clip_draw_scissor(VkRect2D area, VkExtent2D extent)
{
    int64_t right = (int64_t)area.offset.x + area.extent.width;
    int64_t bottom = (int64_t)area.offset.y + area.extent.height;
    if (right > extent.width)
        right = extent.width;
    if (bottom > extent.height)
        bottom = extent.height;
    if (right > INT32_MAX)
        right = INT32_MAX;
    if (bottom > INT32_MAX)
        bottom = INT32_MAX;
    const int32_t x = area.offset.x > 0 ? area.offset.x : 0;
    const int32_t y = area.offset.y > 0 ? area.offset.y : 0;
    if (right <= x || bottom <= y)
        return (VkRect2D){0};
    return (VkRect2D){{x, y}, {(uint32_t)(right - x), (uint32_t)(bottom - y)}};
}

static NvnFrontReplyKind run_draw_generic(NvnReplay *replay, uint64_t device, const Draw *record, bool execute)
{
    const NvnReplayConfig *config = &replay->config;
#define GENERIC_SKIP(why) do { if (execute) { ++skip_counts[SKIP_RUN]; if (why) note_skip(why); \
                                             TRACE("draw SKIP %s\n", (why) ? (const char *)(why) : "-"); } \
                               return NVN_FRONT_HANDLED; } while (0)
    if (!config->draw_generic)
        GENERIC_SKIP(NULL);
    /* Keep holes: fragment output locations map to NVN slot numbers. The
     * G-buffer binds color1..4 and depth while leaving color0 empty. */
    const uint32_t slots = record->target_count ? record->target_count : (record->target ? 1u : 0u);
    if (slots > COLOR_TARGETS)
        GENERIC_SKIP("general draw: too many colour targets");
    uint32_t first = 0;
    while (first < slots && !(first ? record->more_targets[first - 1] : record->target))
        ++first;
    const bool has_color = first < slots;
    if (!has_color && !record->depth_target && !record->feedback[0].address) {
        if (execute && (tracing || nvn_replay_error_log)) {
            PokopiaVkProgramStage stage[2] = {0};
            for (unsigned i = 0; i < 2; ++i) {
                NvnFrontProgramInfo program;
                if (record->program[i] && get_program(config->front, device, record->program[i], &program))
                    pokopia_vk_program_stage(program.native, i, &stage[i]);
            }
            if (tracing || replay_diagnostic(DIAG_ATTACHMENT, stage[1].hash, record->state.instance_count))
                fprintf(tracing ? nvn_replay_trace_log : nvn_replay_error_log,
                        "NVN missing attachment vs=%s fs=%s vp=%gx%g n=%u indices=%u instances=%u first=%u\n",
                        stage[0].hash ? stage[0].hash : "-", stage[1].hash ? stage[1].hash : "-",
                        (double)record->state.viewport.width, (double)record->state.viewport.height,
                        record->state.vertex_count, record->state.index_count, record->state.instance_count,
                        record->state.first_instance);
        }
        GENERIC_SKIP("general draw: no usable attachment in current pass");
    }
    if (has_color && record->unsupported_color)
        GENERIC_SKIP("general draw: logic op or alpha test enabled");
    if (has_color && !record->program[NVN_SHADER_FRAGMENT])
        GENERIC_SKIP("general draw: colour target without fragment program");
    if (!(record->state.viewport.width > 0) || !record->state.viewport.height ||
        !record->state.scissor.extent.width || !record->state.scissor.extent.height) {
        TRACE("empty rect vp=%g,%g,%gx%g sc=%d,%d,%ux%u\n", (double)record->state.viewport.x,
              (double)record->state.viewport.y, (double)record->state.viewport.width,
              (double)record->state.viewport.height, record->state.scissor.offset.x, record->state.scissor.offset.y,
              record->state.scissor.extent.width, record->state.scissor.extent.height);
        return NVN_FRONT_HANDLED; /* covers no pixels: nothing is lost, so it is not a skip */
    }
    PokopiaGenericDraw draw = {0};
    if (record->feedback[0].address)
        draw.extent = record->state.extent;
    uint8_t driver_constants[2][0x1000];
    uint64_t fragment_handles[64];
    bool vertex_uniform[POKOPIA_GENERIC_UNIFORMS] = {0};
    NvnFrontTextureInfo attachment;
    /* R63: a target released or re-created since recording skips the draw
     * instead of stopping the game. */
    if (has_color) {
        draw.color_count = slots;
        for (uint32_t i = first; i < slots; ++i) {
            const uint64_t address = i ? record->more_targets[i - 1] : record->target;
            if (!address)
                continue;
            if (!get_layered_color_target(replay, device, address, &attachment))
                GENERIC_SKIP("general draw: color target no longer renderable");
            PokopiaVkTexture *color = attachment.native;
            if (color->volume_layers) {
                /* NVN can pass eight slots with the last seven unbound. */
                if (i || record->depth_target)
                    GENERIC_SKIP("general draw: layered volume with other attachments");
                for (uint32_t j = 1; j < slots; ++j)
                    if (record->more_targets[j - 1])
                        GENERIC_SKIP("general draw: layered volume with another colour attachment");
                draw.color_count = 1;
            }
            if (i)
                draw.more_targets[i - 1] = color;
            else
                draw.target = color;
            draw.color_layers[i] = record->target_count ? record->target_layers[i] : record->state.target_layer;
            draw.color_levels[i] = record->target_count ? record->target_levels[i] : 0;
            if (draw.color_levels[i] >= attachment.create_info.config.levels)
                GENERIC_SKIP("general draw: target level beyond the texture");
            if (draw.color_layers[i] >= color->array_layers)
                GENERIC_SKIP("general draw: target layer beyond the texture");
            const uint32_t w = mip_size(attachment.create_info.config.width, draw.color_levels[i]);
            const uint32_t h = mip_size(attachment.create_info.config.height, draw.color_levels[i]);
            if (i == first)
                draw.extent = (VkExtent2D){w, h};
            else if (w != draw.extent.width || h != draw.extent.height)
                GENERIC_SKIP("general draw: MRT targets differ in size");
        }
        draw.color_write_masks = record->target_count ? record->color_write_masks :
                                                        (uint32_t)record->state.color_write_mask;
        draw.blend_mask = record->target_count ? record->blend_mask : (record->state.blend_enable ? 1u : 0u);
    }
    if (record->depth_target) {
        if (!get_depth_target(replay, device, record->depth_target, &attachment))
            GENERIC_SKIP("general draw: depth target no longer usable");
        draw.depth_target = attachment.native;
        draw.depth_level = record->depth_level;
        draw.depth_layer = record->depth_layer;
        if (draw.depth_level >= attachment.create_info.config.levels ||
            draw.depth_layer >= draw.depth_target->array_layers)
            GENERIC_SKIP("general draw: invalid depth view");
        const uint32_t w = mip_size(attachment.create_info.config.width, draw.depth_level);
        const uint32_t h = mip_size(attachment.create_info.config.height, draw.depth_level);
        const VkExtent2D depth = {w, h};
        draw.extent = has_color ? shared_render_extent(draw.extent, depth) : depth;
    }

    NvnFrontTextureInfo texture_infos[POKOPIA_GENERIC_TEXTURES];
    uint64_t texel_sources[POKOPIA_GENERIC_TEXTURES] = {0};
    const PokopiaVkProgram *programs[2] = {0};
    PokopiaVkProgramStage stages[2] = {0};
    /* A depth reduction or alpha test may use a fragment shader without
     * any colour attachments. Keep the stage and its sampled resources. */
    const unsigned stage_count = has_color || (record->depth_target && record->program[NVN_SHADER_FRAGMENT]) ? 2 : 1;
    for (unsigned stage = 0; stage < stage_count; ++stage) {
        NvnFrontProgramInfo program;
        if (!require_program_stage(config->front, device, record->program[stage], stage, &program, &stages[stage])) {
            static unsigned noted;   /* Z-A bring-up: which stage and why */
            if (noted < 8) {
                ++noted;
                char note[160];
                snprintf(note, sizeof note, "general draw: stage%u unavailable program=%#llx hash=%s", stage,
                         (unsigned long long)record->program[stage], stages[stage].hash ? stages[stage].hash : "-");
                note_skip_detail(note);
            }
            GENERIC_SKIP("general draw: program stage unavailable");
        }
        /* R95: debug/skip in the mailbox names a shader hash whose draws are skipped. */
        if (nvn_replay_skip_hash[0] && stages[stage].hash && !strcmp(stages[stage].hash, nvn_replay_skip_hash))
            GENERIC_SKIP(NULL);
        programs[stage] = program.native;
        const char *resources = stages[stage].resources ? stages[stage].resources : "";
        const ParsedResources *parsed = parsed_resources(resources);
        for (unsigned item_at = 0; parsed && item_at < parsed->count; ++item_at) {
            const ParsedResource *item = &parsed->items[item_at];
            if (item->image) {
                const char *why = stage == NVN_SHADER_FRAGMENT ?
                    resolve_fragment_image(config, device, record, item->slot, item->nvn_target,
                                           stages[stage].hash, &draw) : "unsupported image stage";
                if (why) {
                    char note[160];
                    snprintf(note, sizeof note, "fragment image slot=%u bound=%#x: %s",
                             item->slot, record->fragment_image_mask, why);
                    GENERIC_SKIP(note);
                }
                continue;
            }
            if (item->storage) {
                if (!resolve_draw_storage(config, device, record, stage, item->slot, item->binding, &draw))
                    GENERIC_SKIP("general draw: storage buffer slot invalid or not bound");
                continue;
            }
            if (!item->texture) {
                const unsigned long cb = item->cb;
                if (cb == 1 && stages[stage].constants && stages[stage].constants_bytes) {
                    if (draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){
                        item->binding, {stages[stage].constants, stages[stage].constants_bytes}};
                } else if (cb == 0) {
                    if (draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){
                        item->binding, draw_driver_constants(record, stage, driver_constants[stage])};
                } else if (cb == 2 && stage == NVN_SHADER_FRAGMENT && strstr(resources, "imgTexture2D")) {
                    if (draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){
                        item->binding, fragment_handle_table(record, fragment_handles)};
                } else if (cb < 3) {
                    GENERIC_SKIP("general draw: shader reads a driver constant buffer (cb0-cb2)");
                } else {
                    if (cb - 3 >= GENERIC_UNIFORM_SLOTS || draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    const PokopiaLiveDrawSpan span = draw_span(config, device, record->uniforms[stage][cb - 3]);
                    if (!span.data) {
                        TRACE("uniform miss vs=%s fs=%s stage=%u slot=%u bytes=%zu\n", stages[0].hash,
                              stage_count == 2 ? stages[1].hash : "-", (unsigned)stage, (unsigned)cb - 3,
                              record->uniforms[stage][cb - 3].size);
                        GENERIC_SKIP("general draw: uniform buffer not bound");
                    }
                    vertex_uniform[draw.uniform_count] = stage == NVN_SHADER_VERTEX;
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){item->binding, span};
                }
                continue;
            }
            const unsigned slot = item->slot;
            if (draw.texture_count >= POKOPIA_GENERIC_TEXTURES ||
                slot >= (stage == NVN_SHADER_VERTEX ? GENERIC_VERTEX_TEXTURES : TEXTURE_SLOTS))
                GENERIC_SKIP("general draw: too many textures");
            const uint64_t handle = stage == NVN_SHADER_VERTEX ? record->vertex_textures[slot] :
                                                                  fragment_sample_handle(record, &draw, stages[stage].hash, slot);
            PokopiaGenericTexture *texture = &draw.textures[draw.texture_count];
            texture->binding = item->binding;
            if (item->kind == GENERIC_TOKEN_BUFFER) {
                if (!generic_resolve_texel(config, device, record->texture_pool, handle, texture,
                                           &texel_sources[draw.texture_count], execute))
                    GENERIC_SKIP("general draw: texture buffer did not resolve");
            } else if (!handle && stage == NVN_SHADER_FRAGMENT && item->nvn_target == TARGET_2D &&
                       bloom_zero_input(&draw, stages[stage].hash, slot, texture)) {
                /* A deliberately unbound lower mip. */
            } else if (!generic_resolve_texture(config->front, device, record->texture_pool, record->sampler_pool,
                                                handle, item->nvn_target, texture,
                                                &texture_infos[draw.texture_count], execute)) {
                if (execute)
                    trace_texture_miss(stages, stage, record, slot, handle, item->nvn_target, draw.extent);
                GENERIC_SKIP("general draw: texture handle did not resolve to a matching texture");
            }
            texture->shadow = item->kind == GENERIC_TOKEN_SHADOW;
            ++draw.texture_count;
        }
        if (parsed)
            continue;
        for (const char *token = resources; *token;) {
            const size_t length = strcspn(token, " ");
            unsigned slot, binding, kind;
            uint32_t nvn_target;
            if (length > 2 && !strncmp(token, "cb", 2)) {
                char *end;
                const unsigned long cb = strtoul(token + 2, &end, 10);
                if (strncmp(end, "=s0b", 4))
                    GENERIC_SKIP("general draw: unexpected uniform binding");
                binding = (unsigned)strtoul(end + 4, NULL, 10);
                /* NVN uniform slot n is hardware c[n + 3]; c[0..2] are driver constants.
                 * R66: c[1] holds the shader's own embedded constants. */
                if (cb == 1 && stages[stage].constants && stages[stage].constants_bytes) {
                    if (draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){
                        binding, {stages[stage].constants, stages[stage].constants_bytes}};
                } else if (cb == 0) {
                    if (draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){
                        binding, draw_driver_constants(record, stage, driver_constants[stage])};
                } else if (cb == 2 && stage == NVN_SHADER_FRAGMENT && strstr(resources, "imgTexture2D")) {
                    if (draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){
                        binding, fragment_handle_table(record, fragment_handles)};
                } else if (cb < 3) {
                    {
                        char note[160];
                        snprintf(note, sizeof note, "general draw: stage%u %s reads driver cb%lu [%s]", stage,
                                 stages[stage].hash ? stages[stage].hash : "?", cb, resources);
                        note_skip_detail(note);
                    }
                    GENERIC_SKIP("general draw: shader reads a driver constant buffer (cb0-cb2)");
                } else {
                    if (cb - 3 >= GENERIC_UNIFORM_SLOTS || draw.uniform_count >= POKOPIA_GENERIC_UNIFORMS)
                        GENERIC_SKIP("general draw: uniform slot out of range");
                    const PokopiaLiveDrawSpan span = draw_span(config, device, record->uniforms[stage][cb - 3]);
                    if (!span.data) {
                        TRACE("uniform miss vs=%s fs=%s stage=%u slot=%u bytes=%zu\n", stages[0].hash,
                              stage_count == 2 ? stages[1].hash : "-", (unsigned)stage, (unsigned)cb - 3,
                              record->uniforms[stage][cb - 3].size);
                        GENERIC_SKIP("general draw: uniform buffer not bound");
                    }
                    vertex_uniform[draw.uniform_count] = stage == NVN_SHADER_VERTEX;
                    draw.uniforms[draw.uniform_count++] = (PokopiaGenericUniform){binding, span};
                }
            } else if (length > 3 && !strncmp(token, "tex", 3)) {
                if (!generic_texture_token(token, length, &slot, &binding, &nvn_target, &kind)) {
                    if (execute) {
                        char note[160];
                        snprintf(note, sizeof note, "general draw: texture token %.*s", (int)(length > 100 ? 100 : length),
                                 token);
                        note_skip_detail(note);
                    }
                    GENERIC_SKIP("general draw: texture kind not supported yet (shadow, buffer or bindless)");
                }
                if (draw.texture_count >= POKOPIA_GENERIC_TEXTURES ||
                    slot >= (stage == NVN_SHADER_VERTEX ? GENERIC_VERTEX_TEXTURES : TEXTURE_SLOTS))
                    GENERIC_SKIP("general draw: too many textures");
                const uint64_t handle = stage == NVN_SHADER_VERTEX ? record->vertex_textures[slot] :
                                                                      fragment_sample_handle(record, &draw, stages[stage].hash, slot);
                PokopiaGenericTexture *texture = &draw.textures[draw.texture_count];
                texture->binding = binding;
                if (kind == GENERIC_TOKEN_BUFFER) {
                    if (!generic_resolve_texel(config, device, record->texture_pool, handle, texture,
                                               &texel_sources[draw.texture_count], execute))
                        GENERIC_SKIP("general draw: texture buffer did not resolve");
                } else if (!handle && stage == NVN_SHADER_FRAGMENT && nvn_target == TARGET_2D &&
                           bloom_zero_input(&draw, stages[stage].hash, slot, texture)) {
                    /* A deliberately unbound lower mip. */
                } else if (!generic_resolve_texture(config->front, device, record->texture_pool, record->sampler_pool,
                                                    handle, nvn_target, texture,
                                                    &texture_infos[draw.texture_count], execute)) {
                    if (execute)
                        trace_texture_miss(stages, stage, record, slot, handle, nvn_target, draw.extent);
                    GENERIC_SKIP("general draw: texture handle did not resolve to a matching texture");
                }
                texture->shadow = kind == GENERIC_TOKEN_SHADOW;
                ++draw.texture_count;
            } else if (length > 3 && !strncmp(token, "img", 3)) {
                if (stage != NVN_SHADER_FRAGMENT || !fragment_image_token(token, length, &slot, &nvn_target))
                    GENERIC_SKIP("general draw: unsupported image token");
                const char *why = resolve_fragment_image(config, device, record, slot, nvn_target, stages[stage].hash, &draw);
                if (why)
                    GENERIC_SKIP(why);
            } else if (length > 3 && !strncmp(token, "sb[", 3)) {
                if (!storage_token(token, length, &slot, &binding) ||
                    !resolve_draw_storage(config, device, record, stage, slot, binding, &draw))
                    GENERIC_SKIP("general draw: storage buffer slot invalid or not bound");
            } else if (length) {
                GENERIC_SKIP("general draw: unsupported resource or storage image");
            }
            token += length;
            if (*token)
                ++token;
        }
    }

    /* Vertex input: one binding per stream the enabled attributes read, in first-use order. */
    if (record->attribute_count > GENERIC_ATTRIBUTE_SLOTS ||
        record->attribute_count > POKOPIA_GENERIC_ATTRIBUTES || record->nvn_topology > 6)
        GENERIC_SKIP("general draw: invalid vertex metadata");
    for (unsigned i = 0; i < record->attribute_count; ++i) {
        const NvnFrontVertexAttribInfo *attribute = &record->attributes[i];
        if (!attribute->enabled)
            continue;
        const VkFormat format = nvn_guest_texture_vk_format(attribute->format);
        if (format == VK_FORMAT_UNDEFINED)
            GENERIC_SKIP("general draw: vertex attribute format not mapped");
        uint32_t index = 0;
        if (attribute->stream >= GENERIC_STREAM_SLOTS || attribute->stream >= POKOPIA_GENERIC_STREAMS)
            GENERIC_SKIP("general draw: bad vertex stream index");
        while (index < draw.binding_count && draw.bindings[index].binding != attribute->stream)
            ++index;
        if (index == draw.binding_count) {
            const PokopiaLiveDrawSpan span = draw_span(config, device, record->streams[attribute->stream]);
            if (!span.data || span.bytes > 16u * 1024 * 1024)
                GENERIC_SKIP("general draw: vertex stream not bound or too large");
            draw.bindings[draw.binding_count] = (VkVertexInputBindingDescription){
                attribute->stream, record->stream_info[attribute->stream].stride & 0xfff,
                record->stream_info[attribute->stream].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE :
                                                                 VK_VERTEX_INPUT_RATE_VERTEX};
            draw.streams[draw.binding_count++] = span;
        }
        draw.attributes[draw.attribute_count++] = (VkVertexInputAttributeDescription){
            i, attribute->stream, format, attribute->offset};
    }
    if (record->indirect) {
        draw.indirect = draw_span(config, device,
            (BufferRange){record->indirect, sizeof(VkDrawIndexedIndirectCommand)});
        if (!draw.indirect.data)
            GENERIC_SKIP("general draw: indirect command outside the active pool");
    }
    if (record->index_size) {
        draw.indices = draw_span(config, device, record->index);
        if (!draw.indices.data)
            GENERIC_SKIP("general draw: index buffer not bound");
    }

    static const VkPrimitiveTopology topologies[] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
    };
    const PokopiaLiveDraw *state = &record->state;
    draw.topology = topologies[record->nvn_topology];
    draw.index_type = record->index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    draw.viewport = state->viewport;
    draw.alpha_to_coverage = record->alpha_to_coverage && stage_count == 2;
    draw.scissor = clip_draw_scissor(state->scissor, draw.extent);
    if (!isfinite(draw.viewport.x) || !isfinite(draw.viewport.y) || !isfinite(draw.viewport.width) ||
        !isfinite(draw.viewport.height) || !isfinite(draw.viewport.minDepth) || !isfinite(draw.viewport.maxDepth))
        GENERIC_SKIP("general draw: nonfinite viewport");
    /* Render resolution: the SSAO apply pass (821538a4398f85a7/90107dd3342336c6)
     * places its quad, given in target pixels, with screen constants made for
     * 1920x1080 (2/w, -2/h, -1, 1 in its first vertex constants) while it draws
     * a render-size target: at 1440p the quad grew 1.33x and spread the AO
     * mask's player cut-out over the floor as a dark copy of the player, with
     * doubled edges elsewhere. Such constants on a draw whose viewport covers a
     * whole target of another size take that size (none change at 1080p). */
    float screen_constants[POKOPIA_GENERIC_UNIFORMS][4];
    {
        const PokopiaVkTexture *sized = !has_color ? draw.depth_target :
                                         first ? draw.more_targets[first - 1] : draw.target;
        const float vw = draw.viewport.width;
        const float vh = draw.viewport.height < 0 ? -draw.viewport.height : draw.viewport.height;
        const bool full = sized && draw.viewport.x == 0 && vw == (float)sized->extent.width &&
                          vh == (float)sized->extent.height && (vw != 1920.0f || vh != 1080.0f);
        for (uint32_t u = 0; full && u < draw.uniform_count; ++u) {
            const float *f = draw.uniforms[u].data.data;
            if (!vertex_uniform[u] || !f || draw.uniforms[u].data.bytes < sizeof screen_constants[u])
                continue;
            if (fabsf(f[0] - 2.0f / 1920.0f) > 1e-7f || fabsf(f[1] + 2.0f / 1080.0f) > 1e-7f || f[2] != -1.0f ||
                f[3] != 1.0f)
                continue;
            screen_constants[u][0] = 2.0f / vw;
            screen_constants[u][1] = -2.0f / vh;
            screen_constants[u][2] = -1.0f;
            screen_constants[u][3] = 1.0f;
            if (draw.uniforms[u].data.bytes == sizeof screen_constants[u])
                draw.uniforms[u].data.data = screen_constants[u];
            else
                patched_uniform(&draw.uniforms[u], u, screen_constants[u]);
        }
    }
    draw.cull_mode = (VkCullModeFlags)(record->cull & 3); /* NVN Face NONE/FRONT/BACK/FRONT_AND_BACK */
    draw.front_face = state->front_face;
    draw.color_write_mask = state->color_write_mask;
    /* NVN enables blending per slot. Ignore empty attachments even if the
     * previous pass left a blend bit set there. In particular, a depth-only
     * draw has no fragment stage and never needs to resolve blend factors. */
    for (unsigned i = 0; i < draw.color_count; ++i) {
        if (!(draw.blend_mask & (1u << i)) || !(i ? draw.more_targets[i - 1] : draw.target))
            continue;
        const NvnFrontBlendInfo b = i && record->more_blends[i - 1].target == i ?
            expand_pass_blend(record->more_blends[i - 1]) : state->blend;
        PokopiaGenericBlend *out = &draw.blends[i];
        if (b.advanced_mode || !generic_blend_factor(b.src_rgb, &out->src_rgb) ||
            !generic_blend_factor(b.dst_rgb, &out->dst_rgb) || !generic_blend_factor(b.src_alpha, &out->src_alpha) ||
            !generic_blend_factor(b.dst_alpha, &out->dst_alpha) || !generic_blend_op(b.rgb_equation, &out->rgb_op) ||
            !generic_blend_op(b.alpha_equation, &out->alpha_op)) {
            if (execute && (replay_diagnostic(DIAG_BLEND, stages[1].hash, i) || tracing))
                fprintf(tracing ? nvn_replay_trace_log : nvn_replay_error_log,
                        "NVN blend miss fs=%s rt=%ux%u target=%u factors=%u/%u/%u/%u eq=%u/%u advanced=%u mask=%#x\n",
                        stages[1].hash ? stages[1].hash : "-", draw.extent.width, draw.extent.height, i,
                        b.src_rgb, b.dst_rgb, b.src_alpha, b.dst_alpha, b.rgb_equation, b.alpha_equation,
                        b.advanced_mode, draw.blend_mask);
            GENERIC_SKIP("general draw: blend mode not mapped");
        }
        draw.blend_enable = true;
    }
    draw.depth_test = state->depth_test;
    draw.depth_write = state->depth_write;
    /* NVN DepthFunc: NEVER 1 ... ALWAYS 8; Vulkan counts from 0. */
    draw.depth_compare = record->depth_func >= 1 && record->depth_func <= 8 ?
        (VkCompareOp)(record->depth_func - 1) : VK_COMPARE_OP_ALWAYS;
    const PokopiaVkTexture *depth_texture = draw.depth_target;
    draw.stencil_test = state->stencil_test && depth_texture && (depth_texture->aspects & VK_IMAGE_ASPECT_STENCIL_BIT);
    draw.stencil[0] = state->stencil[0];
    draw.stencil[1] = state->stencil[1];
    draw.depth_bias = record->depth_bias && record->depth_target;
    draw.depth_bias_factor = record->depth_bias_values[0];
    draw.depth_bias_units = record->depth_bias_values[1];
    draw.vertex_count = state->vertex_count;
    draw.first_vertex = state->first_vertex;
    draw.index_count = state->index_count;
    draw.base_vertex = state->base_vertex;
    draw.instance_count = state->instance_count ? state->instance_count : 1;
    draw.first_instance = state->first_instance;
    if (!execute)
        return NVN_FRONT_HANDLED;

    /* R74: per-vertex streams are usually slices of one large vertex pool;
     * copying the whole bound range cost ~1.8 MB per draw (14.6 GB per 5 s in
     * the intro). Copy only the vertices this draw reads, found from its
     * indices (primitive-restart values excluded), and shift the base vertex. */
    bool in_place = true;
    for (uint32_t i = 0; i < draw.binding_count && in_place; ++i)
        in_place = draw.bindings[i].inputRate != VK_VERTEX_INPUT_RATE_VERTEX ||
                   pokopia_live_generic_direct(draw.streams[i].data, draw.streams[i].bytes);
    if (!in_place && !record->indirect) {
        int64_t lo = INT64_MAX, hi = -1;
        if (draw.index_count && draw.indices.data) {
            const bool wide = draw.index_type == VK_INDEX_TYPE_UINT32;
            const size_t count = draw.indices.bytes / (wide ? 4 : 2);
            uint32_t min = UINT32_MAX, max = 0;
            if (wide) {
                const uint32_t *index = draw.indices.data;
                for (size_t i = 0; i < count; ++i)
                    if (index[i] != UINT32_MAX) {
                        min = index[i] < min ? index[i] : min;
                        max = index[i] > max ? index[i] : max;
                    }
            } else {
                const uint16_t *index = draw.indices.data;
                for (size_t i = 0; i < count; ++i)
                    if (index[i] != UINT16_MAX) {
                        min = index[i] < min ? index[i] : min;
                        max = index[i] > max ? index[i] : max;
                    }
            }
            if (min <= max) {
                lo = (int64_t)min + draw.base_vertex;
                hi = (int64_t)max + draw.base_vertex;
            }
        } else if (!draw.index_count && draw.vertex_count) {
            lo = draw.first_vertex;
            hi = (int64_t)draw.first_vertex + draw.vertex_count - 1;
        }
        bool sliced = false, sliceable = lo >= 0 && hi >= lo;
        for (uint32_t i = 0; i < draw.binding_count && sliceable; ++i)
            if (draw.bindings[i].inputRate == VK_VERTEX_INPUT_RATE_VERTEX && draw.bindings[i].stride &&
                (uint64_t)lo * draw.bindings[i].stride >= draw.streams[i].bytes)
                sliceable = false; /* all per-vertex streams shift together, or none */
        if (sliceable)
            for (uint32_t i = 0; i < draw.binding_count; ++i) {
                const uint32_t stride = draw.bindings[i].stride;
                if (draw.bindings[i].inputRate != VK_VERTEX_INPUT_RATE_VERTEX || !stride ||
                    (uint64_t)lo * stride >= draw.streams[i].bytes)
                    continue;
                const size_t start = (size_t)lo * stride;
                size_t bytes = (size_t)(hi - lo + 1) * stride;
                if (bytes > draw.streams[i].bytes - start)
                    bytes = draw.streams[i].bytes - start;
                draw.streams[i] = (PokopiaLiveDrawSpan){(const uint8_t *)draw.streams[i].data + start, bytes};
                sliced = true;
            }
        if (sliced) {
            if (draw.index_count)
                draw.base_vertex -= (int32_t)lo;
            else
                draw.first_vertex -= (uint32_t)lo;
        }
    }

    for (uint32_t i = 0; i < draw.texture_count; ++i) {
        draw.textures[i].texel_data = NULL;
        PokopiaVkTexel *texel = draw.textures[i].texel;
        if (!texel)
            continue;
        const PokopiaLiveDrawSpan bytes = draw_span(config, device, (BufferRange){texel_sources[i], texel->bytes});
        /* Read in place over the imported guest heap (debug flags bit 23: copy, as before 1.3.1) */
        if (bytes.data && !(pokopia_debug_flags & (1u << 23)) &&
            pokopia_live_generic_texel_direct(bytes.data, texel->bytes)) {
            draw.textures[i].texel_data = bytes.data;
            continue;
        }
        if (texel->refresh_epoch == texel_epoch)
            continue;
        if (!bytes.data || pokopia_vk_texel_refresh(texel, bytes.data, texel->bytes) != VK_SUCCESS)
            GENERIC_SKIP("general draw: texture buffer refresh failed");
        texel->refresh_epoch = texel_epoch;
    }

    if (record->feedback[0].address) {
        if (stage_count != 1 || !config->write_guest || draw.storage_count || draw.texture_count)
            GENERIC_SKIP("feedback: unexpected resources");
        for (unsigned i = 0; i < 3; ++i) {
            const BufferRange range = record->feedback[i];
            const PokopiaLiveDrawSpan dest = draw_span(config, device, range);
            if (!dest.data || config->write_guest(config->opaque, range.address, range.size) != dest.data)
                GENERIC_SKIP("feedback: output outside writable pool");
            /* Only uniforms referenced by this shader are inputs. Old inherited slots may alias recycled memory. */
            for (unsigned u = 0; u < draw.uniform_count; ++u) {
                const PokopiaLiveDrawSpan uniform = draw.uniforms[u].data;
                if (uniform.bytes && feedback_overlaps((BufferRange){(uintptr_t)dest.data, dest.bytes},
                                                      (BufferRange){(uintptr_t)uniform.data, uniform.bytes}))
                    GENERIC_SKIP("feedback: output overlaps uniform");
            }
            draw.feedback[i] = dest;
        }
    }

    PokopiaVkProgramModule modules[2] = {0};
    PokopiaLiveDrawShader *shaders[] = {&draw.vertex_shader, &draw.fragment_shader};
    bool ready = true;
    for (unsigned stage = 0; stage < stage_count && ready; ++stage) {
        ready = draw.feedback[0].data ? pokopia_vk_program_acquire_feedback(programs[stage], &modules[stage]) :
                                        pokopia_vk_program_acquire_module(programs[stage], stage,
                                                                          stage ? modules[0].varyings : UINT64_MAX,
                                                                          &modules[stage]);
        if (ready) {
            shaders[stage]->module = modules[stage].module;
            shaders[stage]->entry = modules[stage].entry;
            shaders[stage]->hash = stages[stage].hash;
        }
    }
    if (tracing) {
        TRACE("draw start vs=%s fs=%s ready=%d buffers=%u textures=%u\n",
              stages[0].hash ? stages[0].hash : "-", stages[1].hash ? stages[1].hash : "-",
              ready, draw.binding_count, draw.texture_count);
    }
    if (draw.fragment_image)
        select_storage_output(&draw);
    uint8_t *mesh = NULL;
    PokopiaGenericDraw expanded;
    const bool drawn = ready && expand_particle_mesh(&draw, &expanded, &mesh, modules[0].expandable_particle) &&
                       config->draw_generic(config->opaque, mesh ? &expanded : &draw);
    free(mesh);
    if (draw.feedback[0].data) {
        static unsigned reported;
        if (nvn_replay_error_log && reported < 8) {
            ++reported;
            fprintf(nvn_replay_error_log, "XFB replay vs=%s count=%u ready=%d submitted=%d\n",
                    stages[0].hash, draw.vertex_count, ready, drawn);
        }
        if (drawn)
            ++texel_epoch;
    }
    if (record->indirect && nvn_replay_error_log) {
        static unsigned submitted, failed;
        unsigned n = drawn ? ++submitted : ++failed;
        if (n <= 3 || !(n % 65536))
            fprintf(nvn_replay_error_log, "NVN indexed indirect %s n=%u vs=%s fs=%s\n",
                    drawn ? "submitted" : "failed", n, stages[0].hash ? stages[0].hash : "-",
                    stage_count > 1 && stages[1].hash ? stages[1].hash : "-");
    }
    if (drawn && !draw.feedback[0].data && trace_xfb_ranges())
        probe_xfb_consumer(replay, device, record, &draw, stages[0].hash);
    if (drawn && draw.storage_count)
        ++texel_epoch; /* a vertex shader may have produced a later texel buffer */
    if (drawn && draw.depth_target && draw.depth_write && draw.extent.width >= 1024 && draw.extent.height >= 576)
        __atomic_fetch_add(&nvn_replay_world_draws, 1, __ATOMIC_RELAXED);
    if (tracing) {
        fprintf(nvn_replay_trace_log, "draw %s/%s %s n=%u inst=%u vp=%.0f,%.0f,%.0fx%.0f dt=%d dw=%d cmp=%d blend=%d mask=%#x bias=%d",
                stages[0].hash ? stages[0].hash : "-", stage_count > 1 && stages[1].hash ? stages[1].hash : "-",
                drawn ? "ok" : "FAIL", draw.index_count ? draw.index_count : draw.vertex_count, draw.instance_count,
                (double)draw.viewport.x, (double)draw.viewport.y, (double)draw.viewport.width,
                (double)draw.viewport.height, draw.depth_test, draw.depth_write, (int)draw.depth_compare,
                draw.blend_enable, (unsigned)draw.color_write_mask, draw.depth_bias);
        trace_texture("rt", draw.target);
        if (draw.target)
            fprintf(nvn_replay_trace_log, "@L%uA%u", draw.color_levels[0], draw.color_layers[0]);
        for (uint32_t i = 1; i < draw.color_count; ++i)
            trace_texture("rt+", draw.more_targets[i - 1]);
        trace_texture("ds", draw.depth_target);
        if (draw.depth_target)
            fprintf(nvn_replay_trace_log, "@L%uA%u", draw.depth_level, draw.depth_layer);
        for (uint32_t i = 0; i < draw.texture_count; ++i) {
            char label[16];
            snprintf(label, sizeof label, "t%u%s%s%s", draw.textures[i].binding, draw.textures[i].shadow ? "S" : "",
                     draw.textures[i].texel ? "B" : "", draw.textures[i].as_array ? "A" : "");
            trace_texture(label, draw.textures[i].texture);
            if (!draw.textures[i].texel) {
                const NvnFrontSamplerInfo *s = &draw.textures[i].sampler;
                fprintf(nvn_replay_trace_log, "/s%u%u%sa%g", s->min_filter, s->mag_filter, s->compare_mode ? "c" : "",
                        (double)s->max_anisotropy);
            }
            if (draw.textures[i].texel)
                fprintf(nvn_replay_trace_log, "/v%d:%zu%s", (int)draw.textures[i].texel->format,
                        draw.textures[i].texel->bytes, draw.textures[i].texel_data ? "d" : "");
        }
        fputc('\n', nvn_replay_trace_log);
    }
    bool dump_width_ok = !nvn_replay_dump_width;
    const void *dump_texture = NULL;
    for (uint32_t i = 0; i < draw.texture_count && !dump_width_ok; ++i) {
        dump_width_ok = draw.textures[i].texture && draw.textures[i].texture->extent.width == nvn_replay_dump_width &&
                        (!nvn_replay_dump_height || draw.textures[i].texture->extent.height == nvn_replay_dump_height);
        if (dump_width_ok)
            dump_texture = draw.textures[i].texture;
    }
    {
        /* R96: the title screen is up while its logo texture is drawn. */
        extern void *volatile pokopia_title_texture;
        extern volatile int pokopia_title_drawn;
        void *const title = pokopia_title_texture;
        for (uint32_t i = 0; title && drawn && i < draw.texture_count; ++i)
            if (draw.textures[i].texture == title)
                pokopia_title_drawn = 1;
    }
    const bool dump_shader = (stages[0].hash && !strcmp(stages[0].hash, nvn_replay_dump_hash)) ||
                             (stage_count > 1 && stages[1].hash && !strcmp(stages[1].hash, nvn_replay_dump_hash));
    if (drawn && nvn_replay_dump_pending && dump_width_ok && dump_shader && nvn_replay_dump_skip) {
        bool seen = false;
        for (unsigned i = 0; i < nvn_replay_dump_seen_count && i < 16; ++i)
            seen |= dump_seen[i] == dump_texture;
        if (!seen && nvn_replay_dump_seen_count < 16)
            dump_seen[nvn_replay_dump_seen_count++] = dump_texture;
        if (seen || nvn_replay_dump_seen_count <= nvn_replay_dump_skip)
            dump_width_ok = false;
    }
    if (drawn && nvn_replay_dump_pending && dump_width_ok && dump_shader) {
        nvn_replay_dump_pending = 0;
        PokopiaVkAdapter *adapter = config->opaque;
        char path[256];
        for (uint32_t i = 0; i < draw.color_count; ++i) {
            PokopiaVkTexture *color = i ? draw.more_targets[i - 1] : draw.target;
            if (!color)
                continue;
            snprintf(path, sizeof path, "/data/pokemon-za/debug/dump-%s-rt%u.bin", nvn_replay_dump_hash, i);
            const VkResult dumped = pokopia_vk_texture_dump(adapter, color, draw.color_levels[i], draw.color_layers[i], path);
            TRACE("dump rt%u result=%d\n", i, (int)dumped);
        }
        if (draw.depth_target) {
            snprintf(path, sizeof path, "/data/pokemon-za/debug/dump-%s-ds.bin", nvn_replay_dump_hash);
            pokopia_vk_texture_dump(adapter, draw.depth_target, draw.depth_level, draw.depth_layer, path);
        }
        for (uint32_t i = 0; i < draw.texture_count; ++i) {
            snprintf(path, sizeof path, "/data/pokemon-za/debug/dump-%s-t%u.bin", nvn_replay_dump_hash,
                     draw.textures[i].binding);
            if (draw.textures[i].texel) { /* texture buffers: their raw bytes */
                const PokopiaVkTexel *texel = draw.textures[i].texel;
                const void *bytes = draw.textures[i].texel_data ? draw.textures[i].texel_data : texel->mapped;
                FILE *raw = bytes ? fopen(path, "wb") : NULL;
                if (raw) {
                    fwrite(bytes, 1, texel->bytes, raw);
                    fclose(raw);
                }
                continue;
            }
            pokopia_vk_texture_dump(adapter, draw.textures[i].texture, 0, 0, path);
        }
        for (uint32_t i = 0; i < draw.uniform_count; ++i) { /* uniform buffers, raw, by binding */
            snprintf(path, sizeof path, "/data/pokemon-za/debug/dump-%s-ub%u-%s.bin", nvn_replay_dump_hash,
                     draw.uniforms[i].binding, vertex_uniform[i] ? "vs" : "fs");
            FILE *raw = draw.uniforms[i].data.data ? fopen(path, "wb") : NULL;
            if (raw) {
                fwrite(draw.uniforms[i].data.data, 1, draw.uniforms[i].data.bytes, raw);
                fclose(raw);
            }
        }
        for (uint32_t i = 0; i < draw.binding_count; ++i) { /* vertex streams, raw */
            snprintf(path, sizeof path, "/data/pokemon-za/debug/dump-%s-vs%u-stride%u.bin", nvn_replay_dump_hash, i,
                     draw.bindings[i].stride);
            FILE *raw = draw.streams[i].data ? fopen(path, "wb") : NULL;
            if (raw) {
                fwrite(draw.streams[i].data, 1, draw.streams[i].bytes, raw);
                fclose(raw);
            }
        }
        if (nvn_replay_trace_log) {
            fprintf(nvn_replay_trace_log, "#### dumped after %s\n", nvn_replay_dump_hash);
            fflush(nvn_replay_trace_log);
        }
    }
    for (unsigned stage = 0; stage < stage_count; ++stage)
        pokopia_vk_program_release_module(programs[stage], &modules[stage]);
    if (!ready)
        GENERIC_SKIP("general draw: shader module unavailable");
    return drawn ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
#undef GENERIC_SKIP
}

static NvnFrontReplyKind run_draw(NvnReplay *replay, uint64_t device, const Draw *record, bool execute)
{
    /* R78: the general path's check pass always succeeds (it skips what it
     * cannot draw), so the game's thread no longer resolves every draw twice. */
    if (record->generic)
        return execute ? run_draw_generic(replay, device, record, execute) : NVN_FRONT_HANDLED;
    const NvnReplayConfig *config = &replay->config;
    NvnFrontTextureInfo target;
    if (record->target &&
        (!get_color_target(replay, device, record->target, &target) || target.native != record->state.target))
        return NVN_FRONT_INVALID_GUEST;
    if (record->depth_target &&
        (!get_depth_target(replay, device, record->depth_target, &target) || target.native != record->state.depth_target))
        return NVN_FRONT_INVALID_GUEST;
    PokopiaLiveDraw draw = record->state;
    NvnFrontTextureInfo sample_info[POKOPIA_LIVE_DRAW_SAMPLE_COUNT];
    PokopiaLiveDrawShader *shaders[] = {&draw.vertex_shader, &draw.fragment_shader};
    PokopiaLiveDrawSpan *uniforms[] = {&draw.vertex_uniform, &draw.fragment_uniform};
    const unsigned stage_count = record->target ? 2 : 1;
    const PokopiaVkProgram *programs[2] = {0};
    PokopiaVkProgramStage stages[2] = {0};
    /* R50: anything this bridge cannot translate skips the draw. */
    /* R62: what the pinned path cannot draw goes to the general path. */
#define SKIP_DRAW() do { return run_draw_generic(replay, device, record, execute); } while (0)
    for (unsigned stage = 0; stage < stage_count; ++stage) {
        NvnFrontProgramInfo program;
        if (!require_program_stage(config->front, device, record->program[stage], stage, &program, &stages[stage]))
            SKIP_DRAW();
        programs[stage] = program.native;
    }
    for (unsigned stage = 0; stage < stage_count; ++stage) {
        const PokopiaVkProgramStage info = stages[stage];
        if (!supported_graphics_shader(stage, info.hash)) {
            note_skipped_shader(stage, info.hash);
            SKIP_DRAW();
        }
        shaders[stage]->hash = info.hash;
        DrawAbi abi;
        if (!draw_abi(info.resources, stage, &abi))
            SKIP_DRAW();
        if (abi.uniform0) {
            *uniforms[stage] = draw_span(config, device, record->uniform[stage]);
            if (!uniforms[stage]->data)
                return NVN_FRONT_INVALID_GUEST;
        }
        for (unsigned sample = 0; sample < POKOPIA_LIVE_DRAW_SAMPLE_COUNT; ++sample) {
            const int slot = abi.fragment_slots[sample];
            if (slot >= 0 &&
                !resolve_fragment_sample(config->front, device, record, (unsigned)slot,
                                         &draw.fragment_samples[sample], &sample_info[sample]))
                SKIP_DRAW();
        }
    }
#undef SKIP_DRAW
    draw.vertices = draw_span(config, device, record->vertex);
    if (!draw.vertices.data)
        return NVN_FRONT_INVALID_GUEST;
    if (draw.index_count) {
        draw.indices = draw_span(config, device, record->index);
        if (!draw.indices.data)
            return NVN_FRONT_INVALID_GUEST;
    }
    if (!execute)
        return NVN_FRONT_HANDLED;

    PokopiaVkProgramModule modules[2] = {0};
    NvnFrontReplyKind result = NVN_FRONT_BOUNDARY;
    for (unsigned stage = 0; stage < stage_count; ++stage) {
        if (!pokopia_vk_program_acquire_module(programs[stage], stage, stage ? modules[0].varyings : UINT64_MAX,
                                               &modules[stage]))
            goto done;
        shaders[stage]->module = modules[stage].module;
        shaders[stage]->entry = modules[stage].entry;
    }
    nvn_replay_draw_unsupported = false;
    if (config->draw(config->opaque, &draw))
        result = NVN_FRONT_HANDLED;

done:
    for (unsigned stage = 0; stage < stage_count; ++stage)
        pokopia_vk_program_release_module(programs[stage], &modules[stage]);
    if (result == NVN_FRONT_HANDLED && nvn_replay_draw_unsupported) {
        /* R62: the pinned draw reported an unsupported shape and changed nothing. */
        nvn_replay_draw_unsupported = false;
        return run_draw_generic(replay, device, record, execute);
    }
    return result;
}

static void *get_sync(const NvnReplayConfig *config, uint64_t device, uint64_t address)
{
    void *native;
    if (!nvn_front_get_sync(config->front, address, &native))
        return NULL;
    uint64_t owner;
    const void *field = config->read_guest(config->opaque, address, sizeof owner);
    if (!field)
        return NULL;
    memcpy(&owner, field, sizeof owner);
    return owner == device ? native : NULL;
}

static NvnFrontReplyKind record_sync(NvnReplay *replay, const uint64_t x[32], bool wait)
{
    Recording *r = *find_recording(replay, x[0]);
    if (!r)
        return NVN_FRONT_INVALID_GUEST;
    void *sync = get_sync(&replay->config, r->device, x[1]);
    if (!sync)
        return NVN_FRONT_INVALID_GUEST;
    /* The replay signals a fence once all earlier work is done. That also satisfies the world-space condition (1), only
     * later; unknown flag bits are ignored. Pokopia stopped here after long play. */
    if (!wait && (uint32_t)x[2] > 1)
        return NVN_FRONT_BOUNDARY;
    if (!wait && (uint32_t)x[2])
        note_skip("FenceSync world-space condition signalled at full completion");
    if (!wait && (uint32_t)x[3] > 1)
        note_skip("FenceSync unknown flag bits ignored");
    Operation operation = {.kind = OP_SYNC, .data.sync = {x[1], sync, wait}};
    return append_metered(replay, r, &operation, 0, 16);
}

static bool resolve_compute_texel(const NvnReplayConfig *config, uint64_t device, uint64_t pool,
                                  uint64_t handle, size_t expected, PokopiaVkTexel **texel, const void **source)
{
    enum { TEXTURE_BUFFER = 0xa };
    NvnFrontDescriptorPoolInfo descriptor_pool;
    NvnFrontTextureDescriptorInfo descriptor;
    if (!nvn_front_get_descriptor_pool(config->front, pool, false, &descriptor_pool) ||
        descriptor_pool.device != device ||
        !nvn_front_get_texture_descriptor(config->front, pool, (uint32_t)handle & 0xfffff, &descriptor) ||
        descriptor.image || !descriptor.texture.native)
        return false;

    const NvnFrontTextureCreateInfo *info = &descriptor.texture.create_info;
    if (info->config.device != device || info->config.target != TEXTURE_BUFFER ||
        info->storage_size != expected)
        return false;
    if (!resolve_sampled_view(&descriptor, NULL, NULL))
        return false;
    PokopiaVkTexture *texture = descriptor.texture.native;
    if (!texture->texel.device || texture->texel.format != VK_FORMAT_R32G32B32A32_SFLOAT ||
        texture->texel.bytes != expected)
        return false;
    const PokopiaLiveDrawSpan bytes = draw_span(config, device, (BufferRange){info->storage_address, expected});
    if (!bytes.data)
        return false;
    *texel = &texture->texel;
    *source = bytes.data;
    return true;
}

/* The game's 52 particle simulations share one layout: emitter parameters in uniform buffer 6, the depth to collide
 * with in texture 4 and its companion in texture 28. All of them read texture 4 only behind bit 1 of parameter word 23. */
static bool inactive_particle_depth(bool particles, PokopiaLiveDrawSpan params)
{
    if (!particles || !params.data || params.bytes < 24 * sizeof(uint32_t))
        return false;
    uint32_t flags;
    memcpy(&flags, (const uint8_t *)params.data + 23 * sizeof flags, sizeof flags);
    return !(flags & 2u);
}

/* R73: a compute shader's resources are found through c[0], which the NVN
 * driver packs per shader: uniform-buffer descriptors (16 bytes) from 0x10 up
 * to the highest uniform slot used, then storage buffers (16 bytes), texture
 * handles (8 bytes) and image handles (8 bytes), each region sized by the
 * highest slot the shader uses. This reproduces the two pinned layouts and
 * places every token of the shaders the intro dispatches. c[0] itself is
 * rebuilt from the bound state for shaders that read it as a uniform. */
static NvnFrontReplyKind run_compute_generic(NvnReplay *replay, uint64_t device, const ComputeDispatch *record,
                                             const NvnFrontProgramInfo *program, const PokopiaVkProgramStage *stage,
                                             bool execute)
{
    const NvnReplayConfig *config = &replay->config;
    const char *hash = stage->hash ? stage->hash : "-";
#define COMPUTE_SKIP(why) do { if (execute) { ++skip_counts[SKIP_RUN]; note_skip(why); \
                                              note_skipped_shader(NVN_SHADER_COMPUTE, stage->hash); \
                                              TRACE("dispatch %s SKIP %s\n", hash, why); } \
                               return NVN_FRONT_HANDLED; } while (0)
    if (!config->compute_generic || !stage->resources)
        COMPUTE_SKIP("general compute: unavailable");
    enum { MAX_TOKENS = 24 };
    struct { char kind; unsigned offset, binding, cb; uint32_t target; } tokens[MAX_TOKENS];
    unsigned token_count = 0;
    int max_ubo_slot = -1;
    unsigned max_ssbo = 0, max_tex = 0, max_byte = 0;
    bool any_ssbo = false, any_tex = false, nvn1 = false;
    for (const char *token = stage->resources; *token;) {
        const size_t length = strcspn(token, " ");
        if (length) {
            if (token_count == MAX_TOKENS)
                COMPUTE_SKIP("general compute: too many resources");
            char text[96];
            snprintf(text, sizeof text, "%.*s", (int)(length < 95 ? length : 95), token);
            unsigned a, b;
            char type[48];
            if (sscanf(text, "cb%u=s0b%u", &a, &b) == 2) {
                tokens[token_count++] = (typeof(tokens[0])){'u', 0, b, a, 0};
                if (a >= 3 && (int)(a - 3) > max_ubo_slot)
                    max_ubo_slot = (int)(a - 3);
            } else if (storage_token(token, length, &a, &b)) {
                /* The compact NVN2 storage table ends before Maxwell's uniform table. */
                nvn1 |= a >= NVN1_COMPUTE_UB;
                tokens[token_count++] = (typeof(tokens[0])){'s', a * 4, b, 0, 0};
                any_ssbo = true;
                if (a * 4 > max_ssbo)
                    max_ssbo = a * 4;
            } else if (!strncmp(text, "tex", 3) && strstr(text, "[c-1:")) {
                unsigned kind;
                uint32_t target;
                if (!generic_texture_token(token, length, &a, &b, &target, &kind) || kind == GENERIC_TOKEN_SHADOW)
                    COMPUTE_SKIP("general compute: invalid NVN1 texture token");
                /* NVN1 uses the same separate texture table as graphics, not a c[0] offset. */
                nvn1 = true;
                tokens[token_count++] = (typeof(tokens[0])){kind == GENERIC_TOKEN_BUFFER ? 'B' : 'T', 0, b, a, target};
            } else if (sscanf(text, "%47[^[][c0:%u]=s%*1[23]b%u", type, &a, &b) == 3) {
                if (a > 0xff)
                    COMPUTE_SKIP("general compute: invalid resource offset");
                static const struct { const char *name; char kind; uint32_t target; } kinds[] = {
                    {"texTexture2D", 't', 1}, {"texTexture3D", 't', 2}, {"texTextureCube", 't', 8},
                    {"texTexture2D|Array", 't', 4}, {"texTextureBuffer", 'b', 0xa},
                    {"imgTexture2D", 'i', 1}, {"imgTexture3D", 'i', 2}, {"imgTexture2D|Array", 'i', 4},
                };
                size_t k = 0;
                while (k < sizeof kinds / sizeof kinds[0] && strcmp(kinds[k].name, type))
                    ++k;
                if (k == sizeof kinds / sizeof kinds[0]) {
                    char note[128];
                    snprintf(note, sizeof note, "general compute: resource %s not supported", type);
                    COMPUTE_SKIP(note);
                }
                tokens[token_count++] = (typeof(tokens[0])){kinds[k].kind, a * 4, b, 0, kinds[k].target};
                if (kinds[k].kind != 'i') {
                    any_tex = true;
                    if (a * 4 > max_tex)
                        max_tex = a * 4;
                }
            } else {
                char note[128];
                snprintf(note, sizeof note, "general compute: token %s not understood", text);
                COMPUTE_SKIP(note);
            }
            if (tokens[token_count - 1].offset + 16 > max_byte)
                max_byte = tokens[token_count - 1].offset + 16;
        }
        token += length;
        if (*token)
            ++token;
    }
    const unsigned ubo_end = 0x10 + 16u * (unsigned)(max_ubo_slot + 1);
    const unsigned ssbo_end = any_ssbo ? max_ssbo + 16 : ubo_end;
    const unsigned tex_end = any_tex ? max_tex + 8 : ssbo_end;

    PokopiaGenericCompute c = {.groups = {record->groups[0], record->groups[1], record->groups[2]}};
    uint8_t c0[(NVN1_COMPUTE_SB + 4 * COMPUTE_STORAGE_SLOTS) * 4] = {0};
    if (max_byte > sizeof c0)
        COMPUTE_SKIP("general compute: c[0] larger than expected");
    NvnFrontTextureInfo infos[POKOPIA_COMPUTE_TEXTURES];
    uint64_t texel_sources[POKOPIA_COMPUTE_TEXTURES] = {0};
    int c0_uniform = -1;
    bool depth_inactive = false, depth_token = false, companion_token = false;
    for (unsigned i = 0; i < token_count; ++i)
        if (tokens[i].kind == 'T' && tokens[i].target == 1) {
            depth_token |= tokens[i].cb == 4;
            companion_token |= tokens[i].cb == 28;
        }
    const bool particles = depth_token && companion_token;
    for (unsigned i = 0; i < token_count; ++i) {
        const unsigned offset = tokens[i].offset;
        switch (tokens[i].kind) {
        case 'u': {
            if (c.uniform_count == POKOPIA_COMPUTE_UNIFORMS)
                COMPUTE_SKIP("general compute: too many uniform buffers");
            PokopiaGenericUniform *u = &c.uniforms[c.uniform_count];
            u->binding = tokens[i].binding;
            if (tokens[i].cb == 0) {
                c0_uniform = (int)c.uniform_count;
            } else if (tokens[i].cb == 1) {
                if (!stage->constants)
                    COMPUTE_SKIP("general compute: cb1 without shader constants");
                u->data = (PokopiaLiveDrawSpan){stage->constants, stage->constants_bytes};
            } else if (tokens[i].cb >= 3 && tokens[i].cb - 3 < UNIFORM_BUFFERS) {
                u->data = draw_span(config, device, record->uniforms[tokens[i].cb - 3]);
                if (!u->data.data) {
                    const unsigned slot = tokens[i].cb - 3;
                    if (execute && (replay_diagnostic(DIAG_UNIFORM, hash, slot) || tracing)) {
                        unsigned umask = 0, smask = 0;
                        for (unsigned j = 0; j < UNIFORM_BUFFERS; ++j)
                            if (record->uniforms[j].address)
                                umask |= 1u << j;
                        for (unsigned j = 0; j < COMPUTE_STORAGE_SLOTS; ++j)
                            if (record->ssbo[j].address)
                                smask |= 1u << j;
                        fprintf(tracing ? nvn_replay_trace_log : nvn_replay_error_log,
                                "NVN compute miss hash=%s cb=%u slot=%u bytes=%zu uniforms=%#x storage=%#x groups=%ux%ux%u\n",
                                hash, tokens[i].cb, slot, record->uniforms[slot].size, umask, smask,
                                record->groups[0], record->groups[1], record->groups[2]);
                    }
                    COMPUTE_SKIP("general compute: uniform buffer not bound");
                }
            } else {
                COMPUTE_SKIP("general compute: reads driver cb2");
            }
            ++c.uniform_count;
            break;
        }
        case 's': {
            /* On Maxwell a uniform read via an address is reflected as a storage
             * descriptor. Words 0x84..0xc0 index the read-only uniform table. */
            const unsigned word = offset / 4;
            const bool uniform = nvn1 && word < NVN1_COMPUTE_SB;
            const unsigned base = !nvn1 ? ubo_end / 4 : uniform ? NVN1_COMPUTE_UB : NVN1_COMPUTE_SB;
            unsigned slot;
            if (!storage_slot(word, base, &slot) || c.storage_count == POKOPIA_COMPUTE_STORAGE)
                COMPUTE_SKIP("general compute: storage buffer slot out of range");
            const BufferRange range = uniform ? record->uniforms[slot] : record->ssbo[slot];
            const PokopiaLiveDrawSpan span = draw_span(config, device, range);
            if (!span.data) {
                if (execute && (tracing || replay_diagnostic(DIAG_UNIFORM, hash, 16 + slot + 16 * uniform))) {
                    FILE *log = tracing ? nvn_replay_trace_log : nvn_replay_error_log;
                    fprintf(log, "NVN indirect buffer miss hash=%s c0=%#x %s%u groups=%ux%ux%u",
                            hash, word, uniform ? "u" : "s", slot, record->groups[0], record->groups[1], record->groups[2]);
                    for (unsigned j = 0; j < UNIFORM_BUFFERS; ++j)
                        if (record->uniforms[j].address)
                            fprintf(log, " u%u=%zu", j, record->uniforms[j].size);
                    for (unsigned j = 0; j < COMPUTE_STORAGE_SLOTS; ++j)
                        if (record->ssbo[j].address)
                            fprintf(log, " s%u=%zu", j, record->ssbo[j].size);
                    fputc('\n', log);
                }
                COMPUTE_SKIP(uniform ? "general compute: uniform as storage not bound" :
                                       "general compute: storage buffer not bound");
            }
            if (uniform && slot == 6)
                depth_inactive = inactive_particle_depth(particles, span);
            void *writeback = NULL;
            if (!uniform) {
                writeback = config->write_guest(config->opaque, range.address, range.size);
                if (!writeback)
                    COMPUTE_SKIP("general compute: storage buffer not writable");
            }
            c.storage[c.storage_count++] = (PokopiaGenericStorage){
                .binding = tokens[i].binding, .data = uniform ? span.data : writeback,
                .bytes = range.size, .writeback = writeback,
            };
            const uint32_t size = (uint32_t)range.size;
            memcpy(c0 + offset, &range.address, 8);
            memcpy(c0 + offset + 8, &size, 4);
            break;
        }
        case 'T':
        case 'B':
        case 't':
        case 'b': {
            const bool separate = tokens[i].kind == 'T' || tokens[i].kind == 'B';
            const unsigned slot = separate ? tokens[i].cb : (offset - ssbo_end) / 8;
            if ((!separate && (nvn1 || offset < ssbo_end || (offset - ssbo_end) % 8)) ||
                slot >= TEXTURE_SLOTS || c.texture_count == POKOPIA_COMPUTE_TEXTURES)
                COMPUTE_SKIP("general compute: texture slot out of range");
            uint64_t handle = record->textures[slot];
            /* Vulkan requires a valid descriptor even for the untaken branch.
             * Reuse the companion 2D view for the unbound depth sampler only
             * when the emitter explicitly disables depth collisions. */
            if (!handle && depth_inactive && tokens[i].kind == 'T' && tokens[i].target == 1 && slot == 4)
                handle = record->textures[28];
            if (!separate)
                memcpy(c0 + offset, &handle, 8);
            PokopiaGenericTexture *t = &c.textures[c.texture_count];
            t->binding = tokens[i].binding;
            if (tokens[i].kind == 'b' || tokens[i].kind == 'B') {
                if (!generic_resolve_texel(config, device, record->texture_pool, handle, t,
                                           &texel_sources[c.texture_count], execute))
                    COMPUTE_SKIP("general compute: texture buffer did not resolve");
            } else if (!generic_resolve_texture(config->front, device, record->texture_pool, record->sampler_pool,
                                                handle, tokens[i].target, t, &infos[c.texture_count], execute)) {
                COMPUTE_SKIP("general compute: texture did not resolve");
            }
            ++c.texture_count;
            break;
        }
        case 'i': {
            if (nvn1)
                COMPUTE_SKIP("general compute: NVN1 image layout unknown");
            const unsigned slot = (offset - tex_end) / 8;
            if (offset < tex_end || (offset - tex_end) % 8 || slot >= 8 || c.image_count == POKOPIA_COMPUTE_IMAGES)
                COMPUTE_SKIP("general compute: image slot out of range");
            const uint64_t handle = record->images[slot];
            memcpy(c0 + offset, &handle, 8);
            NvnFrontTextureDescriptorInfo desc;
            if (!handle || !nvn_front_get_texture_descriptor(config->front, record->texture_pool,
                                                             (uint32_t)handle & 0xfffff, &desc) ||
                !desc.texture.native)
                COMPUTE_SKIP("general compute: image did not resolve");
            c.images[c.image_count++] = (PokopiaGenericImage){tokens[i].binding, desc.texture.native};
            break;
        }
        }
    }
    if (c0_uniform >= 0)
        c.uniforms[c0_uniform].data = (PokopiaLiveDrawSpan){c0, max_byte > 0x100 ? max_byte : 0x100};
    if (!execute)
        return NVN_FRONT_HANDLED;

    for (uint32_t i = 0; i < c.texture_count; ++i) {
        c.textures[i].texel_data = NULL; /* compute keeps the copy */
        PokopiaVkTexel *texel = c.textures[i].texel;
        if (!texel || texel->refresh_epoch == texel_epoch)
            continue;
        const PokopiaLiveDrawSpan bytes = draw_span(config, device, (BufferRange){texel_sources[i], texel->bytes});
        if (!bytes.data || pokopia_vk_texel_refresh(texel, bytes.data, texel->bytes) != VK_SUCCESS)
            COMPUTE_SKIP("general compute: texture buffer refresh failed");
        texel->refresh_epoch = texel_epoch;
    }
    PokopiaVkProgramModule module = {0};
    if (!pokopia_vk_program_acquire_module(program->native, NVN_SHADER_COMPUTE, UINT64_MAX, &module))
        COMPUTE_SKIP("general compute: shader module unavailable");
    c.shader = (PokopiaLiveDrawShader){module.module, module.entry, stage->hash};
    const bool ok = config->compute_generic(config->opaque, &c);
    pokopia_vk_program_release_module(program->native, &module);
    /* Storage written back to guest memory may back texel buffers. */
    for (unsigned i = 0; i < c.storage_count; ++i)
        if (c.storage[i].writeback) {
            ++texel_epoch;
            break;
        }
    TRACE("dispatch %s %ux%ux%u general %s ubo=%u ssbo=%u tex=%u img=%u\n", hash, c.groups[0], c.groups[1],
          c.groups[2], ok ? "ok" : "FAIL", c.uniform_count, c.storage_count, c.texture_count, c.image_count);
    if (!ok) {
        ++skip_counts[SKIP_RUN];
        note_skip("general compute: dispatch failed");
    }
    return NVN_FRONT_HANDLED;
#undef COMPUTE_SKIP
}

static NvnFrontReplyKind run_compute(NvnReplay *replay, uint64_t device, const ComputeDispatch *record, bool execute)
{
    const NvnReplayConfig *config = &replay->config;
    NvnFrontProgramInfo program;
    PokopiaVkProgramStage stage;
    /* R52: skip dispatches this bridge cannot run, as with draws. */
    if (!config->compute || !require_program_stage(config->front, device, record->program, NVN_SHADER_COMPUTE,
                                                   &program, &stage)) {
        if (execute)
            ++skip_counts[SKIP_RUN];
        return NVN_FRONT_HANDLED;
    }
    if (record->generic)
        return run_compute_generic(replay, device, record, &program, &stage, execute);
    const ComputeAbi abi = compute_abi(&stage);
    if (execute)
        TRACE("dispatch %s %ux%ux%u %s\n", stage.hash ? stage.hash : "-", record->groups[0], record->groups[1],
              record->groups[2], abi == COMPUTE_UNSUPPORTED ? "SKIP" : "run");
    if (abi == COMPUTE_UNSUPPORTED) {
        note_skipped_shader(NVN_SHADER_COMPUTE, stage.hash);
        if (execute)
            ++skip_counts[SKIP_RUN];
        return NVN_FRONT_HANDLED;
    }

    const bool clustered = abi == COMPUTE_CLUSTERED_LIGHTS;
    const PokopiaLiveDrawSpan uniform = draw_span(config, device, record->uniform);
    if (!uniform.data || uniform.bytes != (clustered ? 512u : 256u))
        return NVN_FRONT_INVALID_GUEST;
    PokopiaLiveCompute dispatch = {
        .hash = stage.hash, .uniform = uniform.data, .uniform_bytes = uniform.bytes,
        .groups = {record->groups[0], record->groups[1], record->groups[2]},
    };
    const size_t expected_storage[] = {4, pokopia_cluster_output_bytes(record->groups)};
    if (clustered && (!expected_storage[1] || !pokopia_cluster_extent_matches(record->groups, uniform.data)))
        return NVN_FRONT_INVALID_GUEST;
    for (unsigned i = 0; i < (clustered ? 2u : 1u); ++i) {
        const BufferRange range = record->storage[i];
        const PokopiaLiveDrawSpan span = draw_span(config, device, range);
        if (!span.data || span.bytes != expected_storage[i])
            return NVN_FRONT_INVALID_GUEST;
        void *canonical = config->write_guest(config->opaque, range.address, range.size);
        if (canonical != span.data)
            return NVN_FRONT_INVALID_GUEST;
        dispatch.storage[i] = (PokopiaComputeStorage){canonical, range.size};
    }
    if (clustered) {
        const uintptr_t first = (uintptr_t)dispatch.storage[0].data;
        const uintptr_t second = (uintptr_t)dispatch.storage[1].data;
        if (first > UINTPTR_MAX - dispatch.storage[0].bytes ||
            second > UINTPTR_MAX - dispatch.storage[1].bytes ||
            (first < second + dispatch.storage[1].bytes && second < first + dispatch.storage[0].bytes))
            return NVN_FRONT_INVALID_GUEST;
    }
    PokopiaVkTexel *texels[2];
    const void *sources[2];
    const size_t texel_bytes[] = {1024 * 16, 64 * 16};
    if (clustered)
        for (unsigned i = 0; i < 2; ++i) {
            if (!resolve_compute_texel(config, device, record->texture_pool, record->texture_handles[i],
                                       texel_bytes[i], &texels[i], &sources[i]))
                return NVN_FRONT_BOUNDARY;
            dispatch.texels[i] = texels[i];
        }
    if (!execute)
        return NVN_FRONT_HANDLED;

    PokopiaVkProgramModule module = {0};
    if (!pokopia_vk_program_acquire_module(program.native, NVN_SHADER_COMPUTE, UINT64_MAX, &module))
        return NVN_FRONT_BOUNDARY;
    dispatch.module = module.module;
    dispatch.entry = module.entry;
    NvnFrontReplyKind result = NVN_FRONT_BOUNDARY;
    if (clustered)
        for (unsigned i = 0; i < 2; ++i)
            if (pokopia_vk_texel_refresh(texels[i], sources[i], texel_bytes[i]) != VK_SUCCESS)
                goto done;
    if (config->compute(config->opaque, &dispatch))
        result = NVN_FRONT_HANDLED;
done:
    pokopia_vk_program_release_module(program.native, &module);
    return result;
}

static NvnFrontReplyKind run_operation(NvnReplay *replay, uint64_t device, const Operation *operation, bool execute)
{
    const NvnReplayConfig *config = &replay->config;
    if (operation->kind == OP_COPY) {
        Copy copy = operation->data.copy;
        if (execute)
            ++pokopia_vk_guest_write_epoch; /* R75: drops general-draw upload reuse */
        const void *source;
        void *destination;
        if (!resolve_copy(replay, device, copy, &source, &destination))
            return NVN_FRONT_INVALID_GUEST;
        return !execute || config->copy(config->opaque, source, destination, copy.size) ?
            NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    if (operation->kind == OP_COPY_TEXTURE && execute)
        ++pokopia_vk_guest_write_epoch;
    if (operation->kind == OP_COPY_TEXTURE)
        return run_copy_texture(replay, &operation->data.copy_texture, execute);
    if (operation->kind == OP_COPY_TO_BUFFER) {
        if (execute)
            ++pokopia_vk_guest_write_epoch; /* guest memory changes */
        return run_copy_to_buffer(replay, device, &operation->data.copy_to_buffer, execute);
    }
    if (operation->kind == OP_DRAW)
        return run_draw(replay, device, &operation->data.draw, execute);
    if (operation->kind == OP_DISPATCH)
        return run_compute(replay, device, &operation->data.dispatch, execute);
    if (operation->kind == OP_TIMESTAMP) {
        CounterReport *destination = resolve_counter_report(config, device, operation->data.timestamp_address);
        if (!destination)
            return NVN_FRONT_INVALID_GUEST;
        if (execute) {
            /* Earlier replay operations complete synchronously before this sample. */
            const CounterReport report = { .timestamp = config->timestamp_ns() };
            memcpy(destination, &report, sizeof report);
        }
        return NVN_FRONT_HANDLED;
    }
    if (operation->kind == OP_SYNC) {
        const Sync *sync = &operation->data.sync;
        if (get_sync(config, device, sync->address) != sync->native)
            return NVN_FRONT_INVALID_GUEST;
        if (!execute && !sync->wait && config->sync_queued && config->enqueue)
            config->sync_queued(config->opaque, sync->native);
        return !execute || config->sync(config->opaque, sync->native, sync->wait) ?
            NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    if (operation->kind == OP_DEPTH_CLEAR) {
        const DepthClear *clear = &operation->data.depth_clear;
        NvnFrontTextureInfo texture;
        if (!get_depth_target(replay, device, clear->address, &texture) || texture.native != clear->native)
            return NVN_FRONT_INVALID_GUEST;
        if (execute && tracing) {
            fprintf(nvn_replay_trace_log, "depth-clear aspects=%#x d=%g s=%u", (unsigned)clear->aspects,
                    (double)clear->value.depth, clear->value.stencil);
            trace_texture("ds", texture.native);
            fprintf(nvn_replay_trace_log, "@L%uA%u", clear->level, clear->layer);
            fputc('\n', nvn_replay_trace_log);
        }
        if (clear->level || texture.create_info.config.depth > 1) {
            if (!config->clear_depth_view || clear->level >= texture.create_info.config.levels ||
                clear->layer >= texture.create_info.config.depth)
                return NVN_FRONT_INVALID_GUEST;
            if (execute && !config->clear_depth_view(config->opaque, texture.native, clear->area,
                                                      clear->aspects, clear->value, clear->level, clear->layer))
                return NVN_FRONT_BOUNDARY;
            return NVN_FRONT_HANDLED;
        }
        return !execute || config->clear_depth_stencil(config->opaque, texture.native, clear->area,
                                                        clear->aspects, clear->value) ?
            NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    const Clear *clear = &operation->data.clear;
    NvnFrontTextureInfo texture;
    if (clear->layers) {
        if (!nvn_front_get_texture(config->front, clear->address, &texture) || texture.native != clear->native ||
            texture.create_info.config.device != device || !config->clear_texture)
            return NVN_FRONT_INVALID_GUEST;
        const NvnFrontTextureConfig *c = &texture.create_info.config;
        const uint32_t available = c->target == TARGET_CUBE ? 6 : (c->depth ? c->depth : 1);
        if (clear->level >= (c->levels ? c->levels : 1) ||
            clear->layer >= available || clear->layers > available - clear->layer)
            return NVN_FRONT_INVALID_GUEST;
        return !execute || config->clear_texture(config->opaque, texture.native, clear->rgba,
                                                  clear->level, clear->layer, clear->layers) ?
               NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    if (!get_color_target(replay, device, clear->address, &texture) || texture.native != clear->native)
        return NVN_FRONT_INVALID_GUEST;
    if (execute && tracing) {
        fprintf(nvn_replay_trace_log, "clear %g,%g,%g,%g mask=%#x", (double)clear->rgba[0], (double)clear->rgba[1],
                (double)clear->rgba[2], (double)clear->rgba[3], (unsigned)clear->mask);
        trace_texture("rt", texture.native);
        fputc('\n', nvn_replay_trace_log);
    }
    return !execute || config->clear(config->opaque, texture.native, clear->area, clear->rgba, clear->mask) ?
        NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
}

static uint64_t replay_now_ns(void);

static NvnFrontReplyKind end_recording(NvnReplay *replay, uint64_t x[32])
{
    Recording **link = find_recording(replay, x[0]);
    Recording *recording = *link;
    if (!recording)
        return NVN_FRONT_INVALID_GUEST;
    if (replay->next_handle > UINT64_MAX - 8)
        { nvn_replay_boundary_reason = "end recording: handle space exhausted"; return NVN_FRONT_BOUNDARY; }

    /* Put compact operations directly after the list header. A large
     * recording keeps its original stream, with no extra copy. */
    bool compact = recording->stream && recording->capacity > 4096 && recording->used < recording->capacity / 4;
    if (recording->capacity > SIZE_MAX - sizeof(RecordedList))
        return NVN_FRONT_BOUNDARY;
    _Static_assert(sizeof(RecordedList) % _Alignof(Draw) == 0, "inline draw alignment");
    const uint64_t t_trim = replay_now_ns();
    trim_lists(replay);
    const uint64_t t_trimmed = replay_now_ns();
    RecordedList *list = malloc(sizeof *list + (compact ? recording->used : 0));
    if (!list && compact) {
        /* Still allow the list to take ownership of the original stream. */
        compact = false;
        list = malloc(sizeof *list);
    }
    if (!list) {
        evict_lists_for_heap(replay);
        list = malloc(sizeof *list);
    }
    if (!list)
        { nvn_replay_boundary_reason = "end recording: out of host heap for the command list"; return NVN_FRONT_BOUNDARY; }
    if (!charge_recording(replay, recording, 0, 8)) {
        free(list);
        nvn_replay_boundary_reason = replay->memory_request.function ? NULL :
            "end recording: control memory full and no memory callback";
        return NVN_FRONT_BOUNDARY;
    }

    uint8_t *operations = recording->stream;
    size_t capacity = recording->capacity; /* R78: kept whole for reuse */
    if (compact) {
        operations = memcpy(list + 1, operations, recording->used);
        capacity = recording->used; /* the stream stays with the recording */
    } else {
        recording->stream = NULL;
        recording->capacity = 0;
    }
    const size_t bytes = sizeof *list + capacity;
    *list = (RecordedList){ .next = replay->lists, .device = recording->device,
        .handle = replay->next_handle, .count = recording->count, .bytes = bytes,
        .aligned_draws = recording->aligned_draws,
        .feedback_list = recording->recorded_feedback && bytes <= 4096,
        .skinned_mesh = recording->recorded_skinned_mesh && bytes <= 4096,
        .last_use = ++replay->use_clock, .operations = operations, .capacity = capacity, .used = recording->used };
    replay->list_bytes += bytes;
    ++replay->list_count;
    nvn_replay_cached_list_bytes = replay->list_bytes;
    nvn_replay_cached_lists = replay->list_count;
    const uint64_t home = recording->home;
    *link = recording->next;
    keep_spare(replay, recording);
    list->pprev = &replay->lists;
    if (replay->lists)
        replay->lists->pprev = &list->next;
    else
        replay->tail = list;
    replay->lists = list;
    RecordedList **bucket = handle_bucket(replay, list->handle);
    list->hash_next = *bucket;
    *bucket = list;
    set_home(replay, list, home);
    replay->next_handle += 8;
    if (replay->next_handle == LEGACY_LIST_END)
        replay->next_handle = EXTENDED_LIST_BASE;
    mark_retired(replay, list->handle, RETIRED_UNKNOWN);
#if defined(__PROSPERO__)
    pokopia_trace_producer("rec-seal", 0, x[0], list->handle);
#endif
    x[0] = list->handle;
    {
        const uint64_t t_end = replay_now_ns();
        static unsigned logged;
        if (t_end - t_trim > UINT64_C(50000000) && logged < 20 && nvn_replay_error_log) {
            ++logged;
            fprintf(nvn_replay_error_log, "Slow end_recording total %.1f ms trim %.1f ms lists=%zu\n",
                    (t_end - t_trim) / 1e6, (t_trimmed - t_trim) / 1e6, replay->list_count);
            fflush(nvn_replay_error_log);
        }
    }
    return NVN_FRONT_HANDLED;
}

/* R67: replay time by operation kind, [kind][execute]; the loader reports and clears it. */
uint64_t nvn_replay_op_ns[8][2], nvn_replay_op_calls[8][2], nvn_replay_submit_ns;

static uint64_t replay_now_ns(void)
{
    if (pokopia_now_ns)
        return pokopia_now_ns();
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static uint64_t replay_now_ns(void);
extern FILE *nvn_replay_error_log;

/* Z-A: nvnCommandBufferCallCommands / CopyCommands (command buffer, count, handles): the listed recordings'
 * operations are appended to this recording, in order. */
static void report_list_miss(NvnReplay *replay, uint64_t handle, bool copy, uint32_t h, uint32_t count)
{
    static const char *const kinds[] = {
        "issued-untracked", "evicted-empty", "evicted-nonempty", "finalized", "zero", "unissued",
    };
    static const char *const notes[] = {
        "CallCommands: issued handle unavailable, no retained history", "CallCommands: evicted empty list",
        "CallCommands: evicted nonempty list", "CallCommands: finalized handle", "CallCommands: zero handle",
        "CallCommands: unissued handle",
    };
    unsigned reason = !handle ? 4 : !issued_list_handle(replay, handle) ? 5 : RETIRED_UNKNOWN;
    uint64_t age = 0;
    if (reason == RETIRED_UNKNOWN) {
        const uint64_t index = handle_sequence(handle);
        age = handle_sequence(replay->next_handle) - index - 1;
        if (age < HANDLE_HISTORY)
            reason = (replay->retired_handles[(index % HANDLE_HISTORY) / 4] >> (2 * (index % 4))) & 3u;
    }
    __atomic_add_fetch(&missing_list_refs, 1, __ATOMIC_RELAXED);
    note_skip(notes[reason]);
    if (age > replay->oldest_miss[reason])
        replay->oldest_miss[reason] = age;
    const uint64_t seen = ++replay->miss_counts[reason];
    if (nvn_replay_error_log && (seen <= 6 || !(seen % 4096)))
        fprintf(nvn_replay_error_log, "NVN list miss %s %s n=%llu handle=%#llx next=%#llx age=%llu oldest=%llu pos=%u/%u lists=%zu cache=%zuKiB\n",
                copy ? "copy" : "call", kinds[reason], (unsigned long long)seen, (unsigned long long)handle,
                (unsigned long long)replay->next_handle, (unsigned long long)age,
                (unsigned long long)replay->oldest_miss[reason], h, count, replay->list_count, replay->list_bytes >> 10);
    if (nvn_replay_trace_log && nvn_replay_trace_submits > 0 && (seen <= 6 || !(seen % 128)))
        fprintf(nvn_replay_trace_log, "list miss %s n=%llu age=%llu pos=%u/%u\n",
                kinds[reason], (unsigned long long)seen, (unsigned long long)age, h, count);
}

static NvnFrontReplyKind call_commands(NvnReplay *replay, const uint64_t x[32], bool copy)
{
    Recording *recording = *find_recording(replay, x[0]);
    const uint32_t count = (uint32_t)x[1];
    if (!recording || count > 4096)
        return NVN_FRONT_INVALID_GUEST;
    const uint8_t *handles = count ? replay->config.read_guest(replay->config.opaque, x[2], count * 8u) : NULL;
    if (count && !handles)
        return NVN_FRONT_INVALID_GUEST;
    if (!count)
        return NVN_FRONT_HANDLED;
    /* CallCommands references existing command segments. The host flattens
     * the operations for replay, but the handle array is not guest command
     * memory. Close a pending segment before copying anything: a memory
     * callback re-enters this function and must never duplicate operations. */
    if (copy) {
        if (!charge_recording(replay, recording, 8 + 8u * count, 0)) {
            nvn_replay_boundary_reason = "CopyCommands: command space unavailable";
            return NVN_FRONT_BOUNDARY;
        }
    } else if (recording->command_segment) {
        if (!charge_memory(replay, recording->encoder, 0, 32)) {
            nvn_replay_boundary_reason = "CallCommands: cannot close command segment";
            return NVN_FRONT_BOUNDARY;
        }
        recording->command_segment = false;
    }
    /* Growing a recording can evict cached lists. Retain the whole batch
     * before the first append, including duplicate references. */
    RecordedList *local[256];
    RecordedList **batch = count <= 256 ? local : malloc(count * sizeof *batch);
    if (!batch) {
        nvn_replay_boundary_reason = "CallCommands: cannot allocate input batch";
        return NVN_FRONT_BOUNDARY;
    }
    size_t retained = 0;
    bool complete = true;
    for (uint32_t h = 0; h < count; ++h) {
        uint64_t handle;
        memcpy(&handle, handles + h * 8u, sizeof handle);
        RecordedList *list = handle ? find_list(replay, handle) : NULL;
        if (list) {
            list->last_use = ++replay->use_clock;
            if (list->uses < REUSE_THRESHOLD)
                ++list->uses;
        }
        if (!list) {
            report_list_miss(replay, handle, copy, h, count);
            continue;
        }
        batch[retained++] = list;
        __atomic_add_fetch(&list->pinned, 1, __ATOMIC_RELAXED);
    }
    for (size_t h = 0; complete && h < retained; ++h) {
        const RecordedList *list = batch[h];
        if (list->count && !list->aligned_draws) {
            if (!append_packed_list(replay, recording, list)) {
                complete = false;
                nvn_replay_boundary_reason = "CallCommands: invalid or oversized packed list";
            }
            continue;
        }
        size_t offset = 0;
        for (size_t i = 0; i < list->count; ++i) {
            OperationKind kind;
            size_t payload;
            const uint8_t *data = next_payload(list, &offset, &kind, &payload);
            if (!data) {
                complete = false;
                nvn_replay_boundary_reason = "CallCommands: invalid operation stream";
                break;
            }
            if (!append_payload(replay, recording, kind, data, payload)) {
                complete = false;
                nvn_replay_boundary_reason = "CallCommands: host operation buffer allocation failed";
                break;
            }
        }
    }
    for (size_t h = 0; h < retained; ++h)
        __atomic_sub_fetch(&batch[h]->pinned, 1, __ATOMIC_RELEASE);
    if (batch != local)
        free(batch);
    if (!complete)
        return NVN_FRONT_BOUNDARY;
    {   /* Z-A bring-up: how much CallCommands copies */
        static uint64_t calls, copied_ops, window_start;
        ++calls;
        copied_ops += recording->count;
        const uint64_t now = replay_now_ns();
        if (!window_start)
            window_start = now;
        if (now - window_start > UINT64_C(5000000000) && nvn_replay_error_log) {
            size_t recordings = 0;
            for (Recording *r = replay->recordings; r; r = r->next)
                ++recordings;
            fprintf(nvn_replay_error_log, "CallCommands window calls=%llu caller ops after call (sum)=%llu lists=%zu"
                    " recordings=%zu\n", (unsigned long long)calls, (unsigned long long)copied_ops,
                    replay->list_count, recordings);
            fflush(nvn_replay_error_log);
            calls = copied_ops = 0;
            window_start = now;
        }
    }
    return NVN_FRONT_HANDLED;
}

/* The usual call: known lists that fit into what the recording has allocated. No list can go away meanwhile. */
static bool call_commands_shared(NvnReplay *replay, Recording *r, const NvnFrontCommandBufferInfo *info,
                                 const uint64_t x[32])
{
    RecordedList *lists[64];
    const uint32_t count = (uint32_t)x[1];
    if (!count || count > sizeof lists / sizeof *lists || !r->stream ||
        info->control_size - info->control_used < 32 + CONTROL_JUMP_RESERVE)
        return false;
    const uint8_t *handles = replay->config.read_guest(replay->config.opaque, x[2], count * 8u);
    if (!handles)
        return false;
    size_t bytes = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t handle;
        memcpy(&handle, handles + i * 8u, sizeof handle);
        const RecordedList *list = lists[i] = handle ? find_list(replay, handle) : NULL;
        if (!list || (list->count && list->aligned_draws))
            return false;
        bytes += list->used;
    }
    if (bytes > r->capacity - r->used)
        return false;
    if (r->command_segment) {
        if (!charge_memory(replay, r->encoder, 0, 32))
            return false;
        r->command_segment = false;
    }
    const uint64_t now = __atomic_add_fetch(&replay->use_clock, count, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < count; ++i) {
        RecordedList *list = lists[i];
        __atomic_store_n(&list->last_use, now, __ATOMIC_RELAXED);
        const uint16_t uses = __atomic_load_n(&list->uses, __ATOMIC_RELAXED);
        if (uses < REUSE_THRESHOLD)
            __atomic_store_n(&list->uses, (uint16_t)(uses + 1), __ATOMIC_RELAXED);
        if (list->count && !append_packed_list(replay, r, list))
            abort(); /* checked above */
    }
    return true;
}

/* Operation payloads other than draws need not be naturally aligned. */
static void update_pass(PassState *pass, OperationKind kind, const uint8_t *data)
{
    if (kind == OP_TARGETS) {
        memcpy(&pass->targets, data, sizeof pass->targets);
        pass->targets_set = true;
        if (tracing && !pass->targets.colors[0]) {
            unsigned mask = 0;
            for (unsigned i = 1; i < pass->targets.count; ++i)
                if (pass->targets.colors[i])
                    mask |= 1u << i;
            if (mask)
                TRACE("sparse MRT slots=%#x\n", mask);
        }
        TRACE("pass targets count=%u color0=%llx L%u A%u depth=%llx L%u A%u unsupported=%u\n",
              (unsigned)pass->targets.count, (unsigned long long)pass->targets.colors[0],
              (unsigned)pass->targets.levels[0], (unsigned)pass->targets.layers[0],
              (unsigned long long)pass->targets.depth, pass->targets.depth_level, pass->targets.depth_layer,
              (unsigned)pass->targets.unsupported);
    } else if (kind == OP_VIEWPORT) {
        memcpy(pass->viewport, data, sizeof pass->viewport);
        pass->viewport_set = true;
    } else if (kind == OP_SCISSOR) {
        memcpy(pass->scissor, data, sizeof pass->scissor);
        pass->scissor_set = true;
    } else if (kind == OP_PASS_IMAGE) {
        TextureBinding image;
        memcpy(&image, data, TEXTURE_BINDING_BYTES);
        if (image.slot < 8 && image.stage == NVN_SHADER_FRAGMENT) {
            pass->fragment_images[image.slot] = image.handle;
            pass->fragment_image_mask |= (uint8_t)(1u << image.slot);
        }
    } else if (kind == OP_PASS_COLOR) {
        memcpy(&pass->raster.color, data, sizeof pass->raster.color);
        pass->raster.color_set = true;
    } else if (kind == OP_PASS_MASK) {
        memcpy(&pass->raster.masks, data, sizeof pass->raster.masks);
        pass->raster.masks_set = true;
    } else if (kind == OP_PASS_BLEND) {
        PassBlend b;
        memcpy(&b, data, sizeof b);
        if (b.target < COLOR_TARGETS) {
            pass->raster.blend[b.target] = b;
            pass->raster.blend_set |= 1u << b.target;
        }
    } else if (kind == OP_PASS_COVERAGE) {
        pass->raster.alpha_to_coverage = data[0] != 0;
    } else if (kind == OP_PASS_DEPTH) {
        memcpy(&pass->raster.depth, data, sizeof pass->raster.depth);
        pass->raster.depth_set = true;
    } else if (kind == OP_DEPTH_RANGE) {
        memcpy(pass->depth_range, data, sizeof pass->depth_range);
        pass->depth_range_set = true;
    }
}

/* Each setter replaces only its own state. Recorded values remain the
 * fallback until a setter appears in this submit, including nested lists. */
static void bind_raster_pass(const PassRaster *r, Draw *draw)
{
    draw->alpha_to_coverage = r->alpha_to_coverage;
    if (r->masks_set) {
        draw->color_write_masks = r->masks;
        draw->state.color_write_mask = r->masks & 15u;
    }
    if (r->color_set) {
        draw->blend_mask = r->color.blend_mask;
        draw->state.blend_enable = (r->color.blend_mask & 1u) != 0;
        draw->unsupported_color = r->color.unsupported != 0;
    }
    if (r->blend_set & 1u)
        draw->state.blend = expand_pass_blend(r->blend[0]);
    for (unsigned i = 1; i < COLOR_TARGETS; ++i)
        if (r->blend_set & (1u << i))
            draw->more_blends[i - 1] = r->blend[i];
    if (r->depth_set) {
        draw->state.depth_test = r->depth.test != 0;
        draw->state.depth_write = r->depth.write != 0;
        draw->depth_func = r->depth.func;
    }
}

/* The state a submit starts with. A list that never sets the depth range runs with its caller's, and with the full
 * range when the caller sets none either. The range noted while recording is only what some encoder had set last: the
 * sky's 0..0, recorded on another thread at that moment, drew characters behind everything for as long as their list
 * was used. */
static PassState first_pass(void)
{
    return (PassState){.depth_range = {0.0f, 1.0f}, .depth_range_set = true};
}

/* Work on a copy. The same list may be used more than once per submit. */
static void bind_pass(PassState *pass, Draw *draw)
{
    if (draw->feedback[0].address)
        return; /* discard-only passes do not inherit attachments or rectangles */
    ++pass->draws;
    if (pass->targets_set) {
        const PassTargets *t = &pass->targets;
        ++pass->bound;
        if (draw->target != t->colors[0] || draw->depth_target != t->depth ||
            draw->target_levels[0] != t->levels[0] || draw->target_layers[0] != t->layers[0])
            ++pass->rebound;
        if (!draw->generic) {
            draw->generic = true;
            draw->blend_mask = draw->state.blend_enable ? 1u : 0;
            draw->color_write_masks = draw->state.color_write_mask;
        }
        draw->target = t->unsupported ? 0 : t->colors[0];
        draw->depth_target = t->unsupported ? 0 : t->depth;
        draw->depth_level = t->depth_level;
        draw->depth_layer = t->depth_layer;
        draw->target_count = 0;
        for (unsigned i = 0; !t->unsupported && i < t->count; ++i)
            if (t->colors[i]) {
                draw->target_count = t->count;
                break;
            }
        memcpy(draw->more_targets, t->colors + 1, sizeof draw->more_targets);
        memcpy(draw->target_levels, t->levels, sizeof draw->target_levels);
        memcpy(draw->target_layers, t->layers, sizeof draw->target_layers);
    }
    for (unsigned mask = pass->fragment_image_mask; mask; mask &= mask - 1) {
        const unsigned i = __builtin_ctz(mask);
        draw->fragment_images[i] = pass->fragment_images[i];
        draw->fragment_image_mask |= (uint8_t)(1u << i);
    }
    bind_raster_pass(&pass->raster, draw);
    if (draw->depth_target)
        ++pass->with_depth;
    VkViewport *v = &draw->state.viewport;
    if (pass->viewport_set) {
        v->x = pass->viewport[0];
        v->y = pass->viewport[1] + pass->viewport[3];
        v->width = pass->viewport[2];
        v->height = -pass->viewport[3];
    }
    if (pass->depth_range_set) {
        v->minDepth = pass->depth_range[0];
        v->maxDepth = pass->depth_range[1];
    }
    if (pass->scissor_set) {
        const int32_t *s = pass->scissor;
        draw->state.scissor = (VkRect2D){{s[0], s[1]}, {s[2] > 0 ? (uint32_t)s[2] : 0,
                                                        s[3] > 0 ? (uint32_t)s[3] : 0}};
    }
}

static bool update_texture_binding(PassState *pass, const uint8_t *data)
{
    TextureBinding binding;
    memcpy(&binding, data, TEXTURE_BINDING_BYTES);
    if (binding.stage >= PROGRAM_STAGES || binding.slot >= TEXTURE_SLOTS)
        return false;
    if (pass) {
        pass->textures[binding.stage][binding.slot] = binding.handle;
        pass->texture_mask[binding.stage] |= 1u << binding.slot;
    }
    return true;
}

/* A setter in an earlier list wins over a speculative record-time snapshot.
 * Leave slots without setters unchanged. Never overwrite the cached list. */
static void apply_texture_bindings(const PassState *pass, unsigned stage, uint64_t *handles, unsigned count)
{
    for (uint32_t mask = pass->texture_mask[stage]; mask; mask &= mask - 1) {
        const unsigned slot = __builtin_ctz(mask);
        if (slot < count)
            handles[slot] = pass->textures[stage][slot];
    }
}

/* Says which operation failed, at the submit or at execution, and, for clears and fences, whether its object was freed or remade. */
static void note_lost_operation(NvnReplay *replay, OperationKind kind, NvnFrontReplyKind result, const uint8_t *data,
                                bool execute)
{
    note_skip(execute ? "operation failed at execution and was skipped" : "operation failed at the submit and is skipped");
    static unsigned logged;
    if (!nvn_replay_error_log || logged >= 32)
        return;
    ++logged;
    uint64_t address = 0;
    const void *recorded = NULL, *current = NULL;
    NvnFrontTextureInfo texture;
    if (kind == OP_CLEAR) {
        Clear clear;
        memcpy(&clear, data, sizeof clear);
        address = clear.address;
        recorded = clear.native;
    } else if (kind == OP_DEPTH_CLEAR) {
        DepthClear clear;
        memcpy(&clear, data, sizeof clear);
        address = clear.address;
        recorded = clear.native;
    } else if (kind == OP_SYNC) {
        Sync sync;
        memcpy(&sync, data, sizeof sync);
        address = sync.address;
        recorded = sync.native;
        void *native;
        if (nvn_front_get_sync(replay->config.front, address, &native))
            current = native;
    }
    if ((kind == OP_CLEAR || kind == OP_DEPTH_CLEAR) && nvn_front_get_texture(replay->config.front, address, &texture))
        current = texture.native;
    fprintf(nvn_replay_error_log, "Replay operation kind=%d failed at %s result=%d object=%#llx recorded=%p now=%p; skipped\n",
            (int)kind, execute ? "execution" : "submit", (int)result, (unsigned long long)address, recorded, current);
    fflush(nvn_replay_error_log);
}

static NvnFrontReplyKind run_list(NvnReplay *replay, uint64_t device, const RecordedList *list, PassState *pass)
{
    size_t offset = 0;
    const bool execute = pass != NULL;
    for (size_t i = 0; i < list->count; ++i) {
        OperationKind kind;
        size_t payload;
        const uint8_t *data = next_payload(list, &offset, &kind, &payload);
        if (!data)
            return NVN_FRONT_BOUNDARY;
        Draw resolved;
        const bool packed = kind == OP_PACKED_DRAW;
        if (packed) {
            if (!execute && packed_generic_draw(data, payload)) {
                ++nvn_replay_op_calls[OP_DRAW][0];
                continue;
            }
            if (!unpack_draw(&resolved, data, payload))
                return NVN_FRONT_BOUNDARY;
            data = (const uint8_t *)&resolved;
            payload = sizeof resolved;
            kind = OP_DRAW;
        }
        if (kind == OP_TEXTURE_HANDLE) {
            if (!update_texture_binding(pass, data))
                return NVN_FRONT_BOUNDARY;
            continue;
        }
        if (kind == OP_TEXTURE_POOL || kind == OP_SAMPLER_POOL) {
            if (execute)
                memcpy(kind == OP_TEXTURE_POOL ? &pass->texture_pool : &pass->sampler_pool, data, sizeof(uint64_t));
            continue;
        }
        if (kind == OP_UNIFORM) {
            UniformBinding b;
            memcpy(&b, data, sizeof b);
            if (b.stage > NVN_SHADER_COMPUTE || b.slot >= UNIFORM_BUFFERS)
                return NVN_FRONT_BOUNDARY;
            if (execute) {
                pass->uniforms[b.stage][b.slot] = b.range;
                pass->uniform_mask[b.stage] |= 1u << b.slot;
            }
            continue;
        }
        if (kind >= OP_TARGETS && kind <= OP_DEPTH_RANGE) {
            if (execute)
                update_pass(pass, kind, data);
            continue;
        }
        const unsigned flags = pokopia_debug_flags;
        const bool draw = kind == OP_DRAW;
        const bool counted = (unsigned)kind < 8;
        const unsigned weight = (flags & POKOPIA_DEBUG_SAMPLE_DRAWS) && draw ? 16u : 1u;
        const bool timed = counted && (weight == 1 || pokopia_timing_sample(nvn_replay_op_calls[kind][execute]));
        const uint64_t op_start = timed ? replay_now_ns() : 0;
        NvnFrontReplyKind result;
        if (draw && execute) {
            if (!packed)
                memcpy(&resolved, data, sizeof resolved);
            bind_pass(pass, &resolved);
            apply_texture_bindings(pass, NVN_SHADER_VERTEX, resolved.vertex_textures, GENERIC_VERTEX_TEXTURES);
            apply_texture_bindings(pass, NVN_SHADER_FRAGMENT, resolved.fragment_textures, TEXTURE_SLOTS);
            if (pass->texture_pool)
                resolved.texture_pool = pass->texture_pool;
            if (pass->sampler_pool)
                resolved.sampler_pool = pass->sampler_pool;
            for (unsigned stage = 0; stage < 2; ++stage)
                for (uint32_t m = pass->uniform_mask[stage]; m; m &= m - 1) {
                    const unsigned slot = __builtin_ctz(m);
                    if (slot < GENERIC_UNIFORM_SLOTS)
                        resolved.uniforms[stage][slot] = pass->uniforms[stage][slot];
                }
            result = run_draw(replay, device, &resolved, true);
        } else if (draw && (flags & (1u << 21))) {
            result = run_draw(replay, device, (const Draw *)data, execute);
        } else {
            Operation operation;
            operation.kind = kind;
            memcpy(&operation.data, data, payload);
            if (execute && kind == OP_DISPATCH) {
                ComputeDispatch *dispatch = &operation.data.dispatch;
                if (dispatch->generic)
                    apply_texture_bindings(pass, NVN_SHADER_COMPUTE, dispatch->textures, TEXTURE_SLOTS);
                else
                    apply_texture_bindings(pass, NVN_SHADER_COMPUTE, dispatch->texture_handles, 2);
                if (pass->texture_pool)
                    operation.data.dispatch.texture_pool = pass->texture_pool;
                if (pass->sampler_pool)
                    operation.data.dispatch.sampler_pool = pass->sampler_pool;
            }
            if (execute && kind == OP_DISPATCH && operation.data.dispatch.generic)
                for (uint32_t m = pass->uniform_mask[NVN_SHADER_COMPUTE]; m; m &= m - 1) {
                    const unsigned slot = __builtin_ctz(m);
                    operation.data.dispatch.uniforms[slot] = pass->uniforms[NVN_SHADER_COMPUTE][slot];
                }
            result = run_operation(replay, device, &operation, execute);
        }
        if (timed)
            nvn_replay_op_ns[kind][execute] += (replay_now_ns() - op_start) * weight;
        if (counted)
            ++nvn_replay_op_calls[kind][execute];
        if (result != NVN_FRONT_HANDLED) {
            /* The game can free or remake an object (seen at scene changes) between recording a list and submitting
             * it, or before the worker gets here. Skip only this operation: refusing the list stops the game, and
             * stopping here would also drop every later draw and fence of the job. */
            note_lost_operation(replay, kind, result, data, execute);
        }
        if (execute && replay->config.execute_yield)
            replay->config.execute_yield(replay->config.opaque);
    }
    return NVN_FRONT_HANDLED;
}

static const RecordedList *command_at(NvnReplay *replay, const uint8_t *handles,
                                      uint32_t index, uint64_t device)
{
    uint64_t handle;
    memcpy(&handle, handles + index * sizeof handle, sizeof handle);
    if (!handle)
        return NULL;
    const RecordedList *list = find_list(replay, handle);
    return list && list->device == device ? list : NULL;
}

struct NvnReplayJob {
    uint64_t device, queue;
    uint32_t count;
    const RecordedList **batch;
    uint64_t submit_start;
};

#if defined(__PROSPERO__)
void nvn_replay_trace_submission(const NvnReplayJob *job, uint64_t seq)
{
    pokopia_trace_producer("submit-start", job->submit_start, seq, 0);
    for (uint32_t i = 0; i < job->count; ++i)
        if (job->batch[i])
            pokopia_trace_producer("job-list", 0, seq, job->batch[i]->handle);
}
#endif

static NvnFrontReplyKind run_job(NvnReplay *replay, NvnReplayJob *job);

static NvnFrontReplyKind submit(NvnReplay *replay, uint64_t device, uint64_t queue, uint32_t count, uint64_t array)
{
    const NvnReplayConfig *config = &replay->config;
    if (!count)
        return NVN_FRONT_HANDLED;
    if (count > INT32_MAX)
        return NVN_FRONT_INVALID_GUEST;
    const uint8_t *handles = config->read_guest(config->opaque, array, (size_t)count * sizeof(uint64_t));
    if (!handles)
        return NVN_FRONT_INVALID_GUEST;
    const RecordedList **batch = calloc(count, sizeof *batch);
    if (!batch)
        return NVN_FRONT_BOUNDARY;
    if (!replay->bootstrap_end)
        replay->bootstrap_end = replay->next_handle;
    const uint64_t begin = replay->submit_begin;
    const size_t marked = mark_scene_lists(replay);
    if (marked && nvn_replay_error_log && replay->scene_remaining == 4096)
        fprintf(nvn_replay_error_log, "Scene lists begin=%#llx end=%#llx marked=%zu\n",
                (unsigned long long)begin, (unsigned long long)replay->next_handle, marked);
    const uint64_t submit_start = replay_now_ns();
    NvnFrontReplyKind result = NVN_FRONT_INVALID_GUEST;
    /* Check every handle and object before making any GPU writes. What is gone is skipped when the lists run. */
    for (uint32_t i = 0; i < count; ++i) {
        const RecordedList *list = command_at(replay, handles, i, device);
        if (!list) {
            uint64_t handle;
            memcpy(&handle, handles + i * sizeof handle, sizeof handle);
            if (issued_list_handle(replay, handle) && !find_list(replay, handle)) {
                /* R63: evicted from the list cache; its draws are lost for this submit. */
                ++nvn_replay_evicted_submits;
                note_skip("submit: command list was evicted from the list cache");
                continue;
            }
            note_skip("submit: not a command list");
            static unsigned logged;
            if (nvn_replay_error_log && logged < 16) {
                ++logged;
                fprintf(nvn_replay_error_log, "Submit: %u/%u is not a command list: %#llx next=%#llx; skipped\n", i, count,
                        (unsigned long long)handle, (unsigned long long)replay->next_handle);
                fflush(nvn_replay_error_log);
            }
            continue;
        }
        batch[i] = list;
        ((RecordedList *)list)->last_use = ++replay->use_clock;
        result = run_list(replay, device, list, NULL);
        if (result != NVN_FRONT_HANDLED)
            goto done;
    }
    for (uint32_t i = 0; i < count; ++i)
        if (batch[i])
            __atomic_add_fetch(&((RecordedList *)batch[i])->pinned, 1, __ATOMIC_RELAXED);
    if (config->enqueue) {
        NvnReplayJob *job = malloc(sizeof *job);
        if (!job && nvn_replay_error_log) {
            static unsigned failures;
            if (++failures <= 3 || !(failures % 256)) {
                fprintf(nvn_replay_error_log, "Replay job allocation failed n=%u\n", failures);
                fflush(nvn_replay_error_log);
            }
        }
        if (job) {
            *job = (NvnReplayJob){device, queue, count, batch, submit_start};
            if (config->enqueue(config->opaque, job)) {
                nvn_replay_submit_ns += replay_now_ns() - submit_start;
                return NVN_FRONT_HANDLED;
            }
            free(job);
        }
    }
    {
        static unsigned inline_jobs;
        if (nvn_replay_error_log && ++inline_jobs <= 3) {
            fprintf(nvn_replay_error_log, "Replay inline submit enqueue_configured=%d\n", config->enqueue != NULL);
            fflush(nvn_replay_error_log);
        }
        NvnReplayJob job = {device, queue, count, batch, submit_start};
        nvn_replay_submit_ns += replay_now_ns() - submit_start;
        return run_job(replay, &job);
    }
done:
    free(batch);
    nvn_replay_submit_ns += replay_now_ns() - submit_start;
    return result;
}

static NvnFrontReplyKind run_job(NvnReplay *replay, NvnReplayJob *job)
{
    const NvnReplayConfig *config = &replay->config;
    const uint64_t start = replay_now_ns();
    ++texel_epoch;
    ++pokopia_replay_job_epoch;
    tracing = nvn_replay_trace_log && nvn_replay_trace_submits > 0;
    if (tracing) {
        --nvn_replay_trace_submits;
        fprintf(nvn_replay_trace_log, "== submit lists=%u\n", job->count);
    }
    if (config->execute_begin)
        config->execute_begin(config->opaque);
    NvnFrontReplyKind result = NVN_FRONT_HANDLED;
    /* Lists in one submit share state. Validation and other submits must not
     * read or mutate this job's pass, including during asynchronous replay. */
    PassState pass = first_pass();
    restore_compute_bindings(&pass, &replay->executed_compute, job->device, job->queue);
    for (uint32_t i = 0; i < job->count && result == NVN_FRONT_HANDLED; ++i)
        if (job->batch[i])
            result = run_list(replay, job->device, job->batch[i], &pass);
    if (result == NVN_FRONT_HANDLED)
        save_compute_bindings(&replay->executed_compute, &pass, job->device, job->queue);
    else
        memset(&replay->executed_compute, 0, sizeof replay->executed_compute);
    if (pass.draws) {
        TRACE("pass summary draws=%u bound=%u rebound=%u depth=%u\n",
              pass.draws, pass.bound, pass.rebound, pass.with_depth);
        static unsigned samples;
        unsigned n = ++samples;
        if (nvn_replay_error_log && (n <= 4 || !(n % 120))) {
            fprintf(nvn_replay_error_log, "Pass state draws=%u bound=%u rebound=%u depth=%u\n",
                    pass.draws, pass.bound, pass.rebound, pass.with_depth);
            fflush(nvn_replay_error_log);
        }
    }
    for (uint32_t i = 0; i < job->count; ++i)
        if (job->batch[i])
            __atomic_sub_fetch(&((RecordedList *)job->batch[i])->pinned, 1, __ATOMIC_RELEASE);
    if (config->execute_end)
        config->execute_end(config->opaque);
    if (tracing) {
        fflush(nvn_replay_trace_log);
        tracing = false;
    }
    free(job->batch);
    nvn_replay_submit_ns += replay_now_ns() - start;
    return result;
}

NvnFrontReplyKind nvn_replay_run_job(NvnReplay *replay, NvnReplayJob *job)
{
    const NvnFrontReplyKind result = run_job(replay, job);
    free(job);
    return result;
}

static HotReplayCommand named_command(const char *key)
{
    static const struct {
        const char *name;
        HotReplayCommand command;
    } names[] = {
        {"nvnCommandBufferDrawElementsBaseVertex", HOT_DRAW_BASE_VERTEX},
        {"nvnCommandBufferBindVertexBuffer", HOT_BIND_VERTEX},
        {"nvnCommandBufferBindUniformBuffer", HOT_BIND_UNIFORM},
        {"nvnCommandBufferBindTexture", HOT_BIND_TEXTURE},
        {"nvnCommandBufferBindProgram", HOT_BIND_PROGRAM},
        {"nvnCommandBufferBindVertexAttribState", HOT_BIND_ATTRIB_STATE},
        {"nvnCommandBufferBindVertexStreamState", HOT_BIND_STREAM_STATE},
        {"nvnCommandBufferDrawElementsInstanced", HOT_DRAW_INSTANCED},
        {"nvnCommandBufferCallCommands", HOT_CALL_COMMANDS},
        {"nvnCommandBufferSetTiledCacheAction", HOT_TILED_CACHE},
        {"nvnCommandBufferResetCounter", HOT_NO_EFFECT},
        {"nvnCommandBufferSetBlendColor", HOT_NO_EFFECT},
        {"nvnCommandBufferSetDepthClamp", HOT_NO_EFFECT}, /* Z-A: depth clamp is not replayed */
        {"nvnCommandBufferDrawArraysInstanced", HOT_DRAW_ARRAYS_INSTANCED},
        {"nvnCommandBufferDrawElementsIndirect", HOT_DRAW_INDIRECT},
        {"nvnCommandBufferBindColorState", HOT_BIND_COLOR},
        {"nvnCommandBufferBindChannelMaskState", HOT_BIND_CHANNEL_MASK},
        {"nvnCommandBufferBindPolygonState", HOT_BIND_POLYGON},
        {"nvnCommandBufferBindDepthStencilState", HOT_BIND_DEPTH_STENCIL},
        {"nvnCommandBufferBindMultisampleState", HOT_BIND_MULTISAMPLE},
        {"nvnCommandBufferBindBlendState", HOT_BIND_BLEND},
        {"nvnCommandBufferSetStencilValueMask", HOT_STENCIL_VALUE_MASK},
        {"nvnCommandBufferSetStencilMask", HOT_STENCIL_MASK},
        {"nvnCommandBufferSetStencilRef", HOT_STENCIL_REF},
        {"nvnCommandBufferSetDepthBounds", HOT_DEPTH_BOUNDS},
        {"nvnCommandBufferSetRasterizerDiscard", HOT_RASTERIZER_DISCARD},
        {"nvnCommandBufferReportCounter", HOT_REPORT_COUNTER},
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i)
        if (!strcmp(key, names[i].name))
            return names[i].command;
    return HOT_OTHER;
}

static HotReplayCommand lookup_hot_command(const char *key)
{
    const uint64_t hash = ((uintptr_t)key >> 3) * UINT64_C(0x9e3779b97f4a7c15);
    static uint64_t cache[256]; /* key << 8 | command, in one word: any thread may look here */
    uint64_t *const entry = &cache[hash >> 56];
    const uint64_t cached = __atomic_load_n(entry, __ATOMIC_RELAXED);
    if (cached >> 8 == (uintptr_t)key)
        return (HotReplayCommand)(cached & 0xff);
    const HotReplayCommand command = named_command(key);
    __atomic_store_n(entry, (uint64_t)(uintptr_t)key << 8 | command, __ATOMIC_RELAXED);
    return command;
}

static NvnFrontReplyKind record_draw_indirect(NvnReplay *replay, const uint64_t x[32])
{
    const NvnFrontReplyKind result = record_draw_general(replay, x, true, false, false, true);
    if (result != NVN_FRONT_BOUNDARY || replay->memory_request.function)
        return result;
    Recording *r = *find_recording(replay, x[0]);
    note_skip("DrawElementsIndirect: unsupported draw state");
    if (!r || !charge_recording(replay, r, 32, 0))
        return NVN_FRONT_BOUNDARY;
    ++skip_counts[SKIP_RECORD];
    return NVN_FRONT_HANDLED;
}

/* DrawArraysInstanced(mode, first, count, baseInstance, instanceCount): the last two go where DrawElementsInstanced
 * keeps them. */
static void arrays_instanced_args(uint64_t args[32], const uint64_t x[32])
{
    memcpy(args, x, 32 * sizeof *args);
    args[6] = x[4];
    args[7] = x[5];
}

static inline NvnFrontReplyKind dispatch_hot_command(NvnReplay *replay, uint64_t x[32], HotReplayCommand command)
{
    switch (command) {
    case HOT_DRAW_BASE_VERTEX: return record_draw(replay, x, true, true, false);
    case HOT_BIND_VERTEX: return bind_buffers(replay, x, false, false);
    case HOT_BIND_UNIFORM: return bind_buffers(replay, x, true, false);
    case HOT_BIND_TEXTURE: return bind_texture(replay, x);
    case HOT_BIND_PROGRAM: return bind_program(replay, x);
    case HOT_BIND_ATTRIB_STATE: return bind_vertex_state(replay, x, false);
    case HOT_BIND_STREAM_STATE: return bind_vertex_state(replay, x, true);
    case HOT_DRAW_INSTANCED: return record_draw(replay, x, true, true, true);
    case HOT_CALL_COMMANDS: return call_commands(replay, x, false);
    case HOT_TILED_CACHE: return disable_tiled_cache(replay, x);
    case HOT_NO_EFFECT: {
        Recording *r = *find_recording(replay, x[0]);
        return !r ? NVN_FRONT_INVALID_GUEST :
               charge_recording(replay, r, 8, 0) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
    }
    case HOT_DRAW_ARRAYS_INSTANCED: {
        uint64_t args[32];
        arrays_instanced_args(args, x);
        return record_draw(replay, args, false, false, true);
    }
    case HOT_DRAW_INDIRECT: return record_draw_indirect(replay, x);
    case HOT_BIND_COLOR: case HOT_BIND_CHANNEL_MASK: case HOT_BIND_POLYGON: case HOT_BIND_DEPTH_STENCIL:
    case HOT_BIND_MULTISAMPLE: case HOT_BIND_BLEND: return bind_raster_state(replay, command, x);
    case HOT_STENCIL_VALUE_MASK: return set_stencil_value(replay, x, STENCIL_VALUE_MASK);
    case HOT_STENCIL_MASK: return set_stencil_value(replay, x, STENCIL_WRITE_MASK);
    case HOT_STENCIL_REF: return set_stencil_value(replay, x, STENCIL_REFERENCE);
    case HOT_DEPTH_BOUNDS: return disable_raster_option(replay, x, 4);
    case HOT_RASTERIZER_DISCARD: {
        Recording *r = *find_recording(replay, x[0]);
        if (!r)
            return NVN_FRONT_INVALID_GUEST;
        if (!charge_recording(replay, r, 8, 0))
            return NVN_FRONT_BOUNDARY;
        r->xfb_discard = (uint8_t)x[1] != 0;
        return NVN_FRONT_HANDLED;
    }
    case HOT_REPORT_COUNTER: return record_timestamp(replay, x);
    default: return NVN_FRONT_NOT_OURS;
    }
}

bool nvn_replay_records_shared(const char *static_key)
{
    return lookup_hot_command(static_key) != HOT_OTHER;
}

bool nvn_replay_record_shared(NvnReplay *replay, const char *static_key, uint64_t x[32])
{
    const HotReplayCommand command = lookup_hot_command(static_key);
    /* Compute bindings, the lists' own memory and the guest's are managed for all encoders together. */
    const uint32_t stage = command == HOT_BIND_UNIFORM || command == HOT_BIND_TEXTURE ? (uint32_t)x[1] : 0;
    if (command == HOT_OTHER || stage >= NVN_SHADER_COMPUTE || trace_xfb_ranges() ||
        (command == HOT_BIND_PROGRAM && ((uint32_t)x[2] & (1u << NVN_SHADER_COMPUTE))))
        return false;
    Recording *r = *find_recording(replay, x[0]);
    if (!r || r->xfb_active || r->xfb_discard)
        return false;
    if (command == HOT_CALL_COMMANDS) {
        NvnFrontCommandBufferInfo info;
        return nvn_front_get_command_buffer(replay->config.front, x[0], &info) &&
               call_commands_shared(replay, r, &info, x);
    }
    r->shared = true;
    NvnFrontReplyKind reply;
    if (command == HOT_DRAW_BASE_VERTEX || command == HOT_DRAW_INSTANCED) {
        reply = record_draw_general(replay, x, true, true, command == HOT_DRAW_INSTANCED, false);
    } else if (command == HOT_DRAW_ARRAYS_INSTANCED) {
        uint64_t args[32];
        arrays_instanced_args(args, x);
        reply = record_draw_general(replay, args, false, false, true, false);
    } else if (command == HOT_DRAW_INDIRECT) {
        reply = record_draw_general(replay, x, true, false, false, true);
    } else {
        reply = dispatch_hot_command(replay, x, command);
    }
    r->shared = false;
    return reply == NVN_FRONT_HANDLED;
}

NvnFrontReplyKind nvn_replay_dispatch_keyed(NvnReplay *replay, const char *name, const char *static_key,
                                           uint64_t x[32], const uint32_t float_args[3])
{
    if (!replay || !name || !x)
        return NVN_FRONT_NOT_OURS;
    const size_t name_len = strlen(name);
    nvn_replay_boundary_reason = NULL;
    replay->memory_request = (NvnReplayMemoryRequest){0};
    if (static_key) {
        const HotReplayCommand command = lookup_hot_command(static_key);
        if (command != HOT_OTHER)
            return dispatch_hot_command(replay, x, command);
    }
    /* R78: the most frequent recording calls first (draws sat ~45 compares down). */
    if (NAME_IS("nvnCommandBufferDrawElementsBaseVertex"))
        return dispatch_hot_command(replay, x, HOT_DRAW_BASE_VERTEX);
    if (NAME_IS("nvnCommandBufferBindVertexBuffer"))
        return dispatch_hot_command(replay, x, HOT_BIND_VERTEX);
    if (NAME_IS("nvnCommandBufferBindUniformBuffer"))
        return dispatch_hot_command(replay, x, HOT_BIND_UNIFORM);
    if (NAME_IS("nvnCommandBufferBindTexture"))
        return dispatch_hot_command(replay, x, HOT_BIND_TEXTURE);
    if (NAME_IS("nvnCommandBufferBindProgram"))
        return dispatch_hot_command(replay, x, HOT_BIND_PROGRAM);
    if (NAME_IS("nvnCommandBufferBeginRecording"))
        return begin_recording(replay, x[0]);
    if (NAME_IS("nvnCommandBufferCopyBufferToBuffer"))
        return record_copy(replay, x);
    if (NAME_IS("nvnCommandBufferCopyTextureToTexture"))
        return record_copy_texture(replay, x);
    if (NAME_IS("nvnCommandBufferSetCopyRowStride"))
        return set_copy_stride(replay, x, false);
    if (NAME_IS("nvnCommandBufferSetCopyImageStride"))
        return set_copy_stride(replay, x, true);
    if (NAME_IS("nvnCommandBufferCopyTextureToBuffer"))
        return record_copy_to_buffer(replay, x, true);
    if (NAME_IS("nvnCommandBufferCopyBufferToTexture"))
        return record_copy_to_buffer(replay, x, false);
    if (NAME_IS("nvnCommandBufferReportCounter"))
        return record_timestamp(replay, x);
    if (NAME_IS("nvnCommandBufferSetRenderTargets"))
        return set_render_targets(replay, x);
    if (NAME_IS("nvnCommandBufferSetShaderScratchMemory"))
        return set_scratch(replay, x);
    if (NAME_IS("nvnCommandBufferSetTexturePool"))
        return set_descriptor_pool(replay, x, false);
    if (NAME_IS("nvnCommandBufferSetSamplerPool"))
        return set_descriptor_pool(replay, x, true);
    if (NAME_IS("nvnCommandBufferBindProgram"))
        return dispatch_hot_command(replay, x, HOT_BIND_PROGRAM);
    if (NAME_IS("nvnCommandBufferBindImage"))
        return bind_image(replay, x);
    if (NAME_IS("nvnCommandBufferBindTexture"))
        return dispatch_hot_command(replay, x, HOT_BIND_TEXTURE);
    if (NAME_IS("nvnCommandBufferBindVertexBuffer"))
        return dispatch_hot_command(replay, x, HOT_BIND_VERTEX);
    if (NAME_IS("nvnCommandBufferBindVertexBuffers"))
        return bind_buffers(replay, x, false, true);
    if (NAME_IS("nvnCommandBufferBindVertexAttribState"))
        return dispatch_hot_command(replay, x, HOT_BIND_ATTRIB_STATE);
    if (NAME_IS("nvnCommandBufferBindVertexStreamState"))
        return dispatch_hot_command(replay, x, HOT_BIND_STREAM_STATE);
    if (NAME_IS("nvnCommandBufferBindUniformBuffer"))
        return dispatch_hot_command(replay, x, HOT_BIND_UNIFORM);
    if (NAME_IS("nvnCommandBufferBindUniformBuffers"))
        return bind_buffers(replay, x, true, true);
    if (NAME_IS("nvnCommandBufferUpdateUniformBuffer")) {
        /* Z-A: (buffer, buffer size, offset, update size, data). Applied to guest memory at record time, not in
         * command order (a draw recorded earlier in the same buffer would see the new data). */
        Recording *recording = *find_recording(replay, x[0]);
        if (!recording || x[3] > x[2] || x[4] > x[2] - x[3])
            return NVN_FRONT_INVALID_GUEST;
        const void *data = x[4] ? replay->config.read_guest(replay->config.opaque, x[5], (size_t)x[4]) : NULL;
        void *target = x[4] ? replay->config.write_guest(replay->config.opaque, x[1] + x[3], (size_t)x[4]) : NULL;
        if (x[4] && (!data || !target))
            return NVN_FRONT_INVALID_GUEST;
        if (x[4])
            memmove(target, data, (size_t)x[4]);
        if (!charge_recording(replay, recording, 16 + (size_t)x[4], 0))
            return NVN_FRONT_BOUNDARY;
        return NVN_FRONT_HANDLED;
    }
    if (NAME_IS("nvnCommandBufferBindStorageBuffer"))
        return bind_storage_buffers(replay, x, false);
    if (NAME_IS("nvnCommandBufferBindStorageBuffers"))
        return bind_storage_buffers(replay, x, true);
    if (NAME_IS("nvnCommandBufferSetViewport"))
        return set_rectangle(replay, x, true, false);
    if (NAME_IS("nvnCommandBufferSetViewports"))
        return set_rectangle(replay, x, true, true);
    if (NAME_IS("nvnCommandBufferSetScissor"))
        return set_rectangle(replay, x, false, false);
    if (NAME_IS("nvnCommandBufferSetScissors"))
        return set_rectangle(replay, x, false, true);
    if (NAME_IS("nvnCommandBufferSetDepthRange"))
        return float_args ? set_depth_range(replay, x, float_args) : NVN_FRONT_INVALID_GUEST;
    if (NAME_IS("nvnCommandBufferSetDepthRanges"))
        return set_depth_range(replay, x, NULL);
    const HotReplayCommand command = named_command(name);
    if (command != HOT_OTHER)
        return dispatch_hot_command(replay, x, command);
    if (NAME_IS("nvnCommandBufferClearTexture") || NAME_IS("nvnCommandBufferClearTexturei") ||
        NAME_IS("nvnCommandBufferClearTextureui"))
        return record_clear_texture(replay, x);
    if (NAME_IS("nvnCommandBufferClearColor"))
        return record_clear(replay, x);
    if (NAME_IS("nvnCommandBufferClearDepthStencil"))
        return record_depth_clear(replay, x, float_args);
    if (NAME_IS("nvnCommandBufferBarrier"))
        return record_barrier(replay, x);
    /* 1.2.6: calls the game makes (Recompia's NVN2 table, main_use = used) that had no handler, so
     * any of them would have stopped the game. Debug groups and the tile size have no effect
     * here. The feedback state is recorded for supported discard-only point draws.
     * Other unmodelled commands are skipped with their command memory charged. */
    if (NAME_IS("nvnCommandBufferPushDebugGroupGraphics") || NAME_IS("nvnCommandBufferPushDebugGroupCompute") ||
        /* Z-A: the plain, Static and Dynamic debug groups and markers */
        NAME_IS("nvnCommandBufferPushDebugGroup") || NAME_IS("nvnCommandBufferPushDebugGroupStatic") ||
        NAME_IS("nvnCommandBufferPushDebugGroupDynamic") || NAME_IS("nvnCommandBufferPopDebugGroup") ||
        NAME_IS("nvnCommandBufferPopDebugGroupId") || NAME_IS("nvnCommandBufferInsertDebugMarker") ||
        NAME_IS("nvnCommandBufferInsertDebugMarkerStatic") || NAME_IS("nvnCommandBufferInsertDebugMarkerDynamic") ||
        NAME_IS("nvnCommandBufferPopDebugGroupGraphics") || NAME_IS("nvnCommandBufferPopDebugGroupCompute") ||
        NAME_IS("nvnCommandBufferSetTiledCacheTileSize") ||
        /* Z-A: conditional rendering; everything renders (no occlusion-query predication yet) */
        NAME_IS("nvnCommandBufferSetRenderEnable") || NAME_IS("nvnCommandBufferSetRenderEnableConditional") ||
        NAME_IS("nvnCommandBufferSetComputeEnable") || NAME_IS("nvnCommandBufferSetComputeEnableConditional") ||
        NAME_IS("nvnCommandBufferSetCopyEnable") || NAME_IS("nvnCommandBufferSetCopyEnableConditional") ||
        /* Z-A: rendering state the replay does not model yet (SetBlendColor should be implemented). */
        NAME_IS("nvnCommandBufferSetAlphaRef") ||
        NAME_IS("nvnCommandBufferSetConservativeRasterEnable") ||
        NAME_IS("nvnCommandBufferSetConservativeRasterDilate") ||
        NAME_IS("nvnCommandBufferSetConservativeRasterMode") ||
        NAME_IS("nvnCommandBufferSetColorReductionEnable") ||
        NAME_IS("nvnCommandBufferSetColorReductionThresholds") ||
        NAME_IS("nvnCommandBufferSetComputeOverlapMode") ||
        NAME_IS("nvnCommandBufferSetComputeWorkloadPriority") ||
        NAME_IS("nvnCommandBufferSetGraphicsWorkloadPriority") ||
        NAME_IS("nvnCommandBufferSetDebugLabel") ||
        NAME_IS("nvnCommandBufferSetExclusiveScissor") ||
        NAME_IS("nvnCommandBufferSetExclusiveScissors") ||
        NAME_IS("nvnCommandBufferEnableExclusiveScissor") ||
        NAME_IS("nvnCommandBufferSetFloatBlendClamp") ||
        NAME_IS("nvnCommandBufferSetLineWidth") ||
        NAME_IS("nvnCommandBufferSetPointSize") ||
        NAME_IS("nvnCommandBufferSetProvokingVertexMode") ||
        NAME_IS("nvnCommandBufferSetRepresentativeFragmentTest") ||
        NAME_IS("nvnCommandBufferSetResourceOccupancy") ||
        NAME_IS("nvnCommandBufferSetSubpixelPrecisionBias") ||
        NAME_IS("nvnCommandBufferSetViewportSwizzles") ||
        NAME_IS("nvnCommandBufferSetZCullZF32CompressionEnable") ||
        NAME_IS("nvnCommandBufferSetStencilCullCriteria") ||
        NAME_IS("nvnCommandBufferSetShadingRatePaletteMode") ||
        NAME_IS("nvnCommandBufferInsertCheckpointDynamic") ||
        NAME_IS("nvnCommandBufferInsertCheckpointStatic") ||
        NAME_IS("nvnCommandBufferInsertDebugMarkerCompute") ||
        NAME_IS("nvnCommandBufferInsertDebugMarkerGraphics") ||
        NAME_IS("nvnCommandBufferSaveZCullData") ||
        NAME_IS("nvnCommandBufferRestoreZCullData") ||
        NAME_IS("nvnCommandBufferSetSampleMask") ||
        NAME_IS("nvnCommandBufferSetInnerTessellationLevels") ||
        NAME_IS("nvnCommandBufferSetOuterTessellationLevels") ||
        NAME_IS("nvnCommandBufferSetGeometryProcessingMode") ||
        NAME_IS("nvnCommandBufferBeginTransformFeedback") || NAME_IS("nvnCommandBufferEndTransformFeedback") ||
        NAME_IS("nvnCommandBufferBindTransformFeedbackBuffer") ||
        NAME_IS("nvnCommandBufferDrawTransformFeedback")) {
        Recording *r = *find_recording(replay, x[0]);
        if (!r && strstr(name, "Debug"))
            return NVN_FRONT_HANDLED;   /* Z-A: debug groups outside a recording command buffer (x0 = 0) */
        if (!r)
            return NVN_FRONT_INVALID_GUEST;
        if (NAME_IS("nvnCommandBufferDrawTransformFeedback"))
            note_skip("DrawTransformFeedback skipped (not replayed)");
        const size_t bytes = strstr(name, "Draw") ? 16 : strstr(name, "Bind") ? 16 : 8;
        if (!charge_recording(replay, r, bytes, 0))
            return NVN_FRONT_BOUNDARY;
        if (strstr(name, "TransformFeedback")) {
            if (NAME_IS("nvnCommandBufferBindTransformFeedbackBuffer") && (uint32_t)x[1] < 4)
                r->xfb_outputs[(uint32_t)x[1]] = (BufferRange){x[2], (size_t)x[3]};
            if (NAME_IS("nvnCommandBufferBeginTransformFeedback")) {
                r->xfb_active = true;
                r->xfb_written = false;
                r->xfb_control = x[1];
            }
            if (NAME_IS("nvnCommandBufferEndTransformFeedback"))
                r->xfb_active = false;
            if (nvn_replay_error_log && replay->xfb_events < 20) {
                ++replay->xfb_events;
                fprintf(nvn_replay_error_log, "XFB state %s encoder=%#llx arg=%#llx buffer=%#llx+%zu discard=%d\n",
                        name, (unsigned long long)x[0], (unsigned long long)x[1],
                        (unsigned long long)(strstr(name, "Bind") ? x[2] : 0),
                        (size_t)(strstr(name, "Bind") ? x[3] : 0), r->xfb_discard);
            }
        }
        if (strstr(name, "Draw"))
            ++skip_counts[SKIP_RECORD];
        return NVN_FRONT_HANDLED;
    }
    if (NAME_IS("nvnCommandBufferSetPrimitiveRestart"))
        return disable_raster_option(replay, x, 4);
    if (NAME_IS("nvnCommandBufferSetPolygonOffsetClamp"))
        return set_polygon_offset(replay, x[0], float_args);
    if (NAME_IS("nvnCommandBufferSetPatchSize"))
        return set_patch_size(replay, x);
    if (NAME_IS("nvnCommandBufferDrawArrays"))
        return record_draw(replay, x, false, false, false);
    if (NAME_IS("nvnCommandBufferDrawElements"))
        return record_draw(replay, x, true, false, false);
    if (NAME_IS("nvnCommandBufferDrawArraysIndirect")) {
        Recording *r = *find_recording(replay, x[0]);
        note_skip("DrawArraysIndirect skipped (not replayed yet)");
        if (!r || !charge_recording(replay, r, 24, 0))
            return NVN_FRONT_BOUNDARY;
        ++skip_counts[SKIP_RECORD];
        return NVN_FRONT_HANDLED;
    }
    if (NAME_IS("nvnCommandBufferDispatchCompute"))
        return record_dispatch(replay, x);
    if (NAME_IS("nvnCommandBufferFenceSync"))
        return record_sync(replay, x, false);
    if (NAME_IS("nvnCommandBufferWaitSync"))
        return record_sync(replay, x, true);
    if (NAME_IS("nvnCommandBufferEndRecording"))
        return end_recording(replay, x);
    if (NAME_IS("nvnCommandBufferCallCommands") || NAME_IS("nvnCommandBufferCopyCommands"))
        return call_commands(replay, x, NAME_IS("nvnCommandBufferCopyCommands"));
    if (NAME_IS("nvnDeviceFinalizeCommandHandle")) {
        if (!x[1])
            return NVN_FRONT_INVALID_GUEST;
        RecordedList *list = find_list(replay, x[1]);
        /* R96: a handle this replay issued whose list the cache has already
         * evicted (R63) has nothing left to free. The game finalizes some long-
         * lived lists much later (saving a Pokemon freed handle 0x7f10000010
         * after ~1.2M evictions), and treating that as invalid stopped the game. */
        if (!list && issued_list_handle(replay, x[1]))
            return NVN_FRONT_HANDLED;
        if (!list || list->device != x[0])
            return NVN_FRONT_INVALID_GUEST;
        mark_retired(replay, list->handle, RETIRED_FINALIZED);
        if (__atomic_load_n(&list->pinned, __ATOMIC_ACQUIRE)) {
            unindex_list(replay, list);
            list->handle = 0; /* R76: still executing; the cache evicts it later */
            list->last_use = 0;
            return NVN_FRONT_HANDLED;
        }
        remove_list(replay, list->pprev);
        return NVN_FRONT_HANDLED;
    }
    bool submit_commands = NAME_IS("nvnQueueSubmitCommands");
    bool finish = NAME_IS("nvnQueueFinish");
    if (!submit_commands && !finish && !NAME_IS("nvnQueueFlush"))
        return NVN_FRONT_NOT_OURS;
    NvnFrontQueueInfo queue;
    if (!nvn_front_get_queue(replay->config.front, x[0], &queue))
        return NVN_FRONT_INVALID_GUEST;
    if (submit_commands)
        return submit(replay, queue.device, x[0], (uint32_t)x[1], x[2]);
    /* Copies are submitted immediately, so there is no buffered work to flush. */
    return !finish || replay->config.finish(replay->config.opaque) ? NVN_FRONT_HANDLED : NVN_FRONT_BOUNDARY;
}

NvnFrontReplyKind nvn_replay_dispatch(NvnReplay *replay, const char *name, uint64_t x[32],
                                     const uint32_t float_args[3])
{
    return nvn_replay_dispatch_keyed(replay, name, NULL, x, float_args);
}
