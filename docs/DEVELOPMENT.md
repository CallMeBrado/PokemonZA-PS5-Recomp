# How the port works

## Native 60 fps on PS5

Hold the DualSense touchpad for one second to open Port settings. Set
**Frame rate cap** to **60 fps** and **Frame generation** to **Off**.
To return to the original timing, choose **30 fps**.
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

## Making a release

The RecompStore zip has two halves:

1. `ps5/build/make-store-release.py` builds the app itself. It needs no dump, and its guard fails the build if
   anything from the game is in it.
2. `ps5/build/make-store-game.py` adds the translated game code (`port/za-game.elf`), all 20,444 translated shaders
   and a filled pipeline cache. Its guard refuses the game's executables and assets.

The version is in `ps5/builder/VERSION`, the notes in `docs/releases/`. The Windows builder is made with:

```
ps5\builder\build-nup-extract.cmd
dotnet build ps5/builder/app/PokemonZAPS5Builder.csproj -c Release -o build/app
copy ps5\builder\out\nup-extract.exe build\app
python ps5/builder/make-release.py --launcher-payload --app build/app --out dist --toolchain-zip toolchain-2.zip
dotnet build ps5/builder/standalone/PokemonZAPS5Builder.Standalone.csproj -c Release -o dist/standalone -p:PayloadPath=<full path of dist/PokemonZAPS5Builder-payload.zip> -p:ToolchainPath=<full path of toolchain-2.zip>
```

It takes the translated shaders and the pipeline cache from the release pinned in `pipeline.py` (`DOWNLOADS["shaders"]`).
