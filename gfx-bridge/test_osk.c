/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The on-screen keyboard: the number pad types digits only; the full keyboard still types text. */
#include "osk.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PokopiaSettings pokopia_settings;
static uint64_t now;

static PokopiaOskState press(PokopiaOsk *osk, uint64_t button)
{
    bool changed;
    now += 1000;
    const PokopiaOskState state = pokopia_osk_input(osk, button, 0, 0, 0, now, &changed);
    if (state == POKOPIA_OSK_OPEN)
        pokopia_osk_input(osk, 0, button, 0, 0, now + 1, &changed);
    return state;
}

/* Every key of the pad, from every place the selection can reach. */
static void test_number_pad(void)
{
    PokopiaOsk osk;
    pokopia_osk_init(&osk, "Please enter your birth month.", 2, 1, true);
    assert(press(&osk, POKOPIA_OSK_PLUS) == POKOPIA_OSK_OPEN); /* nothing typed yet */
    press(&osk, POKOPIA_OSK_X);
    press(&osk, POKOPIA_OSK_Y); /* no capitals, no spaces */
    assert(!osk.shift && !osk.length);
    press(&osk, POKOPIA_OSK_A);
    press(&osk, POKOPIA_OSK_RIGHT);
    press(&osk, POKOPIA_OSK_A);
    press(&osk, POKOPIA_OSK_A); /* full */
    assert(!strcmp(osk.text, "12"));
    press(&osk, POKOPIA_OSK_B);
    press(&osk, POKOPIA_OSK_UP); /* wraps to 0 */
    press(&osk, POKOPIA_OSK_A);
    assert(!strcmp(osk.text, "10"));
    press(&osk, POKOPIA_OSK_RIGHT);
    assert(press(&osk, POKOPIA_OSK_A) == POKOPIA_OSK_DONE);

    static const uint64_t directions[] = {POKOPIA_OSK_LEFT, POKOPIA_OSK_RIGHT, POKOPIA_OSK_UP, POKOPIA_OSK_DOWN};
    bool seen[10] = {false};
    srand(1);
    for (unsigned i = 0; i < 4000; ++i) {
        press(&osk, directions[(rand() >> 4) & 3]);
        const unsigned before = osk.length;
        if (press(&osk, POKOPIA_OSK_A) == POKOPIA_OSK_OPEN && osk.length > before) {
            assert(osk.text[before] >= '0' && osk.text[before] <= '9');
            seen[osk.text[before] - '0'] = true;
        }
        press(&osk, POKOPIA_OSK_B);
    }
    for (unsigned i = 0; i < 10; ++i)
        assert(seen[i]);
}

static void test_full_keyboard(void)
{
    PokopiaOsk osk;
    pokopia_osk_init(&osk, "Name", 12, 1, false);
    press(&osk, POKOPIA_OSK_X);
    press(&osk, POKOPIA_OSK_A);
    press(&osk, POKOPIA_OSK_X);
    press(&osk, POKOPIA_OSK_RIGHT);
    press(&osk, POKOPIA_OSK_A);
    press(&osk, POKOPIA_OSK_Y);
    press(&osk, POKOPIA_OSK_UP);
    press(&osk, POKOPIA_OSK_A);
    assert(!strncmp(osk.text, "Qw ", 3) && osk.length == 4);
}

int main(int argc, char **argv)
{
    test_number_pad();
    test_full_keyboard();
    if (argc > 1) { /* a picture to look at */
        enum { W = 1920, TOP = 180, BOTTOM = 550 };
        static uint8_t pixels[W * (TOP + BOTTOM) * 4];
        PokopiaOsk osk;
        pokopia_osk_init(&osk, "Please enter your birth month.", 2, 1, true);
        press(&osk, POKOPIA_OSK_A);
        pokopia_osk_draw(&osk, pixels, W, TOP, BOTTOM, false, 0);
        FILE *f = fopen(argv[1], "wb");
        fwrite(pixels, 1, sizeof pixels, f);
        fclose(f);
    }
    puts("osk: ok");
    return 0;
}
