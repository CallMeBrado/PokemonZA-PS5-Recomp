/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Three threads record draws and binds side by side (nvn_replay_record_shared), each into its own command buffer; the
 * recorded lists must equal those of the same calls made one after the other. Meant for the thread sanitizer too:
 * clang -O1 -g -fsanitize=thread -mavx2 -ffunction-sections -fdata-sections -Wl,--gc-sections,--unresolved-symbols=ignore-all \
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
static const void *read_plain(void *opaque, uint64_t address, size_t size)
{
    return (const void *)(uintptr_t)address;
}

static NvnReplay *replay;
static unsigned refused[2 * ENCODERS];
static pthread_rwlock_t dispatch_lock = PTHREAD_RWLOCK_INITIALIZER;

static void call(unsigned me, const char *name, const uint64_t values[8])
{
    uint64_t x[32] = {(uintptr_t)encoders[me].guest};
    memcpy(x + 1, values, 7 * sizeof *x);
    assert(nvn_replay_records_shared(name));
    pthread_rwlock_rdlock(&dispatch_lock);
    const bool recorded = nvn_replay_record_shared(replay, name, x);
    pthread_rwlock_unlock(&dispatch_lock);
    if (recorded)
        return;
    ++refused[me];
    pthread_rwlock_wrlock(&dispatch_lock);
    assert(nvn_replay_dispatch_keyed(replay, name, NULL, x, NULL) == NVN_FRONT_HANDLED);
    pthread_rwlock_unlock(&dispatch_lock);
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
        if (!(i % 3)) {
            uint64_t handles[2];
            for (unsigned h = 0; h < 2; ++h) {
                alone(CHILD + me, "nvnCommandBufferBeginRecording");
                for (unsigned b = 0; b <= i % 4; ++b)
                    call(CHILD + me, "nvnCommandBufferBindUniformBuffer", (uint64_t[8]){h, b, base + i + b, 128});
                call(CHILD + me, "nvnCommandBufferSetTiledCacheAction", (uint64_t[8]){1});
                handles[h] = alone(CHILD + me, "nvnCommandBufferEndRecording");
            }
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
        encoders[i].info = (NvnFrontCommandBufferInfo){.command_size = 64u << 20, .control_size = 1u << 20,
                                                         .control_address = (i + 1) * UINT64_C(0x10000000)};
        encoders[CHILD + i].info = encoders[i].info;
        encoders[CHILD + i].info.control_address += 0x8000000;
        refused[i] = refused[CHILD + i] = 0;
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
        printf("%s encoder %u: %zu operations, %zu bytes, %u calls needed the lock alone\n",
               threads ? "together" : "in turn", i, (size_t)result->recordings[i].count,
               (size_t)result->recordings[i].used, refused[i]);
        assert(refused[i] && refused[i] < 40);
    }
    replay->recordings = NULL; /* the caller compares them */
    assert(replay->list_count == ENCODERS * ((DRAWS + 2) / 3) * 2 && !missing_list_refs);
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
