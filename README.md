# Pokémon Legends: Z-A on PS5

Unofficial, fan-made project to run Pokémon Legends: Z-A natively on PS5, from your own copy of
the game. See [LEGAL.md](LEGAL.md).

## Current status

The Nintendo Switch 2 Edition (update 393216) reaches playable streets in
the Vert District on PS5. Both the station and city autosaves have loaded
from the title screen.
The original lighting shader now runs with the corrected fullscreen vertex
position. The renderer also handles depth and stencil resampling, HDR image
writes, layered lighting, the first bloom levels and indexed particle meshes.

The platform canopy, columns, arched wall, lamps, benches and fencing are
visible in the tested station views. The renderer reads indexed indirect
commands and instance offsets directly from GPU memory. Three visibility
shaders now use 32-lane subgroups on PS5, count each group once and reserve
space for every visible instance. This fixed the gaps and flickering wall
sections seen when turning the camera toward the posters.

The tested local pack contains 15,595 translated shaders. A separate test
profile ran the opening through Prism Tower and into the daytime train scene.
The station test used the regular save profile. The repository excludes the
game, translated shaders, pipeline cache and saves.

## Native 60 fps on PS5

Hold the DualSense touchpad for one second to open Port settings. Set
**Frame rate cap** to **60 fps** and **Frame generation** to **Off**.
To return to the original timing, choose **30 fps** (the default).
Uncapped mode can change gameplay speed.

For Switch 2 Edition update 393216, the Windows builder verifies the timing
function before compiling a modified copy. At the 60 fps cap each update
uses the elapsed time reported by the game. It normally advances by the
game's 16,666,667 ns step. Once a full extra display period accumulates,
it uses the original 33,333,334 ns step for one update. The clock selector
runs once before the game distributes time to its active channels.

This keeps average movement speed close to the 30 fps baseline between
30 and 60 fps. The different step sizes can still produce uneven motion.
A pause, a clock change or a stall of three periods resets the remainder.
Sustained rendering below 30 fps can still slow gameplay. The 30 fps cap
and the game's slower modes keep their original behavior.

Run `python3 -B ps5/build/test_za_timing.py` on a host with a C++20 compiler
to check the selector across frame rates and stalls without game files.

## Station measurements

The renderer caches Vulkan pipelines locally in `/data/pokemon-za/graphics-v1.cache`
and checks device and driver compatibility before loading the file.

**60 fps.** Four rounds of movement and camera turns at Gare de Lumiose
produced 5,959 rendered frames and zero generated frames in 100.181 seconds
(59.48 fps). Five-second samples ranged from 58.38 to 60.51 fps. Ten frame
intervals exceeded 33.4 ms and the longest was 39.3 ms. No draws failed or
were skipped during the measurement. The PS5 rendered at 1920×1080 with
FSR 1 upscaling to 3840×2160 on a 119.88 Hz display. This run used a warm
pipeline cache and excluded loading and screenshots.

On the same save, matching 1.2-second stick inputs produced nearly identical
walking and camera-turn endpoints at 30 and 60 fps. There was a small
difference in camera angle after turning back. These tests cover the station
tutorial. Battle timing, cutscenes and physics elsewhere remain unverified at 60 fps.

**30 fps.** With the restored geometry, 16 cycles of back-and-forth movement and camera
turns on PS5 produced 5,710 presentations in 190.532 seconds (29.969 fps).
Five-second windows ranged from 29.89 to 30.05 fps. Five frame intervals
exceeded 50 ms and the longest was 57.3 ms. The timed run used a warm
pipeline cache and excluded loading and screenshot capture. The log showed
no missing command lists, unsupported shaders, failed draws or skipped draw
replays during that interval.

## Station exit and Vert District

The station exit loaded the city on PS5. A fiber suspended by one worker
resumed on another at the address that previously stopped the game. It
completed normally, and the test reached player control in the Vert District.
The host regression test also alternates the same fiber between two workers
1,000 times. Worker stacks stay on their original threads.

The local pack gained 134 translated shaders during this test. Reloading the
plaza with the updated pack restored the sky, tower and street trees. The
renderer now uses the shared render area for the city's full-resolution
color buffers and half-resolution depth buffer.

The PS5 replay from the station now shows the narrator, billboard, sky,
tower and trees after the broadcast without reloading the city save.
The renderer retains compact command lists recorded in large loading
bursts and the following 4,096 handles within its existing byte budget.
The single-image narration overlay now supplies valid 2D descriptors for
its two inactive inputs. All 60 sampled overlay draws completed. The
opening camera pan uses a neutral cube for a 16x16 BC4 placeholder.
The broadcast particle variant's disabled depth branch passed the host
tests. Its effect still needs a separate on-console check.

### Native city measurements

The following PS5 runs used 1920 × 1080 with the 60 fps cap and frame
generation off. Neither timed interval included screenshots or loading.

| View | Real frames | Time | Average FPS | Five-second range |
| --- | ---: | ---: | ---: | ---: |
| Plaza, stationary after loading the city save | 2,706 | 60.118 s | 45.01 | 44.64–45.86 |
| Four pairs of camera turns after the station exit | 1,035 | 25.055 s | 41.31 | 40.16–42.32 |

The city remains below 60 fps. One frame in the turn test took 60.8 ms.
The replay log reported 3,452 references to unavailable command lists
during that sample. The number counts calls, including repeated references
to the same list. Some geometry or effects may still be missing.

From the plaza spawn, a 1.05-second backward input ended near the same
position at the 30 and 60 fps caps. The companion prompt appeared at
different times, and the same 1.30-second camera input ended at different
angles. These checks do not establish identical battle or physics timing.

The station exit glow now uses an opacity of one for the missing vertex
component. The texture still controls the fade. The arch, wall and posters
remain visible around the bright doorway in the PS5 capture.

## Other checks and limitations

Both Prism Tower particle simulations ran on PS5. A separate 15-second sample
after the effects appeared averaged 29.97 fps. A scene transition later in
the sequence took 118 ms for one frame.

The Opus service now releases decoder slots when the game sends a short
domain close request. A host test exercised 1,024 decoder lifetimes across
two sessions sharing the same domain.

The latest launch still logged two skipped draw replays and six skipped
clears before station gameplay. An earlier build stopped presenting frames
in one station test. A mutex timeout race was reproduced and fixed
separately. The cause of that earlier stall is unconfirmed.

These results cover the opening, station and first city plaza. New shader
compilation and loading can still cause stalls. Some shots in the narrated
sequence were dark on the earlier pack. The updated pack was verified in
the plaza, and the full narration still needs a second pass. Later areas,
battles and the original Switch edition remain untested. See the [bring-up plan](docs/ZA_BRINGUP_PLAN.md)
for the original scope.

## Where the code comes from

This project starts from the code of the
[Pokopia PS5 port](https://github.com/CallMeBrado/Pokopia-PS5-Recomp) (1.3.15), the same
author's working port of another Switch 2 game. The parts that are not specific to one game are
carried over:

| Part | Folder |
|---|---|
| Switch system services (applets, file system, saves, controllers, accounts, time, add-ons, network) | `horizon/` |
| NVN to Vulkan graphics bridge, presentation, upscaling, overlays, telemetry | `gfx-bridge/` |
| PS5 loader and runtime | `boot/r41-cold-check/`, `ps5/` |
| Windows builder (your dump in, PS5 title out) | `ps5/builder/` |

Pokopia-specific work (its render-resolution fixes, shader list, frame-generation tuning, voice
routing) is still in the tree and is replaced or removed as Z-A bring-up reaches it. Many names
in the code still say `pokopia`; they are renamed as each part is reworked.

## Title

- PS5 title ID: `PPSA94013`
- Data folder on the console: `/data/pokemon-za/`

Title art: `ps5/title/store/icon0.png` (home-screen icon), `ps5/title/store/pic0.dds` (launch backdrop) and
`ps5/title/splash/splash.qoi` (splash while the game starts), made from the Z-A key art and logo with
`ps5/title/store/make-backdrop.py` and `ps5/title/splash/make-splash.py`.

## Releases

None yet. The GitHub Actions workflows are parked in `ps5/ci-disabled/` until there is something
to release.

## License

GPL-3.0-or-later. Third-party parts and their licenses: [THIRD_PARTY.md](THIRD_PARTY.md).
