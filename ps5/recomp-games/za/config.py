# SPDX-License-Identifier: GPL-3.0-or-later
"""Recompiler config for Pokemon Legends: Z-A (Nintendo Switch 2 Edition).

Copied into switch2-recomp's recomp/games/za/ by ps5/builder/pipeline.py, so `--game za` finds it. Identity and the
module list come from ps5/game.json (passed as NXRECOMP_GAME_PROFILE, or found next to this file's source copy).
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
from nxrecomp.config import GameConfig, ModuleSpec          # noqa: E402

_profile = os.environ.get("NXRECOMP_GAME_PROFILE") or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                                     "game.json")
with open(_profile, encoding="utf-8") as _f:
    _GAME = json.load(_f)

BUILDS = {_GAME["main_build_id"].upper(): _GAME["game_version"]}


class Config(GameConfig):
    name = _GAME["id"]
    version = _GAME["game_version"]
    build_id = _GAME["main_build_id"].upper()
    modules = [ModuleSpec(m["name"], int(m["base"], 16), m["name"]) for m in _GAME["modules"]] + \
              [ModuleSpec("rtld", int(_GAME["rtld"]["base"], 16), "rtld")]
    overrides = {}
    # rtld's process entry (0x0) has no FDE, symbol or direct branch, so discovery never roots it
    extra_entries = {"rtld": [0x0], **{name: [int(v, 16) for v in values]
                                       for name, values in _GAME.get("extra_entries", {}).items()}}
    patches = None
    # Applied by ps5/recomp-games/patch_upstream.py: unresolved `br` in these functions stays inside them.
    local_br_functions = {name: {int(v, 16) for v in values}
                          for name, values in _GAME.get("local_br_functions", {}).items()}
