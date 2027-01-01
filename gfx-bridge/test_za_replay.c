/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Standalone replay regression test. From the repository root on a Vulkan SDK host:
 * clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Igfx-bridge -I. -Ihorizon \
 *     gfx-bridge/test_za_replay.c -o /tmp/test_za_replay && /tmp/test_za_replay
 */
#include <assert.h>
#include "nvn_replay.c"

static bool reject_charge;
/* Guest control memory for the lifetime test. The other tests leave it unset. */
static uint64_t control_address;
static size_t control_used;
uint64_t (*pokopia_now_ns)(void);
volatile unsigned pokopia_debug_flags;

bool nvn_front_get_device_modes(NvnFront *front, uint64_t device, NvnFrontDeviceModes *modes)
{
    (void)front;
    (void)device;
    *modes = (NvnFrontDeviceModes){.window_origin = NVN_FRONT_WINDOW_ORIGIN_UPPER_LEFT,
                                 .depth_mode = NVN_FRONT_DEPTH_NEAR_IS_ZERO};
    return true;
}

/* Direct mesh recording needs neither shader tracing nor a feedback writer. */
bool nvn_front_get_program(NvnFront *front, uint64_t address, NvnFrontProgramInfo *info)
{
    (void)front;
    (void)address;
    (void)info;
    abort();
}

bool pokopia_vk_program_stage(const PokopiaVkProgram *program, NvnShaderStage stage, PokopiaVkProgramStage *info)
{
    (void)program;
    (void)stage;
    (void)info;
    abort();
}

uint32_t nvn_guest_buffer_texel_bytes(uint32_t format)
{
    (void)format;
    abort();
}

bool nvn_front_get_command_buffer(NvnFront *front, uint64_t address, NvnFrontCommandBufferInfo *out)
{
    (void)front;
    (void)address;
    *out = (NvnFrontCommandBufferInfo){.command_size = 262144, .control_size = 1024,
                                        .control_address = control_address, .control_used = control_used};
    return true;
}

bool nvn_front_charge_command_memory(NvnFront *front, uint64_t address, size_t commands, size_t controls)
{
    (void)front;
    (void)address;
    (void)commands;
    if (!reject_charge && control_address)
        control_used += controls;
    return !reject_charge;
}

static unsigned vertex_calls, index_calls;
static VkBuffer bound_buffers[24];
static VkDeviceSize bound_offsets[24];

static VKAPI_ATTR void VKAPI_CALL mock_vertex_bind(VkCommandBuffer command, uint32_t first, uint32_t count,
                                                   const VkBuffer *buffers, const VkDeviceSize *offsets)
{
    (void)command;
    assert(count && first + count <= 24);
    ++vertex_calls;
    memcpy(bound_buffers + first, buffers, count * sizeof *buffers);
    memcpy(bound_offsets + first, offsets, count * sizeof *offsets);
}

static VKAPI_ATTR void VKAPI_CALL mock_index_bind(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset,
                                                  VkIndexType type)
{
    (void)command;
    assert(buffer && offset <= 32 && (type == VK_INDEX_TYPE_UINT16 || type == VK_INDEX_TYPE_UINT32));
    ++index_calls;
}

static void test_input_bindings(void)
{
    PokopiaGenericDraw d = {.binding_count = 6};
    PokopiaInputBindings state = {0};
    const VkBuffer heap = (VkBuffer)(uintptr_t)2, arena = (VkBuffer)(uintptr_t)1;
    VkBuffer buffers[] = {heap, 0, heap, heap, heap, 0};
    VkDeviceSize offsets[] = {0, 16, 32, 48, 64, 80};
    const uint32_t slots[] = {2, 3, 4, 7, 1, 17};
    for (unsigned i = 0; i < d.binding_count; ++i)
        d.bindings[i].binding = slots[i];
    pokopia_bind_streams(&state, NULL, mock_vertex_bind, &d, arena, buffers, offsets);
    assert(vertex_calls == 4);
    for (unsigned i = 0; i < d.binding_count; ++i) {
        assert(bound_buffers[slots[i]] == (buffers[i] ? buffers[i] : arena));
        assert(bound_offsets[slots[i]] == offsets[i]);
    }
    pokopia_bind_streams(&state, NULL, mock_vertex_bind, &d, arena, buffers, offsets);
    assert(vertex_calls == 5); /* slot 17 bypasses the state cache */
    d.binding_count = 3;
    offsets[0] = 96;
    buffers[2] = NULL;
    pokopia_bind_streams(&state, NULL, mock_vertex_bind, &d, arena, buffers, offsets);
    assert(vertex_calls == 7 && bound_offsets[2] == 96 && bound_buffers[4] == arena && bound_offsets[4] == 32);
    state.valid = 0;
    pokopia_bind_streams(&state, NULL, mock_vertex_bind, &d, arena, buffers, offsets);
    assert(vertex_calls == 8);
    for (unsigned i = 0; i < 2; ++i)
        pokopia_bind_indices(&state, NULL, mock_index_bind, heap, 16, VK_INDEX_TYPE_UINT16);
    assert(index_calls == 1);
    pokopia_bind_indices(&state, NULL, mock_index_bind, heap, 16, VK_INDEX_TYPE_UINT32);
    pokopia_bind_indices(&state, NULL, mock_index_bind, heap, 32, VK_INDEX_TYPE_UINT32);
    pokopia_bind_indices(&state, NULL, mock_index_bind, arena, 32, VK_INDEX_TYPE_UINT32);
    assert(index_calls == 4);
}

static void test_recording_storage(void)
{
    NvnReplay *r = calloc(1, sizeof *r);
    assert(r);
    r->next_handle = FIRST_LIST_HANDLE;
    uint64_t x[32] = {123};
    assert(begin_recording(r, x[0]) == NVN_FRONT_HANDLED);
    Recording *first = r->recordings;
    uint64_t value = UINT64_C(0x200000a55a);
    assert(append_payload(r, first, OP_TIMESTAMP, &value, sizeof value));
    first->scissor_set = true;
    reject_charge = true;
    assert(end_recording(r, x) == NVN_FRONT_BOUNDARY);
    assert(r->recordings == first && !r->spare_count && !r->lists);
    reject_charge = false;
    assert(end_recording(r, x) == NVN_FRONT_HANDLED);
    RecordedList *small = find_list(r, x[0]);
    assert(small && small->operations == (uint8_t *)(small + 1));
    assert(small->capacity == small->used && small->bytes == sizeof *small + small->used);
    x[0] = 123;
    assert(begin_recording(r, x[0]) == NVN_FRONT_HANDLED);
    /* its stream is kept for the next recording, empty */
    assert(r->recordings == first && !first->scissor_set && !first->count && !first->used && first->stream);
    for (unsigned i = 0; i < 1024; ++i)
        assert(append_payload(r, first, OP_TIMESTAMP, &value, sizeof value));
    uint8_t *large = first->stream;
    assert(end_recording(r, x) == NVN_FRONT_HANDLED);
    assert(find_list(r, x[0])->operations == large);
    size_t offset = 0, size = 0;
    OperationKind kind;
    const uint8_t *data = next_payload(small, &offset, &kind, &size);
    assert(data && kind == OP_TIMESTAMP && size == sizeof value && !memcmp(data, &value, size));
    assert(r->list_bytes == small->bytes + sizeof *small + r->lists->capacity);
    nvn_replay_destroy(r);
}

static void test_draw_encoding(void)
{
    Draw draw = {.generic = true, .target = 19, .target_count = 1, .color_write_masks = 15};
    /* Battle transition. Attribute 10 consumes stream 8, with all lower
     * streams enabled. Both binding metadata and ranges must round trip. */
    _Static_assert(GENERIC_STREAM_SLOTS >= 9, "battle vertex streams");
    draw.attribute_count = 11;
    for (unsigned i = 0; i < 9; ++i) {
        draw.streams[i] = (BufferRange){0x80000 + i * 4096, 4096};
        draw.stream_info[i] = (NvnFrontVertexStreamInfo){.stride = 16, .divisor = i == 8};
    }
    for (unsigned i = 0; i < 11; ++i)
        draw.attributes[i] = (NvnFrontVertexAttribInfo){.enabled = true, .stream = i < 3 ? 0 : i - 2};
    draw.uniforms[1][13] = (BufferRange){0x42000, 128};
    draw.indirect = 0x7b394b5a40;
    draw.index = (BufferRange){0x7b36626174, 2};
    draw.index_size = 2;
    draw.graphics_storage[0][15] = (BufferRange){0x7b39375e80, 1048576};
    uint64_t packed[DRAW_WORDS];
    const size_t n = pack_draw(&draw, packed);
    assert(n && n < sizeof draw);
    Draw decoded;
    assert(unpack_draw(&decoded, (const uint8_t *)packed, n));
    assert(!memcmp(&draw, &decoded, sizeof draw));
    assert(!unpack_draw(&decoded, (const uint8_t *)packed, n - 8));
    uint8_t unaligned[sizeof packed + 1];
    memcpy(unaligned + 1, packed, n);
    assert(packed_generic_draw(unaligned + 1, n));
    assert(!packed_generic_draw(unaligned + 1, n - 8));
    assert(!packed_generic_draw(unaligned + 1, n + 8));
    if (DRAW_WORDS % 64) {
        packed[DRAW_MASKS] |= UINT64_C(1) << 63;
        assert(!packed_generic_draw((const uint8_t *)packed, n + 8));
    }
    draw.generic = false; /* index_size still occupies the same word */
    size_t ordinary = pack_draw(&draw, packed);
    assert(!packed_generic_draw((const uint8_t *)packed, ordinary));
    /* Exercise each mask bit, including the last partial vector, and
     * preserve raw patterns that would compare equal as floats. */
    memset(&draw, 0, sizeof draw);
    const uint64_t sign = UINT64_C(1) << 63;
    for (size_t i = 0; i < DRAW_WORDS; ++i) {
        memcpy((uint8_t *)&draw + i * 8, &sign, 8);
        size_t size = pack_draw(&draw, packed);
        assert(size == (DRAW_MASKS + 2) * 8);
        assert(packed[1 + i / 64] == (UINT64_C(1) << (i % 64)));
        assert(unpack_draw(&decoded, (const uint8_t *)packed, size));
        assert(!memcmp(&draw, &decoded, sizeof draw));
        assert(!packed_generic_draw((const uint8_t *)packed, size));
        draw.generic = true;
        size = pack_draw(&draw, packed);
        assert(packed_generic_draw((const uint8_t *)packed, size));
        draw.generic = false;
        memset((uint8_t *)&draw + i * 8, 0, 8);
    }
    memset(&draw, 0xff, sizeof draw);
    assert(!pack_draw(&draw, packed));
}

static void test_pass_state(void)
{
    const Draw source = {.generic = true, .target = 12, .target_count = 1, .color_write_masks = 15};
    PassState pass = {0};
    const PassTargets targets = {.count = 4, .colors = {0, 21, 0, 23}, .depth = 31, .depth_layer = 2};
    update_pass(&pass, OP_TARGETS, (const uint8_t *)&targets);
    TextureBinding image = {.stage = NVN_SHADER_FRAGMENT, .handle = 123, .slot = 2};
    update_pass(&pass, OP_PASS_IMAGE, (const uint8_t *)&image);
    const uint32_t mask = 0xf0f0;
    update_pass(&pass, OP_PASS_MASK, (const uint8_t *)&mask);
    const PassDepth depth = {.test = 1, .write = 1, .func = 4};
    update_pass(&pass, OP_PASS_DEPTH, (const uint8_t *)&depth);
    uint8_t coverage = 1;
    update_pass(&pass, OP_PASS_COVERAGE, &coverage);
    Draw a = source;
    bind_pass(&pass, &a);
    assert(!a.target && a.target_count == 4 && a.more_targets[0] == 21 && a.more_targets[2] == 23);
    assert(a.depth_target == 31 && a.depth_layer == 2 && a.depth_func == 4);
    assert(a.state.depth_test && a.state.depth_write && a.color_write_masks == mask);
    assert(a.fragment_image_mask == 4 && a.fragment_images[2] == 123);
    image.handle = 0;
    update_pass(&pass, OP_PASS_IMAGE, (const uint8_t *)&image);
    const uint32_t zero = 0;
    update_pass(&pass, OP_PASS_MASK, (const uint8_t *)&zero);
    const PassTargets next = {.count = 1, .colors = {11}};
    update_pass(&pass, OP_TARGETS, (const uint8_t *)&next);
    assert(a.alpha_to_coverage);
    coverage = 0;
    update_pass(&pass, OP_PASS_COVERAGE, &coverage);
    Draw b = source;
    bind_pass(&pass, &b);
    assert(b.fragment_image_mask == 4 && !b.fragment_images[2]);
    assert(!source.fragment_image_mask && a.fragment_images[2] == 123);
    assert(b.target == 11 && b.target_count == 1 && !b.more_targets[0] && !b.depth_target);
    assert(!b.alpha_to_coverage && a.alpha_to_coverage);
    assert(!b.color_write_masks && !b.state.color_write_mask);
    assert(a.color_write_masks == mask && source.target == 12 && source.color_write_masks == 15);
}

/* A draw list keeps the depth range another thread had set while it was recorded. It must not reach the screen. */
static void test_borrowed_depth_range(void)
{
    PassState pass = first_pass();
    Draw draw = {0};
    draw.state.viewport.maxDepth = 0.0f; /* the sky's 0..0 */
    bind_pass(&pass, &draw);
    assert(draw.state.viewport.minDepth == 0.0f && draw.state.viewport.maxDepth == 1.0f);

    /* A range the game sets in this submit still counts, for the lists after it too. */
    const float sky[2] = {0.0f, 0.0f}, half[2] = {0.25f, 0.5f};
    update_pass(&pass, OP_DEPTH_RANGE, (const uint8_t *)sky);
    draw.state.viewport.maxDepth = 1.0f;
    bind_pass(&pass, &draw);
    assert(draw.state.viewport.maxDepth == 0.0f);
    update_pass(&pass, OP_DEPTH_RANGE, (const uint8_t *)half);
    bind_pass(&pass, &draw);
    assert(draw.state.viewport.minDepth == 0.25f && draw.state.viewport.maxDepth == 0.5f);
}

static void test_uniform_retry(void)
{
    NvnReplay *replay = calloc(1, sizeof *replay);
    assert(replay);
    Recording recording = {.encoder = 1, .device = 2};
    const BufferRange buffers[] = {{0x1000, 16}, {0, 0}, {0x3000, 64}};
    reject_charge = true;
    assert(!record_uniform_ranges(replay, &recording, NVN_SHADER_FRAGMENT, 3, buffers, 3, 32, 0));
    assert(!recording.used && !recording.count);
    reject_charge = false;
    assert(record_uniform_ranges(replay, &recording, NVN_SHADER_FRAGMENT, 3, buffers, 3, 32, 0));
    assert(recording.count == 3);
    RecordedList list = {.operations = recording.stream, .used = recording.used};
    size_t offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        OperationKind kind;
        size_t size;
        const uint8_t *data = next_payload(&list, &offset, &kind, &size);
        assert(data && kind == OP_UNIFORM && size == sizeof(UniformBinding));
        UniformBinding b;
        memcpy(&b, data, size);
        assert(b.slot == 3 + i && b.stage == NVN_SHADER_FRAGMENT);
        assert(b.range.address == buffers[i].address && b.range.size == buffers[i].size);
    }
    assert(offset == list.used);
    free(recording.stream);
    free(replay);
}

static const void *test_read_guest(void *opaque, uint64_t address, size_t size)
{
    (void)opaque;
    (void)size;
    return (const void *)(uintptr_t)address;
}

static void test_ordered_textures(void)
{
    NvnReplay *replay = calloc(1, sizeof *replay);
    assert(replay);
    replay->config.read_guest = test_read_guest;
    uint8_t encoder[0xb0] = {0};
    Recording rec = {.encoder = (uintptr_t)encoder, .device = 2};
    replay->recordings = &rec;
    const uint64_t h = UINT64_C(0x123456789abcdef0);
    uint64_t args[32] = {rec.encoder, NVN_SHADER_FRAGMENT, 17, h};
    assert(bind_texture(replay, args) == NVN_FRONT_HANDLED);
    const size_t previous = rec.used;
    args[3] = 0;
    reject_charge = true;
    assert(bind_texture(replay, args) == NVN_FRONT_BOUNDARY);
    assert(rec.used == previous && rec.count == 1 && rec.textures[NVN_SHADER_FRAGMENT][17] == h);
    reject_charge = false;
    assert(bind_texture(replay, args) == NVN_FRONT_HANDLED);
    assert(rec.count == 2 && rec.textures_bound[NVN_SHADER_FRAGMENT] == (1u << 17));
    RecordedList list = {.operations = rec.stream, .used = rec.used};
    PassState pass = {0};
    size_t offset = 0;
    for (unsigned i = 0; i < rec.count; ++i) {
        OperationKind kind;
        size_t size;
        const uint8_t *data = next_payload(&list, &offset, &kind, &size);
        assert(data && kind == OP_TEXTURE_HANDLE && size == TEXTURE_BINDING_BYTES);
        assert(update_texture_binding(NULL, data) && update_texture_binding(&pass, data));
        uint64_t handles[TEXTURE_SLOTS] = {[1] = 77, [17] = 99};
        apply_texture_bindings(&pass, NVN_SHADER_VERTEX, handles, TEXTURE_SLOTS);
        assert(handles[17] == 99);
        apply_texture_bindings(&pass, NVN_SHADER_FRAGMENT, handles, TEXTURE_SLOTS);
        assert(handles[1] == 77 && handles[17] == (i ? 0 : h));
    }
    assert(offset == list.used);
    free(rec.stream);
    free(replay);
}

static void test_scissor_bounds(void)
{
    const VkExtent2D color = {1920, 1080}, depth = {960, 540};
    const VkExtent2D extent = shared_render_extent(color, depth);
    assert(extent.width == 960 && extent.height == 540);
    VkRect2D full = clip_draw_scissor((VkRect2D){{0, 0}, color}, extent);
    assert(full.extent.width == 960 && full.extent.height == 540);
    VkExtent2D reversed = shared_render_extent(depth, color);
    assert(reversed.width == 960 && reversed.height == 540);
    VkExtent2D mixed = shared_render_extent(color, (VkExtent2D){2048, 720});
    assert(mixed.width == 1920 && mixed.height == 720);
    VkRect2D r = clip_draw_scissor((VkRect2D){{-10, -20}, {100, 60}}, extent);
    assert(!r.offset.x && !r.offset.y && r.extent.width == 90 && r.extent.height == 40);
    r = clip_draw_scissor((VkRect2D){{50, 60}, {UINT32_MAX, UINT32_MAX}}, extent);
    assert(r.offset.x == 50 && r.offset.y == 60 && r.extent.width == 910 && r.extent.height == 480);
    r = clip_draw_scissor((VkRect2D){{-10, 0}, {9, 100}}, extent);
    assert(!r.extent.width && !r.extent.height);
    r = clip_draw_scissor((VkRect2D){{960, 0}, {1, 1}}, extent);
    assert(!r.extent.width && !r.extent.height);
}

static void test_packed_lists(void)
{
    uint8_t a[8192], b[16384];
    Recording source = {.stream = a, .capacity = sizeof a};
    Recording dest = {.stream = b, .capacity = sizeof b};
    uint32_t mask = 0xcd;
    Operation op = {.kind = OP_DRAW, .data.draw = {.generic = true, .target = 84}};
    assert(append_payload(NULL, &source, OP_PASS_MASK, &mask, sizeof mask));
    assert(append_operation(NULL, &source, &op) && !source.aligned_draws);
    RecordedList list = {.operations = a, .used = source.used, .capacity = source.capacity, .count = source.count};
    assert(append_payload(NULL, &dest, OP_PASS_MASK, &mask, sizeof mask));
    assert(append_packed_list(NULL, &dest, &list));
    assert(append_packed_list(NULL, &dest, &list));
    assert(dest.count == 5 && dest.used == 5 + 2 * list.used);
    RecordedList outer = {.operations = b, .used = dest.used, .capacity = dest.capacity, .count = dest.count};
    size_t pos = 0, bytes = 0;
    for (size_t i = 0; i < outer.count; ++i) {
        OperationKind kind;
        const uint8_t *data = next_payload(&outer, &pos, &kind, &bytes);
        assert(data);
        if (i == 2 || i == 4) {
            Draw decoded;
            assert(kind == OP_PACKED_DRAW && unpack_draw(&decoded, data, bytes));
            assert(decoded.generic && decoded.target == 84);
        } else {
            assert(kind == OP_PASS_MASK && bytes == sizeof mask && !memcmp(data, &mask, bytes));
        }
    }
    assert(pos == outer.used);
    assert(append_payload(NULL, &source, OP_DRAW, &op.data.draw, sizeof(Draw)));
    list.aligned_draws = source.aligned_draws;
    assert(list.aligned_draws && !append_packed_list(NULL, &dest, &list));
    list.aligned_draws = false;
    list.capacity = list.used - 1;
    assert(!append_packed_list(NULL, &dest, &list));
    assert(dest.count == 5 && dest.used == pos);
}

static void test_stream_bounds(void)
{
    uint8_t bytes[16] = {0};
    Recording r = {.used = sizeof bytes + 1, .capacity = sizeof bytes, .stream = bytes};
    uint32_t mask = 1;
    assert(!append_payload(NULL, &r, OP_PASS_MASK, &mask, sizeof mask));
    r.used = 0;
    assert(!append_payload(NULL, &r, OP_PASS_MASK, &mask, SIZE_MAX));
    r.stream = NULL;
    assert(!append_payload(NULL, &r, OP_PASS_MASK, &mask, sizeof mask));
    assert(!r.count && !r.used && !r.stream);
    RecordedList list = {.used = 8};
    size_t pos = 0, size = 0;
    OperationKind kind;
    assert(!next_payload(&list, &pos, &kind, &size) && !pos);
}

static void test_single_layer_view(void)
{
    NvnFrontTextureDescriptorInfo desc = {.has_view = true,
        .view = {0, 0, 1, 0, 0, 1, TARGET_2D_ARRAY, 0x3f, 73, 0, 0, 0, 1, 1, 1, 2}};
    desc.texture.create_info.config = (NvnFrontTextureConfig){
        .target = TARGET_2D, .depth = 1, .levels = 1, .format = 73};
    NvnFrontTextureDescriptorInfo copy = desc;
    normalize_single_layer_view(&copy, TARGET_2D_ARRAY);
    assert(copy.view[6] == TARGET_2D);
    copy.view[6] = TARGET_2D_ARRAY;
    assert(!memcmp(copy.view, desc.view, sizeof desc.view));
    normalize_single_layer_view(&copy, TARGET_CUBE);
    assert(copy.view[6] == TARGET_2D_ARRAY);
    copy.view[0] = 1;
    normalize_single_layer_view(&copy, TARGET_2D_ARRAY);
    assert(copy.view[6] == TARGET_2D_ARRAY);
    copy.view[0] = 0;
    copy.view[2] = 2;
    normalize_single_layer_view(&copy, TARGET_2D_ARRAY);
    assert(copy.view[6] == TARGET_2D_ARRAY);
}

static void test_sampled_aspects(void)
{
    const VkImageAspectFlags both = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    NvnFrontTextureDescriptorInfo d = {.has_view = true};
    VkImageAspectFlags view;
    d.view[7] = 0x50; /* explicit stencil */
    assert(sampled_aspect(&d, both, &view) && view == VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(!sampled_aspect(&d, VK_IMAGE_ASPECT_DEPTH_BIT, &view));
    assert(sampled_aspect(&d, VK_IMAGE_ASPECT_COLOR_BIT, &view) && !view);
    d.texture.create_info.config.depth_stencil_mode = 1;
    assert(sampled_aspect(&d, both, &view) && !view);
    d.view[7] = 0x10; /* explicit depth */
    assert(sampled_aspect(&d, both, &view) && view == VK_IMAGE_ASPECT_DEPTH_BIT);
    d.view[7] = 0x90; /* reserved */
    assert(!sampled_aspect(&d, both, &view));
    d.has_view = false;
    assert(sampled_aspect(&d, both, &view) && !view);
}

static void test_cube_placeholder(void)
{
    NvnFrontTextureConfig config = {.width = 16, .height = 16, .format = 0x49};
    assert(neutral_cube_signature(&config, VK_FORMAT_BC4_UNORM_BLOCK));
    assert(!neutral_cube_signature(&config, VK_FORMAT_BC4_SNORM_BLOCK));
    config.height = 32;
    assert(!neutral_cube_signature(&config, VK_FORMAT_BC4_UNORM_BLOCK));
    config.width = 32;
    assert(neutral_cube_signature(&config, VK_FORMAT_BC4_UNORM_BLOCK));
    assert(!neutral_cube_signature(&config, VK_FORMAT_BC4_SNORM_BLOCK));
    config.width = config.height = 64;
    assert(!neutral_cube_signature(&config, VK_FORMAT_BC4_UNORM_BLOCK));
    config.width = config.height = 32;
    config.format = 0x4d;
    assert(!neutral_cube_signature(&config, VK_FORMAT_BC4_UNORM_BLOCK));
    assert(neutral_cube_signature(&config, VK_FORMAT_BC7_UNORM_BLOCK));
}

static void check_narration_inputs(const char *hash)
{
    Draw record = {.fragment_textures = {17, 23, 29, 33}};
    uint32_t params[2] = {0};
    PokopiaGenericDraw draw = {.uniform_count = 1, .uniforms = {{22, {params, sizeof params}}}};
    assert(fragment_sample_handle(&record, &draw, hash, 1) == 17);
    assert(fragment_sample_handle(&record, &draw, hash, 2) == 17);
    assert(fragment_sample_handle(&record, &draw, hash, 3) == 33);
    assert(fragment_sample_handle(&record, &draw, "other", 1) == 23);
    params[1] = 0x80000000u;
    assert(fragment_sample_handle(&record, &draw, hash, 1) == 17);
    params[1] = 0x3f800000u;
    assert(fragment_sample_handle(&record, &draw, hash, 2) == 29);
    params[1] = 0x7fc00000u;
    assert(fragment_sample_handle(&record, &draw, hash, 1) == 23);
    params[1] = 0;
    draw.uniforms[0].data.bytes = 4;
    assert(fragment_sample_handle(&record, &draw, hash, 1) == 23);
    draw.uniform_count = 0;
    assert(fragment_sample_handle(&record, &draw, hash, 2) == 29);
}

static void test_narration_inputs(void)
{
    check_narration_inputs("095e6de36398102d");
    check_narration_inputs("77b663b3b85ee276");
}

static void test_bloom_inputs(void)
{
    const char *bloom = "0adde9799609e8c4";
    PokopiaVkTexture source = {.format = VK_FORMAT_B10G11R11_UFLOAT_PACK32};
    PokopiaGenericDraw draw = {.texture_count = 1};
    draw.textures[0] = (PokopiaGenericTexture){.texture = &source, .binding = 128};
    PokopiaGenericTexture out = {.binding = 129};
    assert(!bloom_zero_input(&draw, "another shader", 1, &out));
    assert(!bloom_zero_input(&draw, bloom, 0, &out));
    assert(!bloom_zero_input(&draw, bloom, 2, &out));
    assert(bloom_zero_input(&draw, bloom, 1, &out));
    assert(out.texture == &source && out.binding == 129);
    assert(!memcmp(out.swizzle, (const uint8_t[]){0, 0, 0, 1}, 4));
    assert(!draw.textures[0].swizzle[3]);
    out.binding = 130;
    assert(bloom_zero_input(&draw, bloom, 2, &out) && out.binding == 130);
    source.format = VK_FORMAT_R32_SFLOAT;
    assert(!bloom_zero_input(&draw, bloom, 2, &out));
}

static void test_particle_mesh(void)
{
    uint8_t stream[60] = {0}, *data = NULL;
    stream[20] = 27;
    stream[40] = 53;
    const uint16_t indices[] = {0xffff, 1, 0, 1};
    PokopiaGenericDraw d = {.index_count = 3, .first_index = 1, .base_vertex = 1,
        .vertex_shader.hash = "3ce33b8eeb056ddc", .index_type = VK_INDEX_TYPE_UINT16,
        .indices = {indices, sizeof indices}, .binding_count = 2, .instance_count = 4};
    d.bindings[0].stride = 20;
    d.bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
    d.streams[0] = (PokopiaLiveDrawSpan){stream, sizeof stream};
    PokopiaGenericDraw out;
    assert(expand_particle_mesh(&d, &out, &data, false) && data);
    assert(out.transient_mesh && !d.transient_mesh);
    assert(out.vertex_count == 3 && !out.index_count && !out.first_index && !out.base_vertex);
    assert(out.bindings[0].stride == 32 && out.streams[0].bytes == 96 && out.instance_count == 4);
    assert(data[0] == 53 && data[32] == 27 && data[64] == 53);
    free(data);
    data = NULL;
    d.base_vertex = 2;
    assert(!expand_particle_mesh(&d, &out, &data, false) && !data);
    d.base_vertex = -1;
    assert(!expand_particle_mesh(&d, &out, &data, false) && !data);
    d.first_index = UINT32_MAX;
    assert(!expand_particle_mesh(&d, &out, &data, false) && !data);
    uint32_t wide[] = {1, 0, 1};
    uint8_t larger[48] = {0};
    larger[47] = 0x43;
    d.vertex_shader.hash = "413eefe35b70764f";
    d.base_vertex = d.first_index = 0;
    d.indices = (PokopiaLiveDrawSpan){wide, sizeof wide};
    d.streams[0] = (PokopiaLiveDrawSpan){larger, sizeof larger};
    d.bindings[0].stride = 24;
    d.index_type = VK_INDEX_TYPE_UINT32;
    assert(expand_particle_mesh(&d, &out, &data, false) && data);
    assert(data[23] == 0x43 && data[55] == 0 && data[87] == 0x43);
    free(data);
    data = NULL;
    d.vertex_shader.hash = "unrelated";
    assert(expand_particle_mesh(&d, &out, &data, false) && !data);
    assert(expand_particle_mesh(&d, &out, &data, true) && data);
    assert(out.vertex_count == 3 && !out.index_count && data[23] == 0x43);
    free(data);
    data = NULL;
    /* The half-resolution hit effect has eight instance inputs after a
     * 16-byte mesh. Don't read the next vertex into the padding. */
    d.bindings[0].stride = 16;
    d.binding_count = 9;
    for (unsigned i = 1; i < d.binding_count; ++i)
        d.bindings[i].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
    larger[31] = 0x57;
    larger[32] = 0x19;
    assert(expand_particle_mesh(&d, &out, &data, true) && data);
    assert(out.binding_count == 9 && out.bindings[0].stride == 32 && out.vertex_count == 3);
    assert(data[15] == 0x57 && !data[16] && !data[31]);
    free(data);
    data = NULL;
    d.bindings[1].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    assert(expand_particle_mesh(&d, &out, &data, true) && !data);
}

static RecordedList *add_trim_list(NvnReplay *r, unsigned i, size_t bytes)
{
    RecordedList *p = calloc(1, sizeof *p);
    assert(p);
    p->handle = FIRST_LIST_HANDLE + 8 * i;
    p->bytes = bytes;
    p->operations = (uint8_t *)(p + 1);
    p->next = r->lists;
    if (r->lists)
        r->lists->pprev = &p->next;
    else
        r->tail = p;
    p->pprev = &r->lists;
    r->lists = p;
    RecordedList **bucket = handle_bucket(r, p->handle);
    p->hash_next = *bucket;
    *bucket = p;
    ++r->list_count;
    r->list_bytes += p->bytes;
    return p;
}

static void test_incremental_trim(void)
{
    NvnReplay *r = calloc(1, sizeof *r);
    assert(r);
    r->use_clock = 100000;
    r->next_handle = FIRST_LIST_HANDLE + 8 * 380;
    /* Account for the stream sizes without allocating 190 MiB of data. */
    for (unsigned i = 0; i < 380; ++i) {
        RecordedList *p = add_trim_list(r, i, 512u << 10);
        p->pinned = i == 0;
        p->scene_list = i == 1;
    }
    trim_lists(r);
    assert(r->list_count == 380 - LIST_TRIM_VISITS + 2);
    assert(r->trim.remaining == 380 - LIST_TRIM_VISITS);
    const size_t scene = r->trim.scene;
    assert(scene == LIST_TRIM_TARGET / 4 - (512u << 10));
    trim_lists(r);
    assert(r->trim.scene == scene);
    assert(find_list(r, FIRST_LIST_HANDLE) && find_list(r, FIRST_LIST_HANDLE + 8));
    assert(!find_list(r, FIRST_LIST_HANDLE + 16));
    trim_lists(r);
    assert(!r->trim.remaining && r->list_bytes == LIST_TRIM_TARGET);
    r->list_bytes += 20u << 20;
    trim_lists(r);
    assert(r->list_bytes == LIST_TRIM_TARGET && !r->trim.remaining);
    size_t before = r->list_count;
    evict_lists_for_heap(r);
    assert(r->list_count == before / 2 && find_list(r, FIRST_LIST_HANDLE));
    while (r->lists)
        remove_list(r, &r->lists);
    free(r);
}

static void test_late_skinning_lists(void)
{
    NvnReplay *r = calloc(1, sizeof *r);
    assert(r);
    r->use_clock = 2000000;
    r->next_handle = FIRST_LIST_HANDLE + 8 * 1951286;
    /* The first ten writers were recorded at load and first called when
     * the runner changed detail level. Give the sweep room for exactly
     * that set. A second set must not bypass the cache limit. */
    for (unsigned i = 0; i < 90; ++i) {
        RecordedList *p = add_trim_list(r, i, 512);
        p->count = 1;
        p->feedback_list = i < 20 || i == 30;
    }
    const size_t target = 32 * 10 * 512;
    ListTrim trim = begin_list_trim(r, target);
    assert(trim.feedback + trim.meshes + trim.reuse == target / 3);
    evict_lists(r, &trim, 70, SIZE_MAX, 6);
    assert(trim.feedback == 4 * 512 && r->list_count == 90);
    evict_lists(r, &trim, 70, SIZE_MAX, SIZE_MAX);
    assert(!trim.feedback && r->list_count == 70);
    for (unsigned i = 0; i < 30; ++i)
        assert(!!find_list(r, FIRST_LIST_HANDLE + 8 * i) == (i < 10));
    /* Failed allocation can still reclaim the protected entries. */
    ListTrim emergency = begin_list_trim(r, 0);
    assert(!emergency.feedback);
    evict_lists(r, &emergency, 69, SIZE_MAX, 1);
    assert(r->list_count == 69 && !find_list(r, FIRST_LIST_HANDLE + 8 * 30));
    while (r->lists)
        remove_list(r, &r->lists);
    free(r);
}

static void test_late_skinned_meshes(void)
{
    /* A 1,512-vertex mesh from the PS5 feedback trace. Different passes
     * can bind different targets while sharing all three streams. */
    Draw draw = {.attribute_count = 4, .state.index_count = 6000,
        .streams = {{0x10000, 18144}, {0x20000, 6048}, {0x30000, 6048}},
        .stream_info = {{.stride = 12}, {.stride = 4}, {.stride = 4}},
        .attributes = {{34, 0, 0, true}, {105, 0, 1, true}, {0}, {105, 0, 2, true}}};
    assert(skinned_mesh_draw(&draw));
    draw.streams[2].size -= 4;
    assert(!skinned_mesh_draw(&draw));
    draw.streams[2].size += 4;
    draw.stream_info[0].stride = 36;
    assert(!skinned_mesh_draw(&draw));
    draw.stream_info[0].stride = 12;
    draw.stream_info[1].divisor = 1;
    assert(!skinned_mesh_draw(&draw));
    draw.stream_info[1].divisor = 0;
    draw.attributes[3].enabled = false;
    assert(!skinned_mesh_draw(&draw));
    draw.attributes[3].enabled = true;
    draw.indirect = 0x40000;
    assert(!skinned_mesh_draw(&draw));
    draw.indirect = 0;

    NvnReplay *r = calloc(1, sizeof *r);
    assert(r);
    r->use_clock = 65000000;
    r->next_handle = FIRST_LIST_HANDLE + 8 * 30185333;
    /* At this age the general reuse heuristic has expired. A full
     * reader allowance must leave space for the animation writers. */
    for (unsigned i = 0; i < 110; ++i) {
        RecordedList *p = add_trim_list(r, i, 768);
        p->count = 2;
        p->uses = i % 2 ? REUSE_THRESHOLD : 0;
        p->skinned_mesh = i < 34 && skinned_mesh_draw(&draw);
        p->feedback_list = i >= 34 && i < 44;
    }
    ListTrim trim = begin_list_trim(r, 32 * 33 * 768);
    evict_lists(r, &trim, 100, SIZE_MAX, 33);
    assert(!trim.meshes && trim.feedback == 33 * 768);
    evict_lists(r, &trim, 100, SIZE_MAX, SIZE_MAX);
    for (unsigned i = 0; i < 53; ++i)
        assert(!!find_list(r, FIRST_LIST_HANDLE + 8 * i) == (i < 33 || (i >= 34 && i < 44)));
    while (r->lists)
        remove_list(r, &r->lists);
    free(r);
}

static void test_character_replay_after_trim(void)
{
    NvnReplay *r = calloc(1, sizeof *r);
    assert(r);
    r->config.read_guest = test_read_guest;
    r->next_handle = FIRST_LIST_HANDLE;
    /* Record eleven parts in three passes. Exercise the actual recorder
     * and packed command stream, without assigning any retention flags. */
    uint64_t handles[33];
    for (unsigned i = 0; i < 33; ++i) {
        assert(begin_recording(r, 1) == NVN_FRONT_HANDLED);
        Recording *rec = r->recordings;
        rec->program[0] = 1;
        rec->program[1] = 2;
        rec->raster_bound = 15;
        rec->polygon_mode = 2;
        rec->attribute_count = rec->stream_count = 4;
        const unsigned stride[] = {12, 4, 4, 28};
        const unsigned stream[] = {0, 1, 3, 2};
        for (unsigned k = 0; k < 4; ++k) {
            rec->streams[k].stride = stride[k];
            rec->vertex[k] = (BufferRange){0x10000 + 0x10000 * k, (512 + i % 11) * stride[k]};
            rec->attributes[k] = (NvnFrontVertexAttribInfo){k ? 105 : 34, 0, stream[k], true};
        }
        uint64_t x[32] = {1, 4, 1, 600 + 3 * i, 0x60000};
        assert(record_draw_general(r, x, true, false, false, false) == NVN_FRONT_HANDLED);
        assert(end_recording(r, x) == NVN_FRONT_HANDLED);
        handles[i] = x[0];
    }
    /* Age the handles and force a normal sweep. Account for the bytes
     * of large unrelated lists without allocating their contents. */
    for (unsigned i = 33; i < 219; ++i)
        add_trim_list(r, i, 1u << 20);
    r->next_handle = FIRST_LIST_HANDLE + 8 * 30185333;
    r->use_clock += 65000000;
    do {
        trim_lists(r);
    } while (r->trim.remaining);
    assert(r->list_bytes <= LIST_TRIM_TARGET);
    for (unsigned i = 0; i < 242; ++i) {
        uint64_t x[32] = {1, 33, (uintptr_t)handles};
        assert(begin_recording(r, 1) == NVN_FRONT_HANDLED);
        assert(call_commands(r, x, false) == NVN_FRONT_HANDLED);
        assert(r->recordings->count == 33 && !r->recordings->recorded_skinned_mesh);
        assert(end_recording(r, x) == NVN_FRONT_HANDLED);
    }
    assert(!missing_list_refs);
    nvn_replay_destroy(r);
}

/* Record one list of `ops` uniform binds at a guest control address. */
static uint64_t record_at(NvnReplay *r, uint64_t address, unsigned ops)
{
    control_address = address;
    control_used = 0;
    uint64_t x[32] = {1};
    assert(begin_recording(r, 1) == NVN_FRONT_HANDLED);
    const UniformBinding binding = {0};
    for (unsigned i = 0; i < ops; ++i)
        assert(append_payload(r, r->recordings, OP_UNIFORM, &binding, sizeof binding));
    assert(end_recording(r, x) == NVN_FRONT_HANDLED);
    return x[0];
}

static void age_and_trim(NvnReplay *r, unsigned filler)
{
    r->next_handle += 8 * UINT64_C(31538900);
    r->use_clock += 65000000;
    const unsigned first = (unsigned)handle_sequence(r->next_handle);
    for (unsigned i = 0; i < filler; ++i)
        add_trim_list(r, first + i, 1u << 20);
    r->next_handle += 8 * (uint64_t)filler;
    r->use_clock += 1000;
    do {
        trim_lists(r);
    } while (r->trim.remaining);
    assert(r->list_bytes <= LIST_TRIM_TARGET);
}

/* A command handle lives as long as its guest control memory. Walking up to
 * a character after a long idle calls lists recorded at load, 31.5 million
 * recordings earlier, that no usage heuristic would have kept. */
static void test_list_lifetime(void)
{
    enum { LOADED = 200, RING = 8, BLOCK = 0x400 };
    const uint64_t loaded = 0x100000, ring = 0x4000000;
    NvnReplay *r = calloc(1, sizeof *r);
    assert(r);
    r->config.read_guest = test_read_guest;
    r->next_handle = FIRST_LIST_HANDLE;
    uint64_t handles[LOADED], frame[RING * 4];
    for (unsigned i = 0; i < LOADED; ++i)
        handles[i] = record_at(r, loaded + i * BLOCK, 3 + i % 5);
    for (unsigned i = 0; i < RING * 4; ++i)
        frame[i] = record_at(r, ring + i % RING * BLOCK, 3);
    /* Only the last turn of the frame ring is still callable. */
    for (unsigned i = 0; i < RING * 4; ++i)
        assert(find_list(r, frame[i])->overwritten == (i < RING * 3));
    age_and_trim(r, 190);
    for (unsigned i = 0; i < LOADED; ++i)
        assert(find_list(r, handles[i]) && !find_list(r, handles[i])->overwritten);
    for (unsigned i = 0; i < RING * 4; ++i)
        assert(!!find_list(r, frame[i]) == (i >= RING * 3));
    control_address = ring;
    control_used = 0;
    uint64_t x[32] = {1, LOADED, (uintptr_t)handles};
    assert(begin_recording(r, 1) == NVN_FRONT_HANDLED);
    assert(call_commands(r, x, false) == NVN_FRONT_HANDLED);
    assert(end_recording(r, x) == NVN_FRONT_HANDLED);
    assert(!missing_list_refs);

    /* New assets written over a loaded block end that list only. A longer
     * recording that merely runs across a block's first record counts. */
    record_at(r, loaded + 5 * BLOCK, 1);
    assert(find_list(r, handles[5])->overwritten && !find_list(r, handles[5])->home);
    reuse_control_memory(r, loaded + 7 * BLOCK - 16, 32);
    assert(find_list(r, handles[7])->overwritten);
    reuse_control_memory(r, loaded + 9 * BLOCK + 8, BLOCK - 8);
    age_and_trim(r, 190);
    for (unsigned i = 0; i < LOADED; ++i)
        assert(!!find_list(r, handles[i]) == (i != 5 && i != 7));

    /* The reserve is still bounded, and a heap emergency ignores it. */
    const ListTrim trim = begin_list_trim(r, LIST_TRIM_TARGET);
    assert(trim.live + trim.scene + trim.feedback + trim.meshes + trim.reuse <= LIST_TRIM_TARGET / 8 * 7);
    r->use_clock += 65000000;
    evict_lists_for_heap(r);
    assert(r->list_count < LOADED);
    nvn_replay_destroy(r);
    control_address = control_used = 0;
}

static void test_missing_list_report(void)
{
    NvnReplay *r = calloc(1, sizeof *r);
    FILE *log = tmpfile();
    assert(r && log);
    r->next_handle = FIRST_LIST_HANDLE + 8 * 1951286;
    report_list_miss(r, FIRST_LIST_HANDLE, false, 0, 1);
    report_list_miss(r, FIRST_LIST_HANDLE, true, 0, 1);
    nvn_replay_report_skips(NULL);
    nvn_replay_report_skips(log);
    report_list_miss(r, FIRST_LIST_HANDLE, false, 0, 1);
    nvn_replay_report_skips(log);
    rewind(log);
    char line[32768];
    assert(fgets(line, sizeof line, log) && strstr(line, " missing_list_refs=2"));
    assert(fgets(line, sizeof line, log) && strstr(line, " missing_list_refs=1"));
    fclose(log);
    free(r);
}

static void test_scene_lists(void)
{
    NvnReplay *replay = calloc(1, sizeof *replay);
    assert(replay);
    replay->next_handle = LEGACY_LIST_END - 8192;
    assert(!mark_scene_lists(replay)); /* bootstrap */
    replay->next_handle += 512;
    assert(!mark_scene_lists(replay)); /* ordinary frame */
    RecordedList first = {.handle = replay->next_handle, .count = 10, .bytes = 4096};
    RecordedList empty = {.handle = first.handle + 8, .bytes = 100};
    RecordedList large = {.handle = first.handle + 16, .count = 10, .bytes = 4097};
    RecordedList last = {.handle = EXTENDED_LIST_BASE, .count = 1, .bytes = 256};
    *handle_bucket(replay, first.handle) = &first;
    *handle_bucket(replay, empty.handle) = &empty;
    *handle_bucket(replay, large.handle) = &large;
    *handle_bucket(replay, last.handle) = &last;
    replay->next_handle = EXTENDED_LIST_BASE + 512;
    assert(mark_scene_lists(replay) == 2);
    assert(first.scene_list && last.scene_list && !empty.scene_list && !large.scene_list);
    assert(!mark_scene_lists(replay));
    RecordedList later = {.handle = replay->next_handle + 8 * 2000, .count = 2, .bytes = 488};
    RecordedList outside = {.handle = replay->next_handle + 8 * 4096, .count = 2, .bytes = 488};
    *handle_bucket(replay, later.handle) = &later;
    *handle_bucket(replay, outside.handle) = &outside;
    size_t added = 0;
    for (unsigned frame = 0; frame < 12; ++frame) {
        replay->next_handle += 8 * 384;
        added += mark_scene_lists(replay);
    }
    assert(added == 1 && later.scene_list && !outside.scene_list);
    assert(!replay->scene_remaining);
    free(replay);
}

static void test_delayed_second_call(void)
{
    uint8_t first = OP_PASS_DEPTH;
    RecordedList list = {.handle = FIRST_LIST_HANDLE, .count = 23, .bytes = 1631,
                         .used = 1, .operations = &first, .uses = 1};
    const uint64_t late = FIRST_LIST_HANDLE + 8 * 260231;
    assert(retain_small_list(&list, late));
    assert(!retain_small_list(&list, FIRST_LIST_HANDLE + 8 * 524289));
    list.uses = 0;
    assert(!retain_small_list(&list, late));
    assert(retain_small_list(&list, FIRST_LIST_HANDLE + 8 * 131072));
    list.uses = 1;
    first = OP_UNIFORM;
    assert(!retain_small_list(&list, late));
    list.count = 2;
    assert(retain_small_list(&list, late));
    list.bytes = 4097;
    assert(!retain_small_list(&list, late));
    list.bytes = 786;
    first = OP_COPY;
    assert(!retain_small_list(&list, late));
    list.count = 0;
    assert(!retain_small_list(&list, FIRST_LIST_HANDLE + 8));
    const uint64_t after_broadcast = FIRST_LIST_HANDLE + UINT64_C(8) * 4142063;
    list.uses = REUSE_THRESHOLD;
    assert(!retain_frequent_list(&list, after_broadcast));
    list.count = 2;
    assert(retain_frequent_list(&list, after_broadcast));
    assert(!retain_frequent_list(&list, FIRST_LIST_HANDLE + (UINT64_C(8) << 23) + 8));
    list.bytes = 4097;
    assert(!retain_frequent_list(&list, after_broadcast));
    list.bytes = 4096;
    --list.uses;
    assert(!retain_frequent_list(&list, after_broadcast));
}

static void test_compute_submit(void)
{
    const unsigned cp = NVN_SHADER_COMPUTE;
    PassState first = {0}, next = {0};
    first.uniform_mask[cp] = 1u << 5;
    first.uniforms[cp][5] = (BufferRange){0x5000, 320};
    first.texture_mask[cp] = 1u << 4;
    first.textures[cp][4] = 123;
    first.texture_mask[NVN_SHADER_FRAGMENT] = 3;
    ComputeBindings saved;
    save_compute_bindings(&saved, &first, 1, 2);
    restore_compute_bindings(&next, &saved, 2, 2);
    restore_compute_bindings(&next, &saved, 1, 3);
    assert(!next.uniform_mask[cp] && !next.texture_mask[cp]);
    restore_compute_bindings(&next, &saved, 1, 2);
    assert(next.uniform_mask[cp] == 32 && next.uniforms[cp][5].size == 320);
    assert(next.texture_mask[cp] == 16 && next.textures[cp][4] == 123);
    assert(!next.texture_mask[NVN_SHADER_FRAGMENT]);
    next.uniforms[cp][5] = (BufferRange){0};
    next.textures[cp][4] = 0;
    assert(saved.textures[4] == 123 && saved.uniforms[5].address);
    save_compute_bindings(&saved, &next, 1, 2);
    restore_compute_bindings(&first, &saved, 1, 2);
    assert(first.texture_mask[cp] == 16 && !first.textures[cp][4]);
    assert(first.uniform_mask[cp] == 32 && !first.uniforms[cp][5].address);
}

static void test_particle_depth(void)
{
    uint32_t words[24] = {0};
    PokopiaLiveDrawSpan params = {words, sizeof words};
    words[23] = 5;
    assert(inactive_particle_depth(true, params));
    assert(!inactive_particle_depth(false, params));
    assert(!inactive_particle_depth(true, (PokopiaLiveDrawSpan){words, sizeof words - 1}));
    assert(!inactive_particle_depth(true, (PokopiaLiveDrawSpan){0}));
    words[23] |= 2;
    assert(!inactive_particle_depth(true, params));
}

static void test_storage_outputs(void)
{
    NvnFrontTextureInfo info = {0};
    info.create_info.config = (NvnFrontTextureConfig){.target = TARGET_2D_ARRAY, .levels = 1,
        .depth = 3, .format = 0x3f};
    uint32_t layer = 8, level = 9;
    assert(select_target_layer(NULL, 0, &info, &layer, &level) && layer == 0 && level == 0);
    info.create_info.config.depth = 2;
    assert(!select_target_layer(NULL, 0, &info, &layer, &level));
    info.create_info.config.depth = 3;
    info.create_info.config.format = FORMAT_RGBA8;
    assert(!select_target_layer(NULL, 0, &info, &layer, &level));
    PokopiaVkTexture array = {.format = VK_FORMAT_B10G11R11_UFLOAT_PACK32, .array_layers = 3};
    PokopiaGenericDraw draw = {.target = &array, .color_count = 8, .extent = {480, 270},
        .fragment_image = &array, .fragment_shader.hash = "2a954f5f33551297"};
    select_storage_output(&draw);
    assert(draw.target == &array);
    draw.fragment_shader.hash = "48888f26f34246cf";
    draw.more_targets[1] = &array;
    select_storage_output(&draw);
    assert(draw.target == &array);
    draw.more_targets[1] = NULL;
    select_storage_output(&draw);
    assert(!draw.target && !draw.color_count && draw.fragment_image == &array);
    assert(draw.extent.width == 480 && draw.extent.height == 270);
}

/* Objects the game freed or remade between recording a list, submitting it and the worker's turn. */
static uint64_t live_sync_owner = 2;
static void *live_sync;
static unsigned syncs_run;
uint64_t pokopia_vk_guest_write_epoch;
bool nvn_front_resolve_pool(const NvnFront *front, uint64_t device, uint64_t address, size_t size, NvnFrontPoolHit *hit)
{
    return false;
}
bool nvn_front_get_sync(NvnFront *front, uint64_t address, void **native)
{
    (void)front;
    if (address != (uintptr_t)&live_sync_owner)
        return false;
    *native = live_sync;
    return true;
}
bool nvn_front_get_texture(NvnFront *front, uint64_t address, NvnFrontTextureInfo *info)
{
    (void)front, (void)address, (void)info;
    return false;
}
static bool count_sync(void *opaque, void *native, bool wait)
{
    (void)opaque;
    assert(native == live_sync && !wait);
    ++syncs_run;
    return true;
}
static void test_lost_objects(void)
{
    static uint8_t stream[4096];
    int old_sync, new_sync;
    live_sync = &new_sync;
    Recording rec = {.stream = stream, .capacity = sizeof stream};
    const uint64_t address = (uintptr_t)&live_sync_owner;
    const Operation operations[] = {
        {.kind = OP_CLEAR, .data.clear = {.address = 0x1000, .native = &old_sync}}, /* texture freed */
        {.kind = OP_SYNC, .data.sync = {address, &old_sync, false}},                /* fence remade */
        {.kind = OP_SYNC, .data.sync = {address, &new_sync, false}},                /* must still run */
    };
    for (unsigned i = 0; i < 3; ++i)
        assert(append_operation(NULL, &rec, &operations[i]));
    RecordedList list = {.operations = stream, .used = rec.used, .capacity = rec.capacity, .count = rec.count, .device = 2};
    NvnReplay *replay = calloc(1, sizeof *replay);
    assert(replay);
    replay->config.read_guest = test_read_guest;
    replay->config.sync = count_sync;
    assert(run_list(replay, 2, &list, NULL) == NVN_FRONT_HANDLED && !syncs_run); /* the submit check lets it through */
    PassState pass = {0};
    assert(run_list(replay, 2, &list, &pass) == NVN_FRONT_HANDLED && syncs_run == 1);
    free(replay);
}

int main(void)
{
    test_lost_objects();
    test_storage_outputs();
    test_compute_submit();
    test_incremental_trim();
    test_late_skinning_lists();
    test_late_skinned_meshes();
    test_character_replay_after_trim();
    test_list_lifetime();
    test_missing_list_report();
    test_scene_lists();
    test_delayed_second_call();
    test_particle_depth();
    test_particle_mesh();
    test_bloom_inputs();
    test_cube_placeholder();
    test_narration_inputs();
    test_single_layer_view();
    test_sampled_aspects();
    test_packed_lists();
    test_stream_bounds();
    test_scissor_bounds();
    test_draw_encoding();
    test_input_bindings();
    test_recording_storage();
    test_pass_state();
    test_borrowed_depth_range();
    test_uniform_retry();
    test_ordered_textures();
    puts("Z-A stream bounds, scissor, draw encoding, pass state, uniform retry and ordered textures passed");
    return 0;
}
