// SPDX-License-Identifier: GPL-3.0-or-later
/* Link with hwopus.c, cmif.c and libopus. */
#include "cmif.h"
#include "hwopus.h"

#include <assert.h>
#include <stdio.h>

static uint32_t send_request(HznHwopus *session, uint32_t *tls)
{
    HznHwopusReply r = hzn_hwopus_send_sync(session, (uint8_t *)tls, 256);
    assert(r.handled && !r.result && tls[8] == HZN_SFCO);
    return tls[10];
}

int main(void)
{
    HznHwopus manager, clone;
    hzn_hwopus_init(&manager, &(HznHwopusConfig){0});
    uint32_t domain[64] = {7, 8, 0, 0, HZN_SFCI, 1, 0, 0};
    HznHwopusReply r = hzn_hwopus_send_sync(&manager, (uint8_t *)domain, sizeof domain);
    assert(r.handled && !r.result && domain[4] == HZN_SFCO && domain[8] == 1);
    hzn_hwopus_clone(&clone, &manager);

    /* More opens than the domain can hold at once. The close message
     * contains a domain header only and may arrive on a cloned session. */
    for (unsigned i = 0; i < 1024; ++i) {
        uint32_t open[64] = {6, 15, 0, 0, 0x001c0001, 1, 0, 0, HZN_SFCI, 1, 0, 0, 48000, 2, 0x7000};
        assert(!send_request(&manager, open) && open[4] == 1 && open[12] == 2);
        uint32_t close[64] = {6, 8, 0, 0, 2, open[12], 0, 0};
        assert(!send_request(&clone, close));
        uint32_t stale[64] = {6, 8, 0, 0, 2, open[12], 0, 0};
        assert(send_request(&manager, stale) == 0xf601);
    }
    hzn_hwopus_close(&clone);
    hzn_hwopus_close(&manager);
    puts("PASS 1024 Opus decoder lifetimes, cloned sessions and stale closes");
}
