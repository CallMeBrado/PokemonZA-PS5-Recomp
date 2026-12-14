# SPDX-License-Identifier: GPL-3.0-or-later
"""Compile and test the exact clock selector inserted by winbuild, without game files."""

import os
from pathlib import Path
import subprocess
import tempfile

from winbuild import ZA_FRAME_STEP


CASES = r"""
#include <cassert>
#include <cstdlib>

int main() {
    constexpr int64_t tick = 16683350;
    for (int rate : {30, 35, 40, 43, 44, 45, 50, 55, 59, 60}) {
        ZaFrameStep step;
        assert(step.choose(1, 1, tick, true) == 0);
        int64_t total = 0;
        int64_t simulated = 0;
        for (int i = 0; i < rate * 60; ++i) {
            const int64_t elapsed = tick * 60 / rate;
            unsigned mode = step.choose(1, 1, elapsed, true);
            assert(mode <= 1);
            if (rate == 60) assert(mode == 0);
            if (rate == 30) assert(mode == 1);
            simulated += tick * (1 + mode);
            total += elapsed;
            assert(std::abs(total - simulated) < tick);
        }
    }
    // The city reported ~25 ms of work every 16.68 ms at 60 fps. Simulated
    // time must follow the process counter even when two frames overlap.
    for (uint32_t hz : {31250000u, 19200000u}) {
        ZaFrameStep city;
        uint64_t start = 100000000000000ULL;
        uint64_t now = start;
        assert(city.update(1, 1, now, hz, true) == 0);
        int64_t total = 0, simulated = 0;
        for (int i = 0; i < 3600; ++i) {
            // Stable, then alternate two and three 119.88 Hz refreshes.
            total += tick + (i >= 1800 && i % 2 ? tick / 2 : 0);
            now = start + total * hz / 1000000000ULL;
            unsigned mode = city.update(1, 1, now, hz, true);
            if (i < 1800) assert(mode == 0);
            simulated += tick * (1 + mode);
            assert(std::abs(total - simulated) < tick + 10000);
        }
        assert(city.update(1, 1, 0, 0, false) == 1);
        assert(city.update(1, 1, now, hz, true) == 0);
        assert(city.update(1, 1, now - 10, hz, true) == 0);
        assert(city.update(1, 1, now + hz * 3, hz, true) == 0);
        assert(city.update(1, 1, now, 0, true) == 0);
        assert(city.update(1, 3, now, hz, true) == 3);
        assert(city.update(1, 1, now + hz / 30, hz, true) == 0);
        assert(city.remainder == 0);
    }
    ZaFrameStep step;
    step.choose(1, 1, tick, true);
    // A short frame and a late one cancel, including at 119.88 Hz.
    for (int i = 0; i < 5000; ++i) {
        assert(step.choose(1, 1, tick / 2, true) == 0);
        assert(step.choose(1, 1, tick + tick / 2, true) == 0);
    }
    for (unsigned mode = 0; mode < 5; ++mode) {
        assert(step.choose(1, mode, 2 * tick, false) == mode);
        if (mode != 1) assert(step.choose(1, mode, tick, true) == mode);
    }
    assert(step.choose(1, 1, 2 * tick - 1, true) == 0);
    assert(step.choose(1, 1, 2000000000, true) == 0);
    assert(step.choose(1, 1, tick, true) == 0);
    assert(step.choose(1, 1, tick + 1, true) == 0);
    assert(step.choose(2, 1, 2 * tick, true) == 0);
    assert(step.remainder == 0);
}
"""


def test_frame_step():
    with tempfile.TemporaryDirectory() as temp:
        out = Path(temp) / ("clock.exe" if os.name == "nt" else "clock")
        source = "#include <cstdint>\n#include <initializer_list>\n" + ZA_FRAME_STEP + CASES
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++20", "-x", "c++", "-", "-o", str(out)],
                       input=source, text=True, check=True)
        subprocess.run([str(out)], check=True)


if __name__ == "__main__":
    test_frame_step()
    print("Z-A clock selection, pacing, cap changes, pauses and stall resets passed")
