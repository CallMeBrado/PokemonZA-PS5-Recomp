/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hwopus.h"
#include "cmif.h"

#include <opus_multistream.h>
#include <stdlib.h>
#include <string.h>

enum {
    INVALID_ADDRESS = 0xcc01,
    OUT_OF_RESOURCE = 0xce01,
    INVALID_COMBINATION = 0xe801,
    INVALID_OBJECT = 0xf601,
    DOMAIN_ROOT = 1,
    MULTISTREAM_EXEX_CONFIG_BYTES = 0x118,
    GET_MULTISTREAM_WORK_SIZE_EXEX = 9,
    GUEST_PAGE_SIZE = 0x1000,
};

enum { MAX_DECODERS = 256, FIRST_DECODER_ID = 2 };

/* Z-A: single-stream decoder objects opened in the domain (OpenHardwareOpusDecoder / Ex). */
typedef struct {
    OpusDecoder *decoder;
    uint32_t channels, rate;
} Decoder;

struct HznHwopusDomain {
    size_t refs;
    bool root_open;
    Decoder decoders[MAX_DECODERS];
};

void hzn_hwopus_init(HznHwopus *manager, const HznHwopusConfig *config)
{
    *manager = (HznHwopus){ .config = *config };
}

void hzn_hwopus_clone(HznHwopus *manager, const HznHwopus *source)
{
    *manager = *source;
    if (manager->domain)
        ++manager->domain->refs;
}

void hzn_hwopus_close(HznHwopus *manager)
{
    if (manager->domain && --manager->domain->refs == 0) {
        for (unsigned i = 0; i < MAX_DECODERS; ++i)
            free(manager->domain->decoders[i].decoder);
        free(manager->domain);
    }
    *manager = (HznHwopus){0};
}

static HznHwopusReply handled(uint32_t result)
{
    return (HznHwopusReply){ .handled = true, .result = result };
}

static HznHwopusReply wrote(bool ok)
{
    return handled(ok ? 0 : INVALID_COMBINATION);
}

static HznHwopusReply boundary(uint32_t command)
{
    return (HznHwopusReply){ .command = command };
}

static HznHwopusReply control(HznHwopus *manager, uint8_t *tls, size_t size,
                             const HznCmifRequest *request)
{
    const uint8_t *raw = request->raw;
    if (request->raw_size < 16 || hzn_cmif_read32(raw) != HZN_SFCI || request->has_pid ||
        request->has_copy_handle || request->has_buffer_descriptors)
        return handled(INVALID_COMBINATION);
    const uint32_t command = hzn_cmif_read32(raw + 8);
    if (command == 0) {
        if (size < HZN_CMIF_SESSION_REPLY_BYTES + sizeof(uint32_t))
            return handled(INVALID_COMBINATION);
        if (!manager->domain) {
            manager->domain = calloc(1, sizeof *manager->domain);
            if (!manager->domain)
                return wrote(hzn_cmif_reply(tls, size, false, OUT_OF_RESOURCE, NULL));
            *manager->domain = (HznHwopusDomain){ .refs = 1, .root_open = true };
        }
        const uint32_t root = DOMAIN_ROOT;
        return wrote(hzn_cmif_reply(tls, size, false, 0, &root));
    }
    if (command == 2 || command == 4) {
        if (request->raw_size < (command == 4 ? 20u : 16u) || size < HZN_CMIF_SESSION_REPLY_BYTES + 8)
            return handled(INVALID_COMBINATION);
        if (!manager->config.clone_session)
            return boundary(command);
        const uint32_t handle = manager->config.clone_session(manager->config.opaque, manager);
        return wrote(hzn_cmif_reply_move_handle(tls, size, false, handle ? 0 : OUT_OF_RESOURCE, handle));
    }
    if (command == 3) {
        const uint32_t pointer_buffer_size = 0x8000;
        return wrote(hzn_cmif_reply(tls, size, false, 0, &pointer_buffer_size));
    }
    return boundary(command);
}

static bool valid_rate(uint32_t rate)
{
    return rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000;
}

/* OpenHardwareOpusDecoder (0: rate, channels, work size) and OpenHardwareOpusDecoderEx (4: rate, channels,
 * large-frame flag padded to 16 bytes, work size). The guest's transfer memory is not used: the state lives here. */
static HznHwopusReply open_decoder(HznHwopus *manager, uint8_t *tls, size_t size, const uint8_t *cmif)
{
    const uint32_t rate = hzn_cmif_read32(cmif + 16), channels = hzn_cmif_read32(cmif + 20);
    if (!valid_rate(rate) || !channels || channels > 2)
        return wrote(hzn_cmif_reply(tls, size, true, INVALID_COMBINATION, NULL));
    HznHwopusDomain *domain = manager->domain;
    unsigned slot = 0;
    while (slot < MAX_DECODERS && domain->decoders[slot].decoder)
        ++slot;
    if (slot == MAX_DECODERS)
        return wrote(hzn_cmif_reply(tls, size, true, OUT_OF_RESOURCE, NULL));
    int error = 0;
    OpusDecoder *decoder = opus_decoder_create((opus_int32)rate, (int)channels, &error);
    if (!decoder || error != OPUS_OK) {
        free(decoder);
        return wrote(hzn_cmif_reply(tls, size, true, OUT_OF_RESOURCE, NULL));
    }
    domain->decoders[slot] = (Decoder){ .decoder = decoder, .channels = channels, .rate = rate };
    const uint32_t id = FIRST_DECODER_ID + slot;
    return wrote(hzn_cmif_reply(tls, size, true, 0, &id));
}

static uint32_t read_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* IHardwareOpusDecoder decode calls on a domain object: 0 DecodeInterleavedOld, 4 ...WithPerfOld,
 * 6 ...WithPerfAndResetOld, 8 DecodeInterleaved (reset flag). One packet (8-byte big-endian size/final-range
 * header, then the Opus data) is decoded into interleaved 16-bit samples. */
static HznHwopusReply decode(HznHwopus *manager, uint8_t *tls, size_t size, Decoder *object,
                             const HznHipcRequest *request, const uint8_t *cmif, uint32_t command)
{
    if (command != 0 && command != 4 && command != 6 && command != 8)
        return boundary(0x100 | command);
    const HznGuestBuffer in = hzn_hipc_in(request, 0), out = hzn_hipc_out(request, 0);
    if ((command == 6 || command == 8) && (cmif[16] & 1))
        opus_decoder_ctl(object->decoder, OPUS_RESET_STATE);
    struct { uint32_t consumed, samples; uint64_t perf; } result = {0};
    const uint8_t *packet = in.size >= 8 && manager->config.read_guest
        ? manager->config.read_guest(manager->config.opaque, in.address, in.size) : NULL;
    int16_t *pcm = out.size && manager->config.write_guest
        ? manager->config.write_guest(manager->config.opaque, out.address, out.size) : NULL;
    if (!packet || !pcm)
        return wrote(hzn_cmif_reply(tls, size, true, INVALID_ADDRESS, NULL));
    const uint32_t bytes = read_be32(packet);
    if (bytes > in.size - 8)
        return wrote(hzn_cmif_reply(tls, size, true, INVALID_COMBINATION, NULL));
    const int frames = opus_decode(object->decoder, packet + 8, (opus_int32)bytes, pcm,
                                   (int)(out.size / (2u * object->channels)), 0);
    if (frames < 0)
        return wrote(hzn_cmif_reply(tls, size, true, INVALID_COMBINATION, NULL));
    result.consumed = 8 + bytes;
    result.samples = (uint32_t)frames;
    result.perf = (uint64_t)frames * 1000000u / object->rate / 4u; /* microseconds, hardware-like */
    return wrote(hzn_cmif_reply_data(tls, size, true, 0, &result, command == 0 ? 8u : 16u));
}

static HznHwopusReply work_size(HznHwopus *manager, uint8_t *tls, size_t size,
                               const HznCmifRequest *request, bool domain)
{
    if (request->has_pid || request->has_copy_handle || request->input.size != MULTISTREAM_EXEX_CONFIG_BYTES ||
        hzn_cmif_read32(tls) != (0x00010000u | request->type))
        return handled(INVALID_COMBINATION);
    const uint8_t *params = manager->config.read_guest
        ? manager->config.read_guest(manager->config.opaque, request->input.address, MULTISTREAM_EXEX_CONFIG_BYTES)
        : NULL;
    if (!params)
        return handled(INVALID_ADDRESS);
    const uint32_t rate = hzn_cmif_read32(params);
    const uint32_t channels = hzn_cmif_read32(params + 4);
    const uint32_t streams = hzn_cmif_read32(params + 8);
    const uint32_t coupled = hzn_cmif_read32(params + 12);
    if ((rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != 48000) ||
        !channels || channels > 255 || !streams || streams > 255 || coupled > streams || streams + coupled > 255)
        return wrote(hzn_cmif_reply(tls, size, domain, INVALID_COMBINATION, NULL));
    const opus_int32 decoder_bytes = opus_multistream_decoder_get_size((int)streams, (int)coupled);
    if (decoder_bytes <= 0)
        return wrote(hzn_cmif_reply(tls, size, domain, INVALID_COMBINATION, NULL));
    /* The guest backs the decoder state with page-aligned transfer memory. */
    const uint32_t aligned_bytes = ((uint32_t)decoder_bytes + GUEST_PAGE_SIZE - 1) & ~(GUEST_PAGE_SIZE - 1u);
    return wrote(hzn_cmif_reply_data(tls, size, domain, 0, &aligned_bytes, sizeof aligned_bytes));
}

HznHwopusReply hzn_hwopus_send_sync(HznHwopus *manager, uint8_t *tls, size_t size)
{
    if (!tls || size < 8)
        return handled(INVALID_COMBINATION);
    const uint32_t type = hzn_cmif_read32(tls);
    if ((type == 2 || type == 15) && !hzn_cmif_read32(tls + 4)) {
        memset(tls, 0, 8);
        return handled(0);
    }
    if (manager->domain) {
        HznHipcRequest hipc;
        /* Domain close has a 16-byte header but no SFCI command. Requiring
         * both headers leaks every short close until the decoder table fills. */
        if (hzn_hipc_parse(tls, size, &hipc) && (hipc.type == 4 || hipc.type == 6) && hipc.raw_size >= 16) {
            const uint32_t header = hzn_cmif_read32(hipc.raw), id = hzn_cmif_read32(hipc.raw + 4);
            if (id >= FIRST_DECODER_ID && id < FIRST_DECODER_ID + MAX_DECODERS) {
                Decoder *object = &manager->domain->decoders[id - FIRST_DECODER_ID];
                if (!object->decoder)
                    return wrote(hzn_cmif_reply(tls, size, true, INVALID_OBJECT, NULL));
                if (header == 2) {   /* close */
                    opus_decoder_destroy(object->decoder);
                    *object = (Decoder){0};
                    return wrote(hzn_cmif_reply(tls, size, true, 0, NULL));
                }
                const uint8_t *cmif = hipc.raw + 16;
                if (hipc.raw_size < 32 || (header & 0xff) != 1 || hzn_cmif_read32(cmif) != HZN_SFCI)
                    return handled(INVALID_COMBINATION);
                return decode(manager, tls, size, object, &hipc, cmif, hzn_cmif_read32(cmif + 8));
            }
        }
    }
    HznCmifRequest request;
    if (!hzn_cmif_parse(tls, size, &request))
        return handled(INVALID_COMBINATION);
    if (request.type == 5 || request.type == 7)
        return control(manager, tls, size, &request);
    if (request.type != 4 && request.type != 6)
        return boundary(UINT32_MAX);

    const bool domain = manager->domain != NULL;
    const uint8_t *cmif = request.raw;
    if (domain) {
        if (request.raw_size < 16)
            return handled(INVALID_COMBINATION);
        const uint32_t header = hzn_cmif_read32(request.raw);
        const bool root = manager->domain->root_open && hzn_cmif_read32(request.raw + 4) == DOMAIN_ROOT;
        if (header == 2) {
            if (request.has_pid || request.has_copy_handle || request.has_buffer_descriptors)
                return handled(INVALID_COMBINATION);
            const bool reply = hzn_cmif_reply(tls, size, true, root ? 0 : INVALID_OBJECT, NULL);
            if (reply && root)
                manager->domain->root_open = false;
            return wrote(reply);
        }
        if ((header & 0xffff) != 1 || header >> 16 < 16 || header >> 16 > request.raw_size - 16)
            return handled(INVALID_COMBINATION);
        if (!root)
            return wrote(hzn_cmif_reply(tls, size, true, INVALID_OBJECT, NULL));
        cmif += 16;
    } else if (request.raw_size < 16) {
        return handled(INVALID_COMBINATION);
    }
    if (hzn_cmif_read32(cmif) != HZN_SFCI)
        return handled(INVALID_COMBINATION);
    const uint32_t command = hzn_cmif_read32(cmif + 8);
    if ((command == 0 || command == 4) && domain)
        return open_decoder(manager, tls, size, cmif);
    if (command == 1 || command == 5 || command == 8) {
        /* Z-A: GetWorkBufferSize / Ex / ExEx for a single-stream decoder: sample rate and channel count in the raw
         * data (the Ex forms add flags the decoder size does not depend on). */
        const uint32_t rate = hzn_cmif_read32(cmif + 16), channels = hzn_cmif_read32(cmif + 20);
        if ((rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != 48000) ||
            !channels || channels > 2)
            return wrote(hzn_cmif_reply(tls, size, domain, INVALID_COMBINATION, NULL));
        const opus_int32 decoder_bytes = opus_decoder_get_size((int)channels);
        if (decoder_bytes <= 0)
            return wrote(hzn_cmif_reply(tls, size, domain, INVALID_COMBINATION, NULL));
        const uint32_t aligned_bytes = ((uint32_t)decoder_bytes + GUEST_PAGE_SIZE - 1) & ~(GUEST_PAGE_SIZE - 1u);
        return wrote(hzn_cmif_reply_data(tls, size, domain, 0, &aligned_bytes, sizeof aligned_bytes));
    }
    if (command != GET_MULTISTREAM_WORK_SIZE_EXEX)
        return boundary(command);
    if (domain && hzn_cmif_read32(request.raw) >> 16 != 16)
        return handled(INVALID_COMBINATION);
    return work_size(manager, tls, size, &request, domain);
}
