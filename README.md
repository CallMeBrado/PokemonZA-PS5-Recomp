# Pokémon Legends: Z-A on PS5

Unofficial, fan-made project to run Pokémon Legends: Z-A natively on PS5, from your own copy of
the game. See [LEGAL.md](LEGAL.md).

## Current status

The Nintendo Switch 2 Edition (update 393216) reaches the movement tutorial on
the platform at Gare de Lumiose on PS5. The game created an autosave there.
After a restart, pressing A at the title screen loaded that save. Walking and
camera rotation both worked on the platform.

The tested build uses a local 15,413-entry shader pack. Some effects are missing.
Adding a later batch of particle shaders caused the app to close during the
Prism Tower sequence. The tested index leaves that batch out. No translated
game shaders or save data are included here.

The station uses a temporary ambient lighting pass that combines the original
base color, occlusion and emission. Define `ZA_ORIGINAL_LIGHTING` to investigate
the original pass, which rendered most of the platform black. Shadows and
reflections are incomplete. Expect low frame rates and stalls. A previous
station run stopped presenting frames after about 90 seconds of gameplay.
Later areas and battles remain unverified.

This is a development build. The original Switch edition has not been tested.
See the [bring-up plan](docs/ZA_BRINGUP_PLAN.md) for the original scope.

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
