/* SPDX-License-Identifier: GPL-3.0-or-later */
/* clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -I. -Ihorizon
 *   gfx-bridge/test_za_asset_read.c horizon/cmif.c -o /tmp/asset-read */
#include "fsp.c"
#include <assert.h>

static uint8_t guest[32], staging[32];
static bool waiting, invalidate, fail, busy;
static unsigned resumes;

static void *map_output(void *opaque, uint64_t address, size_t size)
{
    (void)opaque;
    assert(!waiting && address == 128 && size == sizeof guest);
    return invalidate && resumes ? NULL : guest;
}

static void *begin(size_t size)
{
    assert(!waiting && size == sizeof staging);
    if (busy)
        return NULL;
    waiting = true;
    return staging;
}

static void resume(void)
{
    assert(waiting && !guest[0]);
    waiting = false;
    ++resumes;
}

uint64_t hzn_romfs_size(void) { return 4096; }

bool hzn_romfs_read_payload(const char *root, uint64_t offset, void *dst, size_t bytes, HznRomfsPayload *first)
{
    assert(root && offset == 64 && bytes == 32 && !first);
    assert(dst == (waiting ? staging : guest));
    memset(dst, 42, bytes);
    return !fail;
}

int main(void)
{
    HznFsp fsp = {.romfs_root = "fixture", .write_guest = map_output,
                  .begin_romfs_read = begin, .end_romfs_read = resume};
    uint8_t tls[256] = {0}, raw[48] = {[32] = 64, [40] = sizeof guest};
    HznCmifRequest r = {.raw = raw, .has_output_buffer = true,
                        .output = {.address = 128, .size = sizeof guest}};
    assert(!storage_read(&fsp, tls, sizeof tls, &r, 32, 2).result);
    assert(resumes == 1 && !waiting && guest[0] == 42 && guest[31] == 42);
    memset(guest, 0, sizeof guest);
    resumes = 0;
    invalidate = true;
    assert(storage_read(&fsp, tls, sizeof tls, &r, 32, 2).result == INVALID_ADDRESS);
    assert(resumes == 1 && !waiting && !guest[0]);
    invalidate = false;
    fail = true;
    assert(!storage_read(&fsp, tls, sizeof tls, &r, 32, 2).result);
    assert(resumes == 2 && !waiting && !guest[0] && hzn_fsp_romfs_reads == 1);
    fail = false;
    busy = true;
    assert(!storage_read(&fsp, tls, sizeof tls, &r, 32, 2).result);
    assert(resumes == 2 && !waiting && guest[31] == 42 && hzn_fsp_romfs_reads == 2);
    puts("Z-A staged reads, invalidated guest span, failed I/O and busy fallback passed");
}
