/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "vi_adapter.h"

#include <string.h>

/* Call ids, in the order of ViAdapterConfig.calls (the game API's vi_calls). The addresses come from the game's
 * SDK by export name (sdk-bringup/graphics-sites.py). vi2 uses the original console GraphicsSupervisor session,
 * which host graphics initialization replaces. */
enum {
    VI_INITIALIZE = 1,
    VI_FINALIZE,
    VI_OPEN_DEFAULT_DISPLAY,
    VI_CLOSE_DISPLAY,
    VI_CREATE_LAYER,
    VI_DESTROY_LAYER,
    VI_GET_NATIVE_WINDOW,
    VI_SET_DISPLAY_VRR,
    VI_SET_EXTENDED_LUMINANCE,
    VI_SET_STANDARD_LUMINANCE,
    STREAMPLAY_CREATE_INDIVIDUAL_DISPLAYS,
    STREAMPLAY_GET_NATIVE_WINDOW,
    VI_OPERATION_FAILED = 0x272,
    VI_INVALID_ARGUMENT = 0xc72,
    VI_LAYER_IDENTITY = 0x100,
    VI_WINDOW_IDENTITY = 0x200,
};

static const struct {
    uint32_t offset;
    const char *name;
} calls[] = {
    {VI_INITIALIZE, "nn::vi::Initialize"},
    {VI_FINALIZE, "nn::vi::Finalize"},
    {VI_OPEN_DEFAULT_DISPLAY, "nn::vi::OpenDefaultDisplay"},
    {VI_CLOSE_DISPLAY, "nn::vi::CloseDisplay"},
    {VI_CREATE_LAYER, "nn::vi::CreateLayer"},
    {VI_DESTROY_LAYER, "nn::vi::DestroyLayer"},
    {VI_GET_NATIVE_WINDOW, "nn::vi::GetNativeWindow"},
    {VI_SET_DISPLAY_VRR, "nn::vi::SetDisplayVrrCapability"},
    {VI_SET_EXTENDED_LUMINANCE, "nn::vi::SetLayerNextHdrExtendedContentLuminanceRangeMetadata"},
    {VI_SET_STANDARD_LUMINANCE, "nn::vi::SetLayerNextHdrStandardContentLuminanceRangeMetadata"},
    {STREAMPLAY_CREATE_INDIVIDUAL_DISPLAYS, "nn::streamplay::CreateIndividualDisplays"},
    {STREAMPLAY_GET_NATIVE_WINDOW, "nn::streamplay::GetNativeWindowHandle"},
};
_Static_assert(sizeof calls / sizeof calls[0] == VI_ADAPTER_CALL_COUNT, "calls[] follows ViAdapterConfig.calls");

bool vi_adapter_init(ViAdapter *adapter, const ViAdapterConfig *config)
{
    if (!adapter || adapter->config.sdk_base || !config || !config->sdk_base ||
        !config->guest_object_base || (config->guest_object_base & 7) ||
        config->guest_object_base > UINT64_MAX - VI_WINDOW_IDENTITY ||
        !config->graphics_ready || !config->query_output || !config->write_guest)
        return false;
    *adapter = (ViAdapter){.config = *config, .lowest_call = UINT64_MAX};
    for (int i = 0; i < VI_ADAPTER_CALL_COUNT; ++i) {
        const uint64_t call = config->calls[i];
        if (call && call < adapter->lowest_call)
            adapter->lowest_call = call;
        if (call > adapter->highest_call)
            adapter->highest_call = call;
    }
    return true;
}

static bool query_output(const ViAdapter *adapter, ViAdapterOutput *output)
{
    ViAdapterOutput current = {0};
    if (!adapter->initialize_count || !adapter->config.graphics_ready(adapter->config.opaque) ||
        !adapter->config.query_output(adapter->config.opaque, &current) || !current.width || !current.height)
        return false;
    *output = current;
    return true;
}

bool vi_adapter_get_output(const ViAdapter *adapter, uint64_t window, ViAdapterOutput *output)
{
    return adapter && output && adapter->layer_open &&
           window == adapter->config.guest_object_base + VI_WINDOW_IDENTITY && query_output(adapter, output);
}

static void destroy_layer(ViAdapter *adapter)
{
    adapter->layer_open = false;
    adapter->extended_luminance = (ViAdapterLuminance){0};
    adapter->standard_luminance = (ViAdapterLuminance){0};
}

static ViAdapterReplyKind write_identity(const ViAdapter *adapter, uint64_t address, uint64_t value)
{
    if (!address || (address & 7))
        return VI_ADAPTER_INVALID_GUEST;
    void *out = adapter->config.write_guest(adapter->config.opaque, address, sizeof value);
    if (!out)
        return VI_ADAPTER_INVALID_GUEST;
    memcpy(out, &value, sizeof value);
    return VI_ADAPTER_HANDLED;
}

static ViAdapterReplyKind handle_call(ViAdapter *adapter, uint32_t offset, uint64_t x[32])
{
    const uint64_t display = adapter->config.guest_object_base;
    const uint64_t layer = display + VI_LAYER_IDENTITY;
    const uint64_t window = display + VI_WINDOW_IDENTITY;
    ViAdapterOutput output;
    ViAdapterReplyKind reply;

    switch (offset) {
    case VI_INITIALIZE:
        if (adapter->initialize_count == UINT64_MAX || !adapter->config.graphics_ready(adapter->config.opaque))
            return VI_ADAPTER_BOUNDARY;
        ++adapter->initialize_count;
        return VI_ADAPTER_HANDLED;
    case VI_FINALIZE:
        if (adapter->initialize_count && !--adapter->initialize_count) {
            destroy_layer(adapter);
            adapter->display_count = 0;
            adapter->vrr_requested = false;
        }
        return VI_ADAPTER_HANDLED;
    case VI_OPEN_DEFAULT_DISPLAY:
        if (adapter->display_count == UINT64_MAX || !query_output(adapter, &output))
            return VI_ADAPTER_BOUNDARY;
        reply = write_identity(adapter, x[0], display);
        if (reply == VI_ADAPTER_HANDLED) {
            ++adapter->display_count;
            x[0] = 0;
        }
        return reply;
    case VI_CLOSE_DISPLAY:
        if (!adapter->display_count || x[0] != display)
            return VI_ADAPTER_INVALID_GUEST;
        if (!--adapter->display_count)
            adapter->vrr_requested = false;
        return VI_ADAPTER_HANDLED;
    case VI_CREATE_LAYER: {
        uint32_t result = 0;
        if (adapter->layer_open)
            result = VI_OPERATION_FAILED;
        else if (!adapter->display_count || x[1] != display)
            result = VI_INVALID_ARGUMENT;
        else if (!query_output(adapter, &output))
            return VI_ADAPTER_BOUNDARY;
        reply = write_identity(adapter, x[0], result ? 0 : layer);
        if (reply == VI_ADAPTER_HANDLED) {
            if (!result)
                adapter->layer_open = true;
            x[0] = result;
        }
        return reply;
    }
    case VI_DESTROY_LAYER:
        if (!adapter->layer_open || x[0] != layer)
            return VI_ADAPTER_INVALID_GUEST;
        destroy_layer(adapter);
        return VI_ADAPTER_HANDLED;
    case VI_GET_NATIVE_WINDOW:
        if (!adapter->layer_open || x[1] != layer)
            return VI_ADAPTER_INVALID_GUEST;
        if (!query_output(adapter, &output))
            return VI_ADAPTER_BOUNDARY;
        reply = write_identity(adapter, x[0], window);
        if (reply == VI_ADAPTER_HANDLED)
            x[0] = 0;
        return reply;
    case STREAMPLAY_CREATE_INDIVIDUAL_DISPLAYS:
    case STREAMPLAY_GET_NATIVE_WINDOW:
        /* This host exposes one local output and no remote GameShare displays.
         * Resolve the SDK's streamplay display calls to that existing window. */
        if (!vi_adapter_get_output(adapter, window, &output))
            return VI_ADAPTER_BOUNDARY;
        x[0] = offset == STREAMPLAY_GET_NATIVE_WINDOW ? window : 0;
        return VI_ADAPTER_HANDLED;
    case VI_SET_DISPLAY_VRR:
        /* This void SDK wrapper ignores a foreign display identity. The
         * request is distinct from the target's actual VRR capability. */
        if (x[0] == display && adapter->display_count)
            adapter->vrr_requested = (x[1] & 1) != 0;
        return VI_ADAPTER_HANDLED;
    case VI_SET_EXTENDED_LUMINANCE:
    case VI_SET_STANDARD_LUMINANCE: {
        if (!adapter->layer_open || x[0] != layer)
            return VI_ADAPTER_INVALID_GUEST;
        ViAdapterLuminance *setting = offset == VI_SET_EXTENDED_LUMINANCE ?
                                      &adapter->extended_luminance : &adapter->standard_luminance;
        *setting = (ViAdapterLuminance){.minimum = (uint16_t)x[1], .maximum = (uint16_t)x[2], .set = true};
        x[0] = 0;
        return VI_ADAPTER_HANDLED;
    }
    default:
        return VI_ADAPTER_NOT_OURS;
    }
}

/* The index of the handled call at pc, or -1. */
static int call_at(const ViAdapter *adapter, uint64_t pc)
{
    if (!adapter || pc < adapter->lowest_call || pc > adapter->highest_call || !adapter->config.sdk_base || !pc)
        return -1;
    for (int i = 0; i < VI_ADAPTER_CALL_COUNT; ++i)
        if (adapter->config.calls[i] == pc)
            return i;
    return -1;
}

bool vi_adapter_may_own(const ViAdapter *adapter, uint64_t pc)
{
    return call_at(adapter, pc) >= 0;
}

bool vi_adapter_is_call(const ViAdapter *adapter, uint64_t pc)
{
    return call_at(adapter, pc) >= 0;
}

ViAdapterReply vi_adapter_dispatch(ViAdapter *adapter, uint64_t pc, uint64_t x[32])
{
    const int i = x ? call_at(adapter, pc) : -1;
    if (i < 0)
        return (ViAdapterReply){VI_ADAPTER_NOT_OURS, NULL};
    return (ViAdapterReply){handle_call(adapter, calls[i].offset, x), calls[i].name};
}
