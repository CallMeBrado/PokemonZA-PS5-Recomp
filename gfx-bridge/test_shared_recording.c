/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Three threads record draws and binds side by side (nvn_replay_record_shared), each into its own command buffer; the
 * recorded lists must equal those of the same calls made one after the other. Meant for the thread sanitizer too:
 * clang -O1 -g -fsanitize=thread -mavx2 -ffunction-sections -fdata-sections -no-pie -Wl,--gc-sections,--unresolved-symbols=ignore-all \
 *     -Igfx-bridge -I. -Ihorizon gfx-bridge/test_shared_recording.c -lm -lpthread   (the drawing half is not linked)
 */
#include <assert.h>
#include "nvn_replay.c"

enum { ENCODERS = 3, DRAWS = 4000, CHILD = ENCODERS }; /* encoder CHILD + n: thread n's short lists */
uint64_t (*pokopia_now_ns)(void);
volatile unsigned pokopia_debug_flags;
static struct {
    _Alignas(64) uint8_t guest[0xb0];
    NvnFrontCommandBufferInfo info;
} encoders[2 * ENCODERS];

static unsigned encoder_index(uint64_t address)
{
    for (unsigned i = 0; i < 2 * ENCODERS; ++i)
        if (address == (uintptr_t)encoders[i].guest)
            return i;
    abort();
}
bool nvn_front_get_device_modes(NvnFront *front, uint64_t device, NvnFrontDeviceModes *modes)
{
    *modes = (NvnFrontDeviceModes){.window_origin = NVN_FRONT_WINDOW_ORIGIN_UPPER_LEFT,
                                   .depth_mode = NVN_FRONT_DEPTH_NEAR_IS_ZERO};
    return true;
}
bool nvn_front_get_program(NvnFront *front, uint64_t address, NvnFrontProgramInfo *info)
{
    *info = (NvnFrontProgramInfo){.device = 2, .linked = true};
    return true;
}
bool pokopia_vk_program_stage(const PokopiaVkProgram *program, NvnShaderStage stage, PokopiaVkProgramStage *info)
{
    return stage == NVN_SHADER_VERTEX || stage == NVN_SHADER_FRAGMENT;
}
bool nvn_front_get_command_buffer(NvnFront *front, uint64_t address, NvnFrontCommandBufferInfo *out)
{
    *out = encoders[encoder_index(address)].info;
    return true;
}
bool nvn_front_charge_command_memory(NvnFront *front, uint64_t address, size_t commands, size_t controls)
{
    encoders[encoder_index(address)].info.command_used += commands;
    encoders[encoder_index(address)].info.control_used += controls;
    return true;
}
bool nvn_front_read_vertex_attribs(const NvnFront *front, uint64_t address, uint32_t count,
                                   NvnFrontVertexAttribInfo *out)
{
    for (uint32_t i = 0; i < count; ++i)
        out[i] = (NvnFrontVertexAttribInfo){.enabled = true, .stream = i, .offset = (uint32_t)address + i};
    return true;
}
bool nvn_front_read_vertex_streams(const NvnFront *front, uint64_t address, uint32_t count,
                                   NvnFrontVertexStreamInfo *out)
{
    for (uint32_t i = 0; i < count; ++i)
        out[i] = (NvnFrontVertexStreamInfo){.stride = (uint32_t)address + i};
    return true;
}
/* States: the "address" is the value, spread over all fields so that a mixture of two shows. */
bool nvn_front_read_color(const NvnFront *front, uint64_t value, NvnFrontColorInfo *out)
{
    *out = (NvnFrontColorInfo){.blend_mask = value & 255, .logic_op = value & 1 ? 3 : 4, .alpha_func = 8};
    return true;
}
bool nvn_front_read_channel_masks(const NvnFront *front, uint64_t value, uint32_t *out)
{
    *out = (uint32_t)value;
    return true;
}
bool nvn_front_read_polygon(const NvnFront *front, uint64_t value, NvnFrontPolygonInfo *out)
{
    *out = (NvnFrontPolygonInfo){.cull_face = value & 3, .front_face = value & 1, .mode = 2,
                                 .offset_enables = value & 1 ? 4 : 0};
    return true;
}
bool nvn_front_read_depth_stencil(const NvnFront *front, uint64_t value, NvnFrontDepthStencilInfo *out)
{
    const uint32_t v = value & 7;
    *out = (NvnFrontDepthStencilInfo){.depth_test = v & 1, .depth_write = v & 1, .depth_func = 1 + v,
                                      .front = {1 + v, 1 + v, 1 + v, 1 + v}, .back = {1 + v, 1 + v, 1 + v, 1 + v}};
    return true;
}
bool nvn_front_read_multisample(const NvnFront *front, uint64_t value, NvnFrontMultisampleInfo *out)
{
    *out = (NvnFrontMultisampleInfo){.samples = 1, .raster_samples = 1, .alpha_to_coverage = value & 1};
    return true;
}
bool nvn_front_read_blend(const NvnFront *front, uint64_t value, NvnFrontBlendInfo *out)
{
    const uint32_t v = 1 + (value & 3);
    *out = (NvnFrontBlendInfo){.src_rgb = v, .dst_rgb = v, .src_alpha = v, .dst_alpha = v, .rgb_equation = v,
                               .alpha_equation = v};
    return true;
}
static const void *read_plain(void *opaque, uint64_t address, size_t size)
{
    return (const void *)(uintptr_t)address;
}

static NvnReplay *replay;
static unsigned refused[2 * ENCODERS], portions[2 * ENCODERS], calls[2 * ENCODERS];
static pthread_rwlock_t dispatch_lock = PTHREAD_RWLOCK_INITIALIZER;

static void call(unsigned me, const char *name, const uint64_t values[8])
{
    uint64_t x[32] = {(uintptr_t)encoders[me].guest};
    memcpy(x + 1, values, 7 * sizeof *x);
    assert(nvn_replay_records_shared(name));
    ++calls[me];
    pthread_rwlock_rdlock(&dispatch_lock);
    const bool recorded = nvn_replay_record_shared(replay, name, x);
    pthread_rwlock_unlock(&dispatch_lock);
    if (recorded)
        return;
    ++refused[me];
    pthread_rwlock_wrlock(&dispatch_lock);
    NvnReplayMemoryRequest request;
    while (nvn_replay_dispatch_keyed(replay, name, NULL, x, NULL) != NVN_FRONT_HANDLED) {
        if (!nvn_replay_take_memory_request(replay, &request) || request.event != NVN_REPLAY_MEMORY_COMMAND) {
            fprintf(stderr, "%s failed: %s\n", name, nvn_replay_boundary_reason ? nvn_replay_boundary_reason : "-");
            abort();
        }
        encoders[me].info.command_used = 0; /* the game's callback hands over the next portion */
        ++portions[me];
    }
    pthread_rwlock_unlock(&dispatch_lock);
}

/* A draw that binds no state itself takes each one whole, from whichever thread bound it last. */
static void check_taken(unsigned me, unsigned i)
{
    static const char *const draw[] = {"nvnCommandBufferDrawElementsBaseVertex", "nvnCommandBufferDrawArraysInstanced"};
    call(me, "nvnCommandBufferBindProgram", (uint64_t[8]){7, 3});
    call(me, draw[i & 1], i & 1 ? (uint64_t[8]){5, 0, 4, 0, 8} : (uint64_t[8]){4, 1, 3, 4096, 0});
    pthread_rwlock_rdlock(&dispatch_lock);
    const Recording *const r = *find_recording(replay, (uintptr_t)encoders[me].guest);
    const NvnFrontBlendInfo blend = snapshot_blend(replay, r);
    pthread_rwlock_unlock(&dispatch_lock);
    assert(r->count == 1 && r->raster_bound == 15 && !r->blend_bound);
    assert(r->unsupported_color == !(r->blend_mask & 1) && r->blend_enable == (r->blend_mask & 1));
    assert(r->color_write_masks % 0x01010101 == 0 && r->color_write_mask == (r->color_write_masks & 15));
    assert(r->front_face == (r->cull & 1) && r->polygon_offset_fill == (r->cull & 1) && r->polygon_mode == 2);
    assert(r->depth_test == !(r->depth_func & 1) && r->depth_write == r->depth_test && !r->stencil_test);
    for (unsigned face = 0; face < 2; ++face) {
        const NvnFrontStencilInfo f = r->stencil_faces[face];
        assert(f.func == r->depth_func && f.fail == f.func && f.depth_fail == f.func && f.depth_pass == f.func);
    }
    assert(blend.src_rgb == blend.dst_rgb && blend.src_rgb == blend.src_alpha && blend.src_rgb == blend.dst_alpha &&
           blend.src_rgb == blend.rgb_equation && blend.src_rgb == blend.alpha_equation);
}

static uint64_t alone(unsigned encoder, const char *name)
{
    uint64_t x[32] = {(uintptr_t)encoders[encoder].guest};
    pthread_rwlock_wrlock(&dispatch_lock);
    if (!strcmp(name, "nvnCommandBufferBeginRecording") && encoders[encoder].info.control_used > 2048)
        encoders[encoder].info.control_used = 0; /* the game reuses its control memory; that ends older lists */
    assert(nvn_replay_dispatch_keyed(replay, name, NULL, x, NULL) == NVN_FRONT_HANDLED);
    pthread_rwlock_unlock(&dispatch_lock);
    return x[0];
}

static void *record(void *opaque)
{
    const unsigned me = (unsigned)(uintptr_t)opaque;
    const uint64_t base = (me + 1) * UINT64_C(0x100000);
    /* Every slot bound by this encoder itself: nothing is taken from the other threads' bindings. */
    for (unsigned stage = 0; stage < 2; ++stage) {
        for (unsigned slot = 0; slot < UNIFORM_BUFFERS; ++slot)
            call(me, "nvnCommandBufferBindUniformBuffer", (uint64_t[8]){stage, slot, base + slot * 256, 256});
        for (unsigned slot = 0; slot < TEXTURE_SLOTS; ++slot)
            call(me, "nvnCommandBufferBindTexture", (uint64_t[8]){stage, slot, base + slot});
    }
    for (unsigned i = 0; i < DRAWS; ++i) {
        if (!(i % 7))
            call(me, "nvnCommandBufferBindProgram", (uint64_t[8]){base + i, 3});
        {   /* most draws of the game set all of these */
            const unsigned v = me * 5 + i;
            call(me, "nvnCommandBufferBindColorState", (uint64_t[8]){v});
            call(me, "nvnCommandBufferBindChannelMaskState", (uint64_t[8]){v % 256 * 0x01010101u});
            call(me, "nvnCommandBufferBindPolygonState", (uint64_t[8]){v});
            call(me, "nvnCommandBufferBindDepthStencilState", (uint64_t[8]){v});
            call(me, "nvnCommandBufferBindMultisampleState", (uint64_t[8]){v});
            call(me, "nvnCommandBufferBindBlendState", (uint64_t[8]){v});
            call(me, "nvnCommandBufferSetStencilValueMask", (uint64_t[8]){3, v});
            call(me, "nvnCommandBufferSetStencilMask", (uint64_t[8]){1, v});
            call(me, "nvnCommandBufferSetStencilRef", (uint64_t[8]){2, v});
            call(me, "nvnCommandBufferSetDepthBounds", (uint64_t[8]){0});
            call(me, "nvnCommandBufferSetDepthClamp", (uint64_t[8]){v & 1});
            call(me, "nvnCommandBufferSetRasterizerDiscard", (uint64_t[8]){0});
        }
        if (!(i % 11)) {
            call(me, "nvnCommandBufferBindVertexAttribState", (uint64_t[8]){3, i});
            call(me, "nvnCommandBufferBindVertexStreamState", (uint64_t[8]){3, 16 + i});
        }
        call(me, "nvnCommandBufferBindVertexBuffer", (uint64_t[8]){i % 3, base + i * 64, 4096});
        call(me, "nvnCommandBufferBindUniformBuffer", (uint64_t[8]){i & 1, i % 14, base + i * 256, 256});
        call(me, "nvnCommandBufferBindTexture", (uint64_t[8]){i & 1, i % TEXTURE_SLOTS, base + i});
        call(me, "nvnCommandBufferDrawElementsBaseVertex", (uint64_t[8]){4, 1, 3 + i, base + i * 2, i & 1});
        if (!(i % 5))
            call(me, "nvnCommandBufferDrawElementsInstanced", (uint64_t[8]){4, 1, 6, base + i, 0, 1, 2 + i % 3});
        if (!(i % 6))
            call(me, "nvnCommandBufferDrawArraysInstanced", (uint64_t[8]){5, 0, 4, i, 8});
        if (!(i % 9))
            call(me, "nvnCommandBufferDrawElementsIndirect", (uint64_t[8]){4, 1, base + i, base + i * 32});
        if (!(i % 3)) {
            uint64_t handles[2];
            for (unsigned h = 0; h < 2; ++h) {
                alone(CHILD + me, "nvnCommandBufferBeginRecording");
                for (unsigned b = 0; b <= i % 4; ++b)
                    call(CHILD + me, "nvnCommandBufferBindUniformBuffer", (uint64_t[8]){h, b, base + i + b, 128});
                call(CHILD + me, "nvnCommandBufferSetTiledCacheAction", (uint64_t[8]){1});
                handles[h] = alone(CHILD + me, "nvnCommandBufferEndRecording");
            }
            alone(CHILD + me, "nvnCommandBufferBeginRecording");
            check_taken(CHILD + me, i);
            alone(CHILD + me, "nvnCommandBufferEndRecording");
            call(me, "nvnCommandBufferResetCounter", (uint64_t[8]){0});
            call(me, "nvnCommandBufferCallCommands", (uint64_t[8]){2, (uintptr_t)handles});
            call(me, "nvnCommandBufferCallCommands", (uint64_t[8]){1, (uintptr_t)handles});
        }
    }
    return NULL;
}

typedef struct {
    Recording recordings[ENCODERS];
} Result;

static void run(Result *result, bool threads)
{
    replay = calloc(1, sizeof *replay);
    assert(replay);
    replay->config.read_guest = read_plain;
    replay->next_handle = FIRST_LIST_HANDLE;
    memset(result, 0, sizeof *result);
    for (unsigned i = 0; i < ENCODERS; ++i) {
        Recording *r = &result->recordings[i];
        *r = (Recording){.encoder = (uintptr_t)encoders[i].guest, .device = 2, .raster_bound = 15, .polygon_mode = 2,
                         .viewport_set = true, .scissor_set = true, .target_count = 1, .targets = {77 + i},
                         .texture_pool = 5, .sampler_pool = 6, .next = replay->recordings};
        replay->recordings = r;
        /* The game hands over command memory in small portions. */
        encoders[i].info = (NvnFrontCommandBufferInfo){.device = 2, .command_size = 1024, .control_size = 1u << 20,
                                                         .control_address = (i + 1) * UINT64_C(0x10000000),
                                                         .memory_callback = 1};
        memset(encoders[i].guest, 1, sizeof encoders[i].guest);
        memset(encoders[CHILD + i].guest, 1, sizeof encoders[i].guest);
        encoders[CHILD + i].info = encoders[i].info;
        encoders[CHILD + i].info.control_address += 0x8000000;
        refused[i] = refused[CHILD + i] = portions[i] = portions[CHILD + i] = calls[i] = 0;
    }
    pthread_t thread[ENCODERS];
    for (uintptr_t i = 0; i < ENCODERS; ++i) {
        assert(!pthread_create(&thread[i], NULL, record, (void *)i));
        if (!threads)
            pthread_join(thread[i], NULL);
    }
    for (unsigned i = 0; threads && i < ENCODERS; ++i)
        pthread_join(thread[i], NULL);
    for (unsigned i = 0; i < ENCODERS; ++i) {
        printf("%s encoder %u: %zu operations, %zu bytes, %u of %u calls needed the lock alone, %u for memory\n",
               threads ? "together" : "in turn", i, (size_t)result->recordings[i].count,
               (size_t)result->recordings[i].used, refused[i], calls[i], portions[i]);
        assert(portions[i] > 1000 && refused[i] < portions[i] + 60 && refused[i] < calls[i] / 20);
    }
    replay->recordings = NULL; /* the caller compares them */
    assert(replay->list_count == ENCODERS * ((DRAWS + 2) / 3) * 3 && !missing_list_refs);
    nvn_replay_destroy(replay);
}

int main(void)
{
    static Result turn, together;
    run(&turn, false);
    for (unsigned round = 0; round < 3; ++round) {
        run(&together, true);
        for (unsigned i = 0; i < ENCODERS; ++i) {
            const Recording *a = &turn.recordings[i], *b = &together.recordings[i];
            assert(a->count == b->count && a->used == b->used && !memcmp(a->stream, b->stream, a->used));
            free(b->stream);
        }
    }
    for (unsigned i = 0; i < ENCODERS; ++i)
        free(turn.recordings[i].stream);
    puts("PASS");
    return 0;
}
