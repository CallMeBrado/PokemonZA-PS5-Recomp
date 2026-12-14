# Pokémon Legends: Z-A on PS5

Unofficial, fan-made project to run Pokémon Legends: Z-A natively on PS5, from your own copy of
the game. See [LEGAL.md](LEGAL.md).

## Current status

The Nintendo Switch 2 Edition (update 393216) reaches the movement tutorial at
Gare de Lumiose on PS5. The station autosave loads from the title screen.
The original lighting shader now runs with the corrected fullscreen vertex
position. The renderer also handles depth and stencil resampling, HDR image
writes, layered lighting, the first bloom levels and indexed particle meshes.

The platform canopy, columns, arched wall, lamps, benches and fencing are
visible in the tested station views. The renderer reads indexed indirect
commands and instance offsets directly from GPU memory. Three visibility
shaders now use 32-lane subgroups on PS5, count each group once and reserve
space for every visible instance. This fixed the gaps and flickering wall
sections seen when turning the camera toward the posters.

The tested local pack contains 15,461 translated shaders. A separate test
profile ran the opening through Prism Tower and into the daytime train scene.
The station test used the regular save profile. The repository excludes the
game, translated shaders, pipeline cache and saves.

The default target is 30 fps (29.97 on the tested 119.88 Hz output). The
renderer caches Vulkan pipelines locally in `/data/pokemon-za/graphics-v1.cache`
and checks device and driver compatibility before loading the file.

With the restored geometry, 16 cycles of back-and-forth movement and camera
turns on PS5 produced 5,710 presentations in 190.532 seconds (29.969 fps).
Five-second windows ranged from 29.89 to 30.05 fps. Five frame intervals
exceeded 50 ms and the longest was 57.3 ms. The timed run used a warm
pipeline cache and excluded loading and screenshot capture. The log showed
no missing command lists, unsupported shaders, failed draws or skipped draw
replays during that interval.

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

These results cover the opening and the station. New shader compilation and
loading can still cause stalls. Lighting and effects have not been compared
frame by frame with the original game. Later areas, battles and the original
Switch edition remain untested. See the [bring-up plan](docs/ZA_BRINGUP_PLAN.md)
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
