# SPDX-License-Identifier: GPL-3.0-or-later
"""The supported game, from ps5/game.json: what the build scripts check and translate.

    from game_profile import GAME
    GAME.main_build_id, GAME.files["sdk"], GAME.modules, GAME.has("subsdk0")
"""
import json
from pathlib import Path

PROFILE = Path(__file__).resolve().parent / "game.json"


class Game:
    def __init__(self, data):
        self.id = data["id"]
        self.title = data["title"]
        self.update = data["update"]
        self.game_version = data["game_version"]
        self.romfs_marker = data["romfs_marker"]
        self.main_build_id = data["main_build_id"]
        self.files = dict(data["files"])
        # (name, base, index, shards), in lift order
        self.modules = [(m["name"], int(m["base"], 16), m["index"], m["shards"]) for m in data["modules"]]
        self.rtld_base = int(data["rtld"]["base"], 16)
        self.rtld_index = data["rtld"]["index"]

    def has(self, name):
        return any(m[0] == name for m in self.modules)

    def module_names(self):
        """Guest modules with an image in modules/, rtld last."""
        return [m[0] for m in self.modules] + ["rtld"]


GAME = Game(json.loads(PROFILE.read_text(encoding="utf-8")))
