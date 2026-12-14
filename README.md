# Pokémon Legends: Z-A on PS5

Unofficial, fan-made project to run Pokémon Legends: Z-A natively on PS5, from your own copy of
the game. See [LEGAL.md](LEGAL.md).

## Current status

The Nintendo Switch 2 Edition (update 393216) boots on PS5. Controller input works through
language selection, appearance selection, name entry and confirmation. The opening 3D view
of Lumiose City renders. There are still visual artifacts and stalls during scene changes.
Free movement and save loading remain unverified.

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
