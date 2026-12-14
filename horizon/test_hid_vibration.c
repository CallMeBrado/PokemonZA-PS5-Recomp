// SPDX-License-Identifier: GPL-3.0-or-later
/* Link with hid.c and cmif.c. */
#include "cmif.h"
#include "hid.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static float low, high;
static unsigned writes;

static bool vibrate(void *opaque, float l, float h)
{
    (void)opaque;
    low = l;
    high = h;
    ++writes;
    return true;
}

static HznHidReply send_single(HznHidState *hid, uint32_t device, HznHidVibrationValue value,
                                uint32_t id, uint32_t words, uint32_t *result)
{
    const HznHidConfig config = {.vibrate = vibrate};
    uint32_t tls[64] = {6, 0x80000000u | words, 1, 0, 0, 0, 0, 0,
                        HZN_SFCI, 1, 201, 0, device};
    memcpy(tls + 13, &value, sizeof value);
    tls[18] = id;
    HznHidReply r = hzn_hid_send_sync(hid, HZN_HID_SERVER, &config, (uint8_t *)tls, sizeof tls);
    assert(r.handled && r.command == 201);
    if (!r.result) {
        assert(tls[4] == HZN_SFCO);
        *result = tls[6];
    }
    return r;
}

int main(void)
{
    HznHidState hid;
    hzn_hid_init(&hid, 0x51);
    hid.vibration_device_count = 3;
    hid.vibration_devices[0].handle = 4;
    hid.vibration_devices[1].handle = 0x10004;
    hid.vibration_devices[2].handle = 0x104;
    uint32_t rc = 0;
    const HznHidVibrationValue a = {0.25f, 160.f, 0.75f, 320.f};
    const HznHidVibrationValue b = {0.50f, 120.f, 0.25f, 180.f};
    const HznHidVibrationValue off = {0};
    assert(!send_single(&hid, 4, a, 0x51, 16, &rc).result && !rc);
    assert(writes == 1 && low == 0.25f && high == 0.75f);
    assert(hid.vibration_devices[0].value.frequency_high == 320.f);
    assert(!send_single(&hid, 0x10004, b, 0x51, 16, &rc).result && !rc);
    assert(writes == 2 && low == 0.50f && high == 0.75f);
    assert(!send_single(&hid, 0x104, a, 0x51, 16, &rc).result && !rc);
    assert(hid.vibration_devices[2].value.frequency_low == 160.f && writes == 2);
    assert(send_single(&hid, 4, off, 0x52, 16, &rc).result == 0xe801);
    assert(send_single(&hid, 4, off, 0x51, 15, &rc).result == 0xe801);
    assert(!send_single(&hid, 0x20004, off, 0x51, 16, &rc).result && rc == ((124u << 9) | 202));
    assert(writes == 2 && hid.vibration_devices[0].value.amplitude_high == 0.75f);
    assert(!send_single(&hid, 4, off, 0x51, 16, &rc).result && !rc);
    assert(writes == 3 && low == 0.50f && high == 0.25f);
    assert(!send_single(&hid, 0x10004, off, 0x51, 16, &rc).result && !rc);
    assert(writes == 4 && !low && !high);

    /* These are the two handles used in the first trainer battle. */
    hid.vibration_devices[0].handle = 0x2004;
    hid.vibration_devices[1].handle = 0x12004;
    assert(!send_single(&hid, 0x2004, a, 0x51, 16, &rc).result && !rc);
    assert(!send_single(&hid, 0x12004, b, 0x51, 16, &rc).result && !rc);
    assert(writes == 6 && low == 0.50f && high == 0.75f);
    assert(!send_single(&hid, 0x2004, off, 0x51, 16, &rc).result && !rc);
    assert(!send_single(&hid, 0x12004, off, 0x51, 16, &rc).result && !rc);
    assert(writes == 8 && !low && !high);
    puts("Single-device vibration, motor mixing and malformed requests passed");
}
