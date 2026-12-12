# Pokémon Legends: Z-A on PS5: bring-up plan

Nothing here is started. Nothing is tested on the PS5 until Brad says so.

## Phase 0: tools and dump (PC only)

- Pick the exact Switch 2 Edition version to support and record its build ID. The port checks
  for that one version, as the Pokopia port does.
- Check whether the Switch 2 recompiler and shader tools this tree uses (Pokopia Recomp, fetched
  into `upstream/`) are game-agnostic. If they assume Pokopia anywhere (module layout,
  function lists, patch tables), make them take Z-A's ExeFS.
- Recompile Z-A's `main`, `sdk` and `subsdk*` modules and link them against the runtime.
  `sdk` should be close to Pokopia's: same SDK family.

## Phase 1: reach the first frame (Windows build first, then PS5 once allowed)

- Boot the loader with Z-A's modules and RomFS, and fix each stop it reports in turn:
  "unsupported applet-service request", unknown service commands, missing SVCs. The log names
  each one.
- Expect new services: Game Freak's engine may use `audren` (audio renderer) where Pokopia used
  `audout`, plus more of `nifm`, `friends` and `prepo`.
- Graphics: NVN calls Pokopia never made, new texture formats, new compute paths.

## Phase 2: title screen and in-game

- Shaders: log missing shader keys (`NVN shader cache result=... key=`) and grow a Z-A shader
  list, as `ps5/builder/shader_order.txt` was grown for Pokopia.
- Memory: Pokopia already reserves about 8 GB guest heap plus 4 GB graphics, and ran out of
  graphics memory in long sessions. Measure Z-A with the memory ledger
  (`gfx-bridge/vk_ledger.c`) from the start and budget for it.
- Remove or rework Pokopia-only fixes the moment they get in the way: render-resolution/SSAO
  constants, the loading frame cap, frame-generation tuning, cry/voice routing, light bar
  conversation colours.

## Phase 3: release shape

- New title art in `ps5/title/` (icon, banner, splash). The current art is Pokopia's.
- Telemetry project `pokemon-za-ps5` must be added to the log server's `PROJECTS` allowlist
  before reports are accepted.
- Bring back the workflows from `ps5/ci-disabled/` with Z-A names.
- RecompStore listing for `PPSA94012`.

## Later: Switch 1 version

Same services and PS5 side, but the older SDK and a Maxwell GPU path in the graphics bridge
(shader translation, some texture and command details).
