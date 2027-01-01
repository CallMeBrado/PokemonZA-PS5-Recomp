#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Assemble the Pokémon Z-A PS5 Builder release folder and zip.

    python make-release.py --app <PokemonZAPS5Builder.exe build folder> --out <dist folder>
                           [--toolchain-zip toolchain-2.zip] [--python-zip python-...-embed-amd64.zip]

Pass the pinned toolchain ZIP. 
Without --python-zip, the script fetches the pinned embedded Python ZIP.
The result holds no game data: the builder makes everything game-derived on the user's PC.

    PokemonZAPS5Builder/
      PokemonZAPS5Builder.exe       the window (.NET Framework 4.8)
      builder/                    pipeline.py, the exFAT writer, the default icon
      source/                     the port's sources the build compiles (source-files.txt)
      toolchain/                  PS5 SDK, RADV, native tooling (make-toolchain-pack.py)
      python/                     Python 3.13 embeddable (PSF license)
      README.txt, LICENSE
"""
import argparse
import hashlib
import shutil
import sys
import urllib.request
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
VERSION = (HERE / "VERSION").read_text(encoding="ascii").strip()

PYTHON = ("https://www.python.org/ftp/python/3.13.17/python-3.13.17-embed-amd64.zip",
          "9e35319bffedab8b36ad44d8f377cb4f1733bcec257a0b6d04d94f01486ddb38")
# toolchain-2.zip (the toolchain-2 release): toolchain 1 with ps5-native-tool.exe rebuilt for baseline x86-64
# by ps5/build/build-native-tool.cmd; toolchain 1 was 1a1357e7...c6447684.
TOOLCHAIN_SHA256 = "30cdc3daad163674c748ae04ce9b1f088cc8670ee3c489546ac1d4cb65749811"

BUILDER_FILES = ["pipeline.py", "default-icon0.png", "main-port.sites"]

README = """Pokémon Z-A PS5 Builder {version}

Builds the PS5 version of Pokémon Legends: Z-A (PPSA94013) from your own copy of the game.

You need
  - a dump of the Nintendo Switch 2 Edition, version 2.0.2 (update 393216), made with your own console and keys:
      <dump>\\updates\\393216\\exefs (decrypted NSOs) and <dump>\\updates\\393216\\romfs (extracted),
      or a folder that holds exefs and romfs, or a .nup package;
  - Windows 10 or 11 (x64), about 25 GB free while it builds, and an internet connection for the first build.
    It downloads about 600 MB: build tools, and the translated shaders from the port's own release.

Use
  1. Run PokemonZAPS5Builder.exe.
  2. Pick the dump and a local output folder.
  3. Choose the PPSA94013 folder, an exFAT image (.exfat), a UFS2 image (.ffpkg), or FTP upload.
     For FTP, start the PS5's FTP server and enter its IP address (default port 2121). The title is made on the
     computer first, then uploaded to /data/homebrew/PPSA94013 when that folder is free.
  4. Press Build. Stop at any time. Press Build again to continue where it stopped.

The title has the same ID as the one from RecompStore, so a PS5 can have one of them at a time. Both use the same saves
and settings in /data/pokemon-za.

What it does
  Checks the dump, translates the game code, compiles and links the PS5 runtime with Zig's clang and the PS5 payload
  SDK, signs eboot.bin, and adds the shaders and your game data.

Licences
  The builder and the port: GPL-3.0-or-later (LICENSE). toolchain\\SOURCES.txt lists the toolchain's sources and
  licences; python\\LICENSE.txt is Python's. nup-extract.exe contains Zstandard (BSD-3-Clause). Downloaded at build
  time: Pokopia PC 0.1.1 and 0.2.0 (drakolordx7/switch2-recomp, GPL-3.0) and, for .ffpkg, UFS2Tool 4.1
  (SvenGDK/UFS2Tool, BSD-2-Clause).
"""


def fetch(url, digest, cache):
    cache.mkdir(parents=True, exist_ok=True)
    path = cache / url.rsplit("/", 1)[1]
    if not path.exists() or hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        print("downloading", url, flush=True)
        with urllib.request.urlopen(url, timeout=120) as r:
            path.write_bytes(r.read())
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        sys.exit(f"{url}: SHA-256 mismatch")
    return path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--app", required=True, type=Path)
    ap.add_argument("--out", required=True, type=Path)
    ap.add_argument("--toolchain-zip", required=True, type=Path)
    ap.add_argument("--python-zip", type=Path)
    ap.add_argument("--launcher-payload", action="store_true",
                    help="build the launcher payload ZIP with the toolchain packaged as a separate resource")
    a = ap.parse_args()
    cache = a.out / "downloads"
    python_zip = a.python_zip or fetch(*PYTHON, cache)
    toolchain_zip = a.toolchain_zip
    with toolchain_zip.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != TOOLCHAIN_SHA256:
            sys.exit(f"{toolchain_zip} does not match the pinned toolchain SHA-256")

    root = a.out / "PokemonZAPS5Builder"
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    for name in ("PokemonZAPS5Builder.exe", "PokemonZAPS5Builder.exe.config", "nup-extract.exe"):
        if (a.app / name).exists():
            shutil.copy2(a.app / name, root / name)
    for name in ("PokemonZAPS5Builder.exe", "nup-extract.exe"):
        if not (root / name).exists():
            sys.exit(f"{a.app} has no {name}")

    builder = root / "builder"
    builder.mkdir()
    for name in BUILDER_FILES:
        shutil.copy2(HERE / name, builder / name)
    shutil.copytree(HERE / "mkpfs_exfat", builder / "mkpfs_exfat", ignore=shutil.ignore_patterns("__pycache__"))

    source = root / "source"
    files = [f for f in (HERE / "source-files.txt").read_text(encoding="utf-8").split("\n") if f]
    for rel in files:
        dest = source / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / rel, dest)

    with zipfile.ZipFile(toolchain_zip) as z:
        if "toolchain/VERSION" not in z.namelist():
            sys.exit(f"{toolchain_zip} is not a toolchain pack")
        if not a.launcher_payload:
            z.extractall(root)
    with zipfile.ZipFile(python_zip) as z:
        z.extractall(root / "python")

    (root / "README.txt").write_text(README.format(version=VERSION), encoding="utf-8", newline="\r\n")
    license_file = REPO / "LICENSE"
    if license_file.exists():
        shutil.copy2(license_file, root / "LICENSE.txt")
        shutil.copy2(license_file, source / "LICENSE")

    filename = "PokemonZAPS5Builder-payload.zip" if a.launcher_payload else f"PokemonZAPS5Builder-{VERSION}.zip"
    archive = a.out / filename
    if archive.exists():
        archive.unlink()
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for p in sorted(root.rglob("*")):
            if p.is_file():
                z.write(p, p.relative_to(a.out).as_posix())
    print(f"{archive}: {archive.stat().st_size / 2**20:.1f} MiB, {len(files)} source files")


if __name__ == "__main__":
    main()
