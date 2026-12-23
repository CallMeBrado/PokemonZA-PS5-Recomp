# Pokémon Legends: Z-A on PS5

Unofficial, fan-made project to run Pokémon Legends: Z-A natively on PS5, from your own copy of
the game. See [LEGAL.md](LEGAL.md).

## Current status

Playable on PS5 with the Nintendo Switch 2 Edition (update 393216). A new game has been played from the
opening through the station, the first night's battles, Hotel Z and day 1 to the catching tutorial in Wild
Zone 1, saving and loading along the way. Later parts of the story and the original Switch edition are untested.

- **Speed:** steady 60 fps at 1080p in every place tested so far. Uncapped, with frame generation off, the
  street by the Pokémon Center runs at about 65 fps and the wide main street at about 81. New areas can still
  stutter once while their shaders compile; the result is cached.
- **Shaders:** the local pack contains all 20,444 shaders of the game. `ps5/tools/za-shader-dump.py` collects them
  from the dump, so areas nobody has visited yet are covered too.
- **Known gaps:** controller speaker sounds, the light bar colors and mods of the Pokopia port are not available here.
  Names typed on the keyboard in builds before December 23 are garbled in saves made with them.

The repository excludes the game, translated shaders, pipeline cache and saves.

## Port settings

Hold the DualSense touchpad for one second. L1 and R1 switch between the four tabs.

| Setting | Choices |
|---|---|
| Frame rate cap | 30, 60 or uncapped |
| Frame generation | Off, MihawkGen, or Lossless Scaling with your own `Lossless.dll`; needs the FSR 1 upscaler |
| Render resolution | 720p to 1440p ([details](#render-resolution)) |
| Upscaler, FSR sharpness | FSR 1 or bilinear, and how strongly FSR sharpens |
| Button prompts, Confirm button | [PlayStation, Xbox or Nintendo](#button-prompts) |
| Vibration | Strength |
| Save backups | Restore one of the copies made automatically |
| Data folder | Where the port keeps its files |

## Native 60 fps on PS5

Hold the DualSense touchpad for one second to open Port settings. Set
**Frame rate cap** to **60 fps** and **Frame generation** to **Off**.
To return to the original timing, choose **30 fps** (the default).
Uncapped mode can change gameplay speed.

For Switch 2 Edition update 393216, the Windows builder verifies the timing
function before compiling a modified copy. At the 60 fps cap the update
loop reads the PS5 process counter and its frequency through CNTPCT and
CNTFRQ. The difference between consecutive reads measures elapsed time.
The previous input could report 25 ms of work during a 16.7 ms interval
in the city, causing the simulation to advance too quickly.

Each update normally uses the game's 16,666,667 ns step. Once a full
extra display period accumulates, it uses the original 33,333,334 ns
step for one update. The clock selector runs once before the game
distributes time to its active channels.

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
tutorial. See the city and battle tests below for measurements elsewhere.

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
Compact lists referenced at least 16 times can also survive an extended
off-screen interval within the existing reserve. This keeps city geometry
available when control returns after the broadcast.

The narration overlay and broadcast transition now supply valid 2D
descriptors for their two inactive inputs when the blend weight is zero.
All 60 sampled narration draws and all six sampled transition draws
completed on PS5. The opening pan uses a neutral cube for a 16x16 BC4
placeholder. During the broadcast, 60 other draw commands were skipped
at recording because a required vertex stream was missing or beyond
the supported range. The particle variant's disabled depth branch passed
host tests. Its appearance still needs an independent on-console check.

### Native city measurements

The PS5 ran at 1920 × 1080 with the 60 fps cap and frame generation off.
The timed windows exclude loading, screenshots and active tracing.
The stationary run used the regular build. Both camera runs used a test
save after walking through the station door, with additional cache
diagnostics. Each run included four pairs of turns and camera resets.

| View | Real frames | Time | Average FPS | Five-second range |
| --- | ---: | ---: | ---: | ---: |
| Plaza after loading the city save | 3,602 | 60.096 s | 59.94 | 59.82–60.06 |
| Camera turns after the broadcast | 1,643 | 30.048 s | 54.68 | 54.16–55.36 |
| Repeated camera turns | 1,633 | 30.039 s | 54.36 | 52.80–55.32 |

These camera runs fell short of a stable 60 fps. In the previous build
the stationary test averaged 45.01 fps and the 25-second camera test
averaged 41.31 fps. The two camera runs averaged 54.52 fps combined.
Twelve frame intervals exceeded 33.4 ms during the turns, with a maximum
of 42.7 ms. The longest stationary frame took 26.2 ms.

There were no missing command list references, evicted submits or failed
draws in the three timed samples. The earlier camera test had 3,452
references to unavailable lists. Counts include repeat calls to the same
list. The counters cannot establish visual correctness for every object.

### Checking gameplay speed

On a copy of the plaza save at starter selection, a diagnostic build
recorded the step consumed by the game and the real time for each group
of 90 updates. The comparison uses the same 900 consecutive updates
after discarding the first two groups following the world transition.
The PS5 was set to 60 fps with frame generation off.

| Timing source | Real seconds | Game seconds | 33.3 ms steps |
| --- | ---: | ---: | ---: |
| Previous game estimate | 15.015 | 22.317 | 439 |
| PS5 process counter | 15.015 | 15.000 | 0 |

From the same starting point, a 1.05-second camera turn and a 1.25-second
backward input ended at visually similar angles and positions at 30 and
60 fps. In the first battle, 1,170 updates advanced the game by 19.933
seconds over 19.949 real seconds (58.65 fps). This measures the shared
clock during combat. Individual cooldowns and later fights still need
separate comparisons.

### First battle and controller feedback

The first trainer battle sent HID command 201 to two handheld vibration
handles. The missing handler stopped the game during combat. With the
handler enabled, a PS5 replay on a test save reached the victory screen.
The local pad now receives vibration from both FullKey and Handheld,
matching the way the port publishes controller input. The motor routing
was checked with a host callback. Physical rumble strength is unverified.

Run the controller regression test from the repository root with a C11
compiler.

```sh
cc -std=c11 -O2 horizon/test_hid_vibration.c horizon/hid.c horizon/cmif.c -o /tmp/test_hid_vibration
/tmp/test_hid_vibration
```

### Earlier movement tests with 15,619 shaders

All runs below used the native 60 fps cap, 1080p rendering and no generated
frames. The 119.88 Hz display gives a target of 59.94 fps. The tests used
separate profiles and excluded screenshot capture and initial loading.
The two daylight routes cover four cycles of walking backward, turning
the camera both ways, then walking forward. The same inputs were used
in the nighttime test. These short tests do not cover the full city.

| Test | Frames | Seconds | FPS | Longest frame | Over 50 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Daylight plaza before incremental cleanup | 1,800 | 30.031 | 59.94 | 38.4 ms | 0 |
| Daylight plaza after incremental cleanup | 1,800 | 30.032 | 59.94 | 38.3 ms | 0 |
| Dialogue and battle transition | 3,591 | 60.075 | 59.78 | 75.8 ms | 2 |
| First battle with repeated attack inputs | 2,349 | 40.072 | 58.62 | 60.8 ms | 2 |
| Nighttime city movement | 1,800 | 30.028 | 59.94 | 49.2 ms | 0 |

The renderer now spreads command list cleanup across recordings, caches
the packed shader index and queues diagnostic file writes outside the
graphics lock. The highest five-second p99 on the daylight route fell
from 25.02 to 21.17 ms. The mean frame rate stayed about the same.
New pipelines and scene changes can still cause visible stalls.

The PS5 can stage large reads from the read-only archive while other
guest threads run. The final build reserves one 8 MiB buffer for reads
of 256 KiB to 8 MiB. The battle run used a 128 KiB lower threshold.
The guest mapping is checked again before copying. Save files keep
their original synchronous path.

The renderer now handles nine vertex streams and single-layer array
views in the first battle. The level, name and HP were visible on PS5.
Compatible indexed particles are expanded into aligned vertices when
the shader does not require the original vertex index. The earlier set
skipped 7,293 replay operations in the attack test and 16 draws per frame
on the night route. The larger shader set had been closing the game
during battle and while loading the nighttime save.

### Battle Zone and first battle with 15,741 shaders

The local pack retains all 15,619 previous translations. The PS5 loaded
the night checkpoint with the red Battle Zone boundary visible, reached
the second opponent in the night fight and completed the daytime fight.
These tests used isolated profiles at 1080p, a 60 fps cap and no generated
frames. Loading and screenshot capture are outside the measured windows.
The logs showed zero failed draws, skipped replays or unsupported shaders
during the windows below. Those counters excluded missing secondary
command lists, which affected the nighttime route. See the follow-up
animation test below.

| Test | Frames | Seconds | FPS | Longest frame | Over 50 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Nighttime movement | 1,800 | 30.029 | 59.94 | 45.1 ms | 0 |
| Nighttime trainer introduction | 2,698 | 45.075 | 59.86 | 80.1 ms | 3 |
| Nighttime attacks | 2,320 | 40.074 | 57.89 | 57.9 ms | 3 |
| Daytime attacks before profiling change | 2,336 | 40.078 | 58.29 | 128.8 ms | 5 |
| Daytime attacks after profiling change | 2,341 | 40.063 | 58.43 | 62.5 ms | 3 |

The profiling change in the last row skips diagnostic timestamp reads when
per-call NVN timing is off. The game clock and frame cap stayed the same.
The first daytime test used d8ee646. Nighttime tests used ac4f2b4 and
included manual movement at the end of the walk. The last daytime run
used 2a2537c. The two daytime runs used the same attack inputs, but
opponent actions, camera cuts and pipeline cache contents can vary.
Battle pacing still needs work.

The renderer snapshots the ten uniform blocks used by the boundary and
copies temporary particle geometry before its memory can be reused.
It uses a neutral cube for a single-layer 32×32 BC4 placeholder requested
as a cube. The night trainer introduction no longer lost those draws.
RG8 and half-float RGBA uploads also succeeded on PS5, including the
56-layer texture encountered on the first turn.

In two movement samples the same turn loaded 189 compressed textures
(39.96 MiB). Upload time went from 23.4 to 14.1 ms. The longest frame
in each 30-second sample was 47.2 and 45.1 ms respectively. Other code
changed between runs. A first turn or a new pipeline can still hitch.

Urbain and the opposing trainers were visible in the captured close-ups.
Intermittent disappearance or flashing at close range remains unverified.

### Close-range running animation in the Battle Zone

To reproduce on PS5, load the nighttime checkpoint, wait until about
two minutes after launch and follow Urbain through the alley. The game
records a set of skinning commands for each level of detail. The first
call for one set came about 1.95 million command handles after recording.
The cache had already evicted those commands. The character could move
with a fixed pose while every draw still reported success.

The replay cache reserves 5.5 MiB of its existing reuse allowance for
compact lists that directly record transform feedback and a separate
5.5 MiB for the indexed passes that read the three output streams.
Handle finalization and emergency reclamation still apply. Look for
`missing_list_refs` in each graphics report. It counts missing references
from calls and copies during that interval, separately from queue submits.

In a 480-frame trace before the change, ten skinning commands were
missing for 82 consecutive frames. Repeating the approach with 0bd0c91
gave 81 distinct pose inputs over 81 frames at the same detail level.
All sampled mesh reads had matching writers. The five-second approach
window delivered 300 real frames in 5.006 seconds with a longest frame
of 24.7 ms. A separate capture showed the turn and alternating strides
through the alley and archway. Capture and trace export stalls are
excluded from these timing results.

The follow-up run reached the second opponent without any logged
command list misses during the approach or the battle. The attack
sample delivered 2,345 real frames in 40.093 seconds (58.49 fps) with
zero generated frames. Five frames exceeded 33.4 ms and two exceeded
50 ms. The longest was 75.4 ms. This sample used the animation fix
with capture idle during attacks. Battle timing still varies.

A later PS5 session logged 7,986 missing references during a close
approach after roughly 22 minutes. Some handles were over 30 million
recordings old. The standalone replay test models this with 11 parts,
three passes and 242 frames. The exact pass breakdown is inferred.
In a host comparison the previous cache discarded all 33 mesh lists,
and the separate mesh allowance retained all 33. This checks command
replay only. A PS5 retest on December 22 showed that the allowances were
not enough: the same approach after 1,400 seconds still lost 1,507
references.

The cache now follows the lifetime the console gives a command handle.
A list stays callable until a later recording writes over the guest
control memory it was recorded to. The cache tracks that address for
every list, gives no allowance to overwritten lists and keeps the
callable ones. The earlier allowances only decide which callable lists
stay if there are ever too many.

The same PS5 approach, 1,400 seconds after launch and 32 million
recordings later, then lost no references. About 5,000 lists were
callable in the alley, using 9.2 MiB of the 176 MiB cache target. The
rest of the cache held overwritten lists. No callable list was evicted
and the game never called an overwritten one. Following Urbain to the
next opponent raised the callable set to 7,484 lists and 12.8 MiB. Both
characters were visible and animated in close-ups 29 minutes after
launch, with no failed draws. The 264 five-second windows before the
approach averaged 59.94 fps, with a longest frame of 33.5 ms. This run
used the same source with extra logging. Screenshot stalls during the
walk are excluded.

## Other checks and limitations

The station exit glow now uses an opacity of one for the missing vertex
component. The texture still controls the fade. The arch, wall and posters
remain visible around the bright doorway in the PS5 capture.

Both Prism Tower particle simulations ran on PS5. A separate 15-second sample
after the effects appeared averaged 29.97 fps. A scene transition later in
the sequence took 118 ms for one frame.

The Opus service now releases decoder slots when the game sends a short
domain close request. A host test exercised 1,024 decoder lifetimes across
two sessions sharing the same domain.

The station launch logged two skipped draw replays and six skipped
clears before station gameplay. An earlier build stopped presenting frames
in one station test. A mutex timeout race was reproduced and fixed
separately. The cause of that earlier stall is unconfirmed.

These results cover the opening, station, first plaza, first battle and
part of the Battle Zone. New shader compilation and loading can still
cause stalls. Some shots in the narrated
sequence were dark on the earlier pack. The updated pack was verified in
the plaza, and the full narration still needs a second pass. Later areas,
other battles and the original Switch edition remain untested. See the [bring-up plan](docs/ZA_BRINGUP_PLAN.md)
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

Pokopia-specific work (its frame-generation tuning, voice
routing) is still in the tree and is replaced or removed as Z-A bring-up reaches it. Many names
in the code still say `pokopia`; they are renamed as each part is reworked.

## Render resolution

The port menu offers 720p, 900p, 1080p (the game's own), 1296p and 1440p; a change applies after a
restart. Below 1080p only the 3D scene is drawn smaller, through the game's own override, and the
UI stays 1080p. Above it the engine's window, UI and scene images grow: `ps5/build/winbuild.py`
patches the lifted code that sets them (`ZA_PATCHES`) and `pokopia_boot_scale_image()` in
`boot/r41-cold-check/boot_budget.c` scales the size constants in the game's data. At 1440p the
tested streets and cutscenes stay at 60 fps.

## Button prompts

PlayStation, Xbox or Nintendo prompts, with Circle or Cross (B or A) to confirm. All symbols are
drawn by scripts in this repository. The UI's icons are swapped when their textures are uploaded
(`ps5/scripts/gen-za-icons.py`), the buttons inside texts when the game loads its two button fonts
(`ps5/scripts/gen-za-font.py`; a change shows there after a restart).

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
