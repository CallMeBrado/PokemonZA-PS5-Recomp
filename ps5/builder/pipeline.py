#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Pokemon Legends: Z-A PS5 builder: turns the user's own dump (ps5/game.json) into the PS5 title PPSA94013.

Run by PokemonZAPS5Builder.exe with the bundled Python, or by hand:

    python -I pipeline.py --dump <dump folder> --out <output folder>
                          [--formats folder,exfat,ffpkg,ftp,store] [--ps5-ip host[:port]] [--icon icon0.png] [--jobs N] [--keep]

The dump is a folder with base/ and updates/<update>/ (ps5/game.json), a folder with exefs/ (decrypted NSOs) and
romfs/, or a .nup package. Nothing of the game ships with the builder; every game-derived file is made here.

Steps (each one is resumable: a step counts once its marker is in <out>/work/done):
  verify    the ExeFS against ps5/game.json; romfs present
  tools     Pokopia PC 0.1.1 (zig, lifter) and the switch2-recomp 0.2.0 sources,
            downloaded once into the builder's cache and checked against pinned SHA-256s
  source    a private copy of the port's sources, where the generators write
  lift      main (switch2-recomp 0.2.0), sdk (Pokopia PC 0.1.1's lifter + the port's graphics sites)
  generate  rtld and the module images (cpu-probe/generate.py, loader-probe/prepare.py)
  shaders   the translated shaders and compiled pipelines of the port's release, downloaded once
  build     winbuild.py: compile, link, sign
  title     <out>/PPSA94013: eboot.bin, sce_sys, sce_module, modules, shaders, romfs
  export    the folder, an exFAT image and/or a UFS2 .ffpkg (both for ShadowMountPlus)
  store     the game module by itself (<out>/PokopiaGamePackage), for ps5/build/make-store-game.py

Lines on stdout for the app: @progress <step> <done> <total> <text>  |  @log <text>  |  @error <text>
|  @done <path>. A file <out>/work/cancel stops the build (exit 2); running it again continues.
Exit codes: 0 done, 1 error, 2 cancelled.
"""
import argparse
from contextlib import closing, contextmanager
import ftplib
import hashlib
import ipaddress
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import threading
import time
import urllib.parse
import urllib.request
import uuid
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
APP = HERE.parent                      # the builder's folder: builder/, source/, toolchain/, python/, cache/
TITLE_ID = "PPSA94013"
FTP_ROOT = "/data/homebrew"
FTP_PORT = 2121
# ps5/: beside this folder in the source tree, in source/ in a release
PS5 = HERE.parent if (HERE.parent / "game_profile.py").is_file() else APP / "source/ps5"
sys.path.insert(0, str(PS5))
from game_profile import GAME, PROFILE  # noqa: E402

GAME_VERSION = GAME.update
FORMAT = 1                             # bump when the work layout changes: older work folders start over

# Downloads, pinned. Pokopia PC (drakolordx7/switch2-recomp, GPL-3.0) provides zig, the lifter
# and its Python; its 0.2.0 sources provide the lifter the port's main/subsdk0 build uses.
DOWNLOADS = {
    "recomp": ("https://github.com/drakolordx7/switch2-recomp/releases/download/v0.1.1/PokopiaRecomp-0.1.1-win64.zip",
               "170493047c51608e570dd081b57e4a1b80b665e54a9b6fdaa071df95a4674258", "PokopiaRecomp-0.1.1-win64.zip"),
    "upstream": ("https://github.com/drakolordx7/switch2-recomp/archive/refs/tags/v0.2.0.tar.gz",
                 "396728c6027c09540afaaf95690228d4b0ce19fcafa6e54bfa33487072b21668", "switch2-recomp-0.2.0.tar.gz"),
    # The translated shaders and the compiled pipelines come from the port's own release: finding them in a dump takes
    # a decompressor that cannot be shipped with the builder. Any release's do; a newer one only has more of them.
    "shaders": ("https://github.com/CallMeBrado/PokemonZA-PS5-Recomp/releases/download/v1.0.3/PPSA94013-1.0.3.zip",
                "a3f7ed8f374bf117a8ea1ebe56c16a9257be537d70227c05848cf072fc2e9fc0", "PPSA94013-1.0.3.zip"),
    "ufs2tool": ("https://github.com/SvenGDK/UFS2Tool/releases/download/v4.1/win-x64-selfcontained.zip",
                 "e772e1bbef2609c1afb19ae9d5acccc0b62770c88a3494bca525e4116846628b", "UFS2Tool-4.1-win-x64.zip"),
}

# The supported dump, from ps5/game.json.
DUMP_VERSION = GAME.game_version
MAIN_BUILD_ID = GAME.main_build_id
DUMP_SHA256 = GAME.files

# name, guest base, NxModule index, shards, lifter ("upstream" 0.2.0 or "release" 0.1.1, which the Pokopia port used
# for sdk). No subsdk0: Z-A's exefs has main, sdk and rtld.
LIFTS = [(name, base, index, shards, "release" if name == "sdk" else "upstream")
         for name, base, index, shards in GAME.modules]
CREATE_NO_WINDOW = 0x08000000
BELOW_NORMAL = 0x00004000


def say(kind, *parts):
    text = " ".join(str(p) for p in parts).replace("\r", "").replace("\n", "\\n")
    print(f"@{kind} {text}", flush=True)


def progress(step, done, total, text):
    say("progress", step, done, total, text)


class Fail(Exception):
    pass


class Cancelled(Exception):
    pass


def ftp_endpoint(address):
    text = (address or "").strip()
    error = "Enter the PS5 IP address or hostname, optionally followed by :port (default 2121)."
    if not text or not re.fullmatch(r"[a-zA-Z0-9.:%_\[\]-]+", text):
        raise Fail(error)
    try:
        if text.count(":") > 1 and not text.startswith("["):
            host, port = str(ipaddress.IPv6Address(text)), FTP_PORT
        else:
            parsed = urllib.parse.urlsplit("//" + text)
            host, port = parsed.hostname, parsed.port
            if not host or text.endswith(":") or port == 0 or ("]" in text and not re.fullmatch(r"\[[^\]]+\](?::\d+)?", text)):
                raise ValueError()
            port = FTP_PORT if port is None else port
    except ValueError:
        raise Fail(error) from None
    return host, port


@contextmanager
def ftp_session(endpoint):
    host, port = endpoint
    try:
        with closing(ftplib.FTP()) as ftp:
            ftp.connect(host, port, timeout=30)
            ftp.login()
            yield ftp
    except ftplib.all_errors as exc:
        raise Fail(f"FTP {host}:{port}: {exc}") from exc


def ftp_entry(ftp, name):
    # This PS5 server accepts LIST in the working directory. Some servers
    # return 550 on NLST for an empty directory; a successful LIST settles it.
    try:
        return any(path.rstrip("/").split("/")[-1] == name for path in ftp.nlst())
    except ftplib.error_perm:
        lines = []
        ftp.retrlines("LIST", lines.append)
        for line in lines:
            if line.startswith("total "):
                continue
            parts = line.split(None, 8)
            if len(parts) != 9 or not parts[0].startswith(("-", "d", "l")):
                raise Fail("The FTP server returned an unrecognized directory listing; cannot safely check the destination.")
            if parts[8].split(" -> ", 1)[0] == name:
                return True
        return False


def ftp_destination(ftp, create_root=False):
    try:
        ftp.cwd(FTP_ROOT)
    except ftplib.error_perm:
        ftp.cwd("/data")
        if ftp_entry(ftp, "homebrew"):
            raise Fail(f"FTP access to {FTP_ROOT} was denied.")
        if not create_root:
            return
        ftp.mkd("homebrew")
        ftp.cwd(FTP_ROOT)
    if ftp_entry(ftp, TITLE_ID):
        raise Fail(f"{FTP_ROOT}/{TITLE_ID} already exists on the PS5. The builder cannot replace an existing title.")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def free_gib(path):
    return shutil.disk_usage(path).free / 2**30


# --- running tools ------------------------------------------------------------------------------
class Runner:
    """Runs tool processes at below-normal priority; kills them all when the cancel file appears."""

    def __init__(self, cancel_file):
        self.cancel_file = cancel_file
        self.procs = set()
        self.lock = threading.Lock()
        self.cancelled = False
        threading.Thread(target=self._watch, daemon=True).start()

    def _watch(self):
        while True:
            if self.cancel_file.exists():
                self.cancelled = True
                with self.lock:
                    for p in list(self.procs):
                        try:
                            p.kill()
                        except OSError:
                            pass
            time.sleep(0.3)

    def check(self):
        if self.cancelled or self.cancel_file.exists():
            self.cancelled = True
            raise Cancelled()

    def run(self, cmd, what, cwd=None, env=None, on_line=None):
        self.check()
        flags = CREATE_NO_WINDOW | BELOW_NORMAL if os.name == "nt" else 0
        p = subprocess.Popen([str(c) for c in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             stdin=subprocess.DEVNULL, cwd=cwd, env=env, creationflags=flags)
        with self.lock:
            self.procs.add(p)
        tail = []
        for raw in p.stdout:
            line = raw.decode("utf-8", "replace").rstrip()
            tail.append(line)
            del tail[:-40]
            if on_line:
                on_line(line)
        rc = p.wait()
        with self.lock:
            self.procs.discard(p)
        self.check()
        if rc:
            raise Fail(f"{what} failed (exit {rc}):\n" + "\n".join(tail))
        return tail


# --- the build ----------------------------------------------------------------------------------
class Builder:
    def __init__(self, a):
        self.dump = Path(a.dump).resolve()
        self.out = Path(a.out).resolve()
        self.work = Path(a.work).resolve() if a.work else self.out / "work"
        # A .nup file: its exefs\ and romfs\ are extracted into the work folder first (extract_nup)
        self.nup = self.dump if self.dump.is_file() and self.dump.suffix.lower() == ".nup" else None
        if self.nup:
            self.dump = self.work / "nup"
        self.formats = [f for f in a.formats.split(",") if f]
        if not self.formats or set(self.formats) - {"folder", "exfat", "ffpkg", "ftp", "store"}:
            raise Fail("Choose at least one valid export format: folder, exfat, ffpkg, ftp or store.")
        # store alone needs no full title (no runtime build, no title folder)
        self.full_title = bool(set(self.formats) - {"store"})
        self.ftp_endpoint = ftp_endpoint(a.ps5_ip) if "ftp" in self.formats else None
        self.icon = Path(a.icon).resolve() if a.icon else None
        self.jobs = max(1, a.jobs)
        self.keep = a.keep
        self.cache = Path(a.cache).resolve() if a.cache else APP / "cache"
        self.toolchain = Path(a.toolchain).resolve() if a.toolchain else APP / "toolchain"
        self.source = Path(a.source).resolve() if a.source else APP / "source"
        self.recomp_dir = Path(a.recomp).resolve() if a.recomp else None
        self.shader_pack = Path(a.shader_pack).resolve() if a.shader_pack else None
        self.no_shaders = a.no_shaders
        game = self.dump if self.nup or (self.dump / "exefs/main").is_file() else self.dump / "updates" / GAME_VERSION
        self.exefs, self.romfs = game / "exefs", game / "romfs"
        self.src = self.work / "src"
        self.done_dir = self.work / "done"
        self.runner = None
        self.env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1", PYTHONUTF8="1")

    # markers
    def is_done(self, step):
        return (self.done_dir / step).exists()

    def mark(self, step):
        self.done_dir.mkdir(parents=True, exist_ok=True)
        (self.done_dir / step).write_text(time.strftime("%Y-%m-%d %H:%M:%S\n"), encoding="ascii")

    def python(self):
        """Pokopia PC 0.1.1's own Python runs the build steps: its lifter needs the lz4 and capstone modules
        that Python carries (site-packages). The builder's bundled Python only runs this script."""
        return [str(self.recomp / "tools/python/python.exe"), "-I"]

    # --- .nup -------------------------------------------------------------------------------------
    def extract_nup(self):
        """The .nup's game exefs and romfs folders into <work>/nup, with nup-extract.exe (zstd-compressed files unpacked).
        Done again only when the .nup changes."""
        st = self.nup.stat()
        source = f"{self.nup}|{st.st_size}|{int(st.st_mtime)}"
        marker = self.dump / ".from-nup"
        if marker.is_file() and marker.read_text(encoding="utf-8") == source and (self.exefs / "main").is_file():
            return
        tool = next((p for p in (APP / "nup-extract.exe", HERE / "nup-extract.exe", HERE / "out" / "nup-extract.exe")
                     if p.is_file()), None)
        if not tool:
            raise Fail("nup-extract.exe is missing from the builder's folder. Download the builder again, or extract "
                       "the .nup's exefs and romfs yourself and pick that folder.")
        if free_gib(self.work) < st.st_size / 2**30 * 1.1 + 25:
            say("log", f"The .nup is extracted into {self.dump} first: that needs about {st.st_size / 2**30:.0f} GiB "
                       "more free space on top of the build's 25 GiB.")
        shutil.rmtree(self.dump, ignore_errors=True)
        self.dump.mkdir(parents=True, exist_ok=True)
        say("log", f"Extracting the game files from {self.nup.name}")

        def line(text):
            parts = text.split(" ", 2)
            if parts[0] == "file" and len(parts) == 3 and "/" in parts[1]:
                done, total = parts[1].split("/")
                progress("verify", int(done) - 1, int(total), f"Extracting the .nup: {parts[2]}")

        self.runner.run([tool, self.nup, self.dump], "Extracting the .nup", on_line=line)
        marker.write_text(source, encoding="utf-8")

    # --- verify -------------------------------------------------------------------------------
    def verify(self):
        if not self.exefs.is_dir():
            raise Fail(f"{self.exefs} was not found. Pick the dump folder that holds base\\ and updates\\{GAME_VERSION}\\ "
                       f"({GAME.title}, update {GAME_VERSION}).")
        if not (self.romfs / GAME.romfs_marker).is_file():
            raise Fail(f"{self.romfs} has no {GAME.romfs_marker}. Extract the update's romfs (decrypted) there.")
        head = (self.exefs / "main").read_bytes()[:0x60] if (self.exefs / "main").is_file() else b""
        if head[:4] != b"NSO0":
            raise Fail("exefs\\main is not a decrypted NSO. Extract the game files with your own keys first.")
        if head[0x40:0x54].hex() != MAIN_BUILD_ID:
            raise Fail(f"This is a different version of the game (main build ID {head[0x40:0x54].hex()}). "
                       f"The builder supports {GAME.title} {DUMP_VERSION}.")
        names = list(DUMP_SHA256)
        for i, name in enumerate(names):
            progress("verify", i, len(names), f"Checking your game files: {name}")
            path = self.exefs / name
            if not path.is_file():
                raise Fail(f"exefs\\{name} is missing. Pick the exefs of a complete dump.")
            if sha256(path) != DUMP_SHA256[name]:
                raise Fail(f"exefs\\{name} does not match {GAME.title} {DUMP_VERSION}. Re-dump the game, or check that "
                           f"update {GAME_VERSION} is installed.")
        progress("verify", len(names), len(names), f"Game files match {GAME.title} {DUMP_VERSION}")

    # --- downloads ----------------------------------------------------------------------------
    def fetch(self, key):
        url, digest, name = DOWNLOADS[key]
        self.cache.mkdir(parents=True, exist_ok=True)
        path = self.cache / name
        if path.is_file() and sha256(path) == digest:
            return path
        tmp = path.with_suffix(path.suffix + ".part")
        say("log", f"Downloading {url}")
        try:
            with urllib.request.urlopen(url, timeout=60) as r, open(tmp, "wb") as f:
                total = int(r.headers.get("Content-Length") or 0)
                got = 0
                while True:
                    self.runner.check()
                    block = r.read(1 << 20)
                    if not block:
                        break
                    f.write(block)
                    got += len(block)
                    progress("tools", got >> 20, max(total >> 20, 1), f"Downloading {name}: {got >> 20} MiB")
        except OSError as e:
            raise Fail(f"Downloading {url} failed: {e}. Check the internet connection, or put {name} in {self.cache} "
                       "by hand.")
        if sha256(tmp) != digest:
            tmp.unlink()
            raise Fail(f"{name} from {url} is not the expected file (SHA-256 mismatch).")
        os.replace(tmp, path)
        return path

    def tools(self):
        """Pokopia PC 0.1.1's tools folder and the switch2-recomp 0.2.0 sources, from the cache."""
        if self.recomp_dir:                           # a Pokopia PC 0.1.1 folder given by hand (development)
            self.recomp = self.recomp_dir
        else:
            self.recomp = self.cache / "PokopiaRecomp-0.1.1"
            if not (self.recomp / ".complete").exists():
                archive = self.fetch("recomp")
                progress("tools", 0, 1, "Unpacking Pokopia PC 0.1.1 tools")
                if self.recomp.exists():
                    shutil.rmtree(self.recomp)
                with zipfile.ZipFile(archive) as z:
                    members = [m for m in z.infolist() if wanted_recomp_file(m.filename)]
                    for i, member in enumerate(members):
                        if i % 50 == 0:
                            self.runner.check()
                            progress("tools", i, len(members), f"Unpacking Pokopia PC 0.1.1 tools: {i} of {len(members)} files")
                        z.extract(member, self.cache)
                (self.recomp / ".complete").write_text("ok\n")
        self.upstream_tar = self.fetch("upstream")
        for need in ("tools/python/python.exe", "tools/build/zig/zig.exe", "tools/build/recomp/nxrecomp"):
            if not (self.recomp / need).exists():
                raise Fail(f"{self.recomp / need} is missing; delete {self.recomp} and run again.")
        self.zig = self.recomp / "tools/build/zig/zig.exe"
        self.release_recomp = self.recomp / "tools/build/recomp"
        self.env["ZIG_GLOBAL_CACHE_DIR"] = str(self.work / "zig-cache")
        self.env["ZIG_LOCAL_CACHE_DIR"] = str(self.work / "zig-cache")

    # --- source -------------------------------------------------------------------------------
    def make_source(self):
        if self.is_done("source"):
            # Completed work folders can retain older build scripts and runtime inputs.
            game_build = ("ps5/build/patch-lift.py", "ps5/build/native-inflate.h", "ps5/build/winbuild.py")
            runtime_inputs = {
                "boot/r41-cold-check/loader_native.c": ("loader_native",),
                "boot/r41-cold-check/za_pipeline_cache.h": ("loader_native",),
                "boot/r41-cold-check/boot_budget.c": ("boot_budget",),
                "boot/r41-cold-check/za_fiber.inc": ("boot_budget",),
                "gfx-bridge/live_draw.c": ("live_draw",),
                "gfx-bridge/live_draw_generic.inc": ("live_draw",),
                "gfx-bridge/live_draw.h": ("live_draw", "loader_native", "nvn_replay"),
                "gfx-bridge/live_texture_upload.c": ("live_texture_upload",),
                "gfx-bridge/nvn_front.c": ("nvn_front",),
                "gfx-bridge/nvn_replay.c": ("nvn_replay",),
                "gfx-bridge/osk.c": ("osk",),
                "gfx-bridge/port_settings.c": ("port_settings",),
                "gfx-bridge/vk_adapter.c": ("vk_adapter",),
                "gfx-bridge/vk_adapter.h": ("live_compute", "live_draw", "live_texture_upload", "loader_native",
                                            "nvn_replay", "setup_screen", "vk_adapter", "vk_copy", "vk_program"),
                "gfx-bridge/vk_program.c": ("vk_program",),
                "gfx-bridge/vk_program.h": ("live_draw", "loader_native", "nvn_replay", "vk_program"),
                "gfx-bridge/debug_overlay_pixels.h": ("loader_native", "live_present"),
                "gfx-bridge/orbis_memory.c": ("orbis_memory",),
                "gfx-bridge/orbis_memory.h": ("loader_native", "orbis_memory"),
                "horizon/hwopus.c": ("hwopus",),
                "horizon/key_sync.c": ("key_sync",),
                "horizon/thread.c": ("thread",),
                "horizon/thread.h": ("loader_native", "thread"),
            }

            def current(name):
                shipped, staged = self.source / name, self.src / name
                if not shipped.is_file():
                    return not staged.is_file()
                return staged.is_file() and staged.read_bytes() == shipped.read_bytes()

            outdated = {obj for path, objects in runtime_inputs.items() if not current(path) for obj in objects}
            if not outdated and all(current(name) for name in game_build):
                return
            for obj in outdated:
                (self.work / "build" / "obj" / "runtime" / f"{obj}.o").unlink(missing_ok=True)
            (self.done_dir / "source").unlink()
        progress("source", 0, 1, "Copying the port's sources")
        if self.src.exists():
            shutil.rmtree(self.src)
        shutil.copytree(self.source, self.src, ignore=shutil.ignore_patterns(".git"))
        with tarfile.open(self.upstream_tar) as t:
            t.extractall(self.src / "upstream", filter="data")
        za = self.src / "upstream/switch2-recomp-0.2.0/recomp/games" / GAME.id
        shutil.copytree(self.src / "ps5/recomp-games" / GAME.id, za)
        shutil.copy2(self.src / "ps5/game.json", za / "game.json")
        subprocess.run([sys.executable, "-I", str(self.src / "ps5/recomp-games/patch_upstream.py"),
                        str(self.src / "upstream/switch2-recomp-0.2.0/recomp")], check=True)
        opus = self.src / "upstream/opus-1.6.1"
        shutil.copytree(self.toolchain / "opus/include", opus / "include")
        shutil.copy2(self.toolchain / "opus/COPYING", opus / "COPYING")
        progress("source", 1, 1, "Sources ready")
        # lift (sdk sites) and generate write into src: a fresh copy needs them again (lifted modules are kept)
        for step in ("lift", "generate", "build"):
            (self.done_dir / step).unlink(missing_ok=True)
        self.mark("source")

    @property
    def upstream_recomp(self):
        return self.src / "upstream/switch2-recomp-0.2.0/recomp"

    # --- lift ---------------------------------------------------------------------------------
    def lift_module(self, name, base, index, shards, lifter, sites=None):
        out = self.work / "lift" / name
        # the marker records the sites the module was translated with: other sites translate it again
        # (main only: its port sites change between versions; sdk's are regenerated the same each build)
        stamp = "ok " + hashlib.sha256(Path(sites).read_bytes()).hexdigest() + "\n" if name == "main" and sites else "ok\n"
        if lifter == "upstream":   # Z-A: the game profile's extra entries translate the module again when they change
            # ... and so do changes to the lifter patch or the game's lifter config
            extra = b"".join(p.read_bytes() for p in (PROFILE, PS5 / "recomp-games/patch_upstream.py",
                                                        PS5 / "recomp-games" / GAME.id / "config.py")
                             if p.exists())
            stamp = stamp.rstrip("\n") + " " + hashlib.sha256(extra).hexdigest() + "\n"
        marker = out / ".lifted"
        if marker.exists() and (marker.read_text() == stamp or (stamp == "ok\n" and marker.read_text().startswith("ok"))):
            return
        if out.exists():
            shutil.rmtree(out)
        out.mkdir(parents=True)
        recomp = self.upstream_recomp if lifter == "upstream" else self.release_recomp
        args = ["lift", str(self.exefs / name), str(out), "--name", name, "--base", hex(base), "--index", str(index),
                "--game", GAME.id if lifter == "upstream" else "generic", "--shards", str(shards), "--jobs", str(self.jobs)]
        if sites:
            args += ["--sites", str(sites)]
        self.runner.run(self.python() + [str(HERE / "pipeline.py"), "--lift-one", str(recomp), json.dumps(args)],
                        f"Translating {name}", cwd=recomp, env=self.env)
        marker.write_text(stamp)

    def lift(self):
        if self.is_done("lift"):
            return
        sites_dir = self.src / "sdk-bringup"
        graphics_sites = sites_dir / "graphics.sites"
        for i, (name, base, index, shards, lifter) in enumerate(LIFTS):
            progress("lift", i, len(LIFTS), f"Translating the game code: {name} ({i + 1} of {len(LIFTS)})")
            sites = None
            if name == "main":
                # the port's own hook sites in main (main-port.sites); none until Z-A needs some
                port_sites = HERE / "main-port.sites"
                text = port_sites.read_text() if port_sites.is_file() else ""
                if any(line.split("#")[0].strip() for line in text.splitlines()):
                    sites = self.work / "lift" / "main.sites"
                    sites.parent.mkdir(parents=True, exist_ok=True)
                    if not sites.exists() or sites.read_text() != text:
                        sites.write_text(text)
            elif name == "sdk":
                py = self.python()
                self.runner.run(py + [sites_dir / "worker-site.py", self.exefs / "sdk", self.release_recomp, graphics_sites,
                                      self.src / "gfx-bridge/sdk-worker.inc"], "sdk worker sites", env=self.env)
                self.runner.run(py + [sites_dir / "graphics-sites.py", self.exefs / "sdk", self.release_recomp,
                                      graphics_sites, self.src / "gfx-bridge/sdk-graphics.inc"],
                                "sdk graphics sites", env=self.env)
                sites = graphics_sites
            self.lift_module(name, base, index, shards, lifter, sites)
        progress("lift", len(LIFTS), len(LIFTS), "Game code translated")
        self.mark("lift")

    # --- generate -----------------------------------------------------------------------------
    def generate(self):
        if self.is_done("generate"):
            return
        for d in ("gfx-bridge/generated", "cpu-probe/generated", "loader-probe/generated"):
            (self.src / d).mkdir(parents=True, exist_ok=True)
        progress("generate", 0, 3, "Indexing the game data (romfs)")
        self.runner.run(self.python() + [self.src / "gfx-bridge/build-romfs-index.py", self.romfs,
                                         self.src / "gfx-bridge/generated/romfs-layout.inc"], "romfs index", env=self.env)
        progress("generate", 1, 3, "Translating the system loader (rtld)")
        self.runner.run(self.python() + [self.src / "cpu-probe/generate.py", self.exefs, self.upstream_recomp],
                        "rtld", env=self.env)
        progress("generate", 2, 3, "Preparing the module images")
        self.runner.run(self.python() + [self.src / "loader-probe/prepare.py", self.exefs, self.upstream_recomp],
                        "module images", env=self.env)
        progress("generate", 3, 3, "Modules ready")
        self.mark("generate")

    # --- shaders ------------------------------------------------------------------------------
    def shaders(self):
        if self.is_done("shaders"):
            return
        if self.no_shaders:
            # Bring-up: an empty pack (header only). Every shader the game uses is then reported missing and saved
            # under the data folder's debug/missing/, which is fine until Z-A's shader extraction exists.
            pack = self.work / "shaders"
            pack.mkdir(parents=True, exist_ok=True)
            columns = ["hash", "group", "stage", "stages_using", "status", "ms", "spv_bytes", "resources",
                       "translator_messages", "error", "draw_time_queries", "glslc_reflection", "spv_offset", "spv_zbytes"]
            (pack / "results.tsv").write_text("\t".join(columns) + "\n", encoding="utf-8", newline="\n")
            (pack / "shaders.spvpack").write_bytes(b"")
            self.mark("shaders")
            return
        if self.shader_pack:
            pack = self.work / "shaders"
            pack.mkdir(parents=True, exist_ok=True)
            for name in ("shaders.spvpack", "results.tsv"):
                (pack / name).unlink(missing_ok=True)
                try:
                    os.link(self.shader_pack / name, pack / name)
                except OSError:
                    shutil.copy2(self.shader_pack / name, pack / name)
            self.mark("shaders")
            return
        progress("shaders", 0, 1, "Getting the translated shaders")
        port = self.port_files()
        pack = self.work / "shaders"
        pack.mkdir(parents=True, exist_ok=True)
        for name in ("shaders.spvpack", "results.tsv"):
            (pack / name).unlink(missing_ok=True)
            try:
                os.link(port / "shaders" / name, pack / name)
            except OSError:
                shutil.copy2(port / "shaders" / name, pack / name)
        progress("shaders", 1, 1, "Shaders ready")
        self.mark("shaders")

    def port_files(self):
        """The release's port/ folder (shaders/ and graphics-v1.cache), unpacked once into the cache."""
        dest = self.cache / ("port-" + DOWNLOADS["shaders"][1][:12])
        if not (dest / ".complete").exists():
            shutil.rmtree(dest, ignore_errors=True)
            with zipfile.ZipFile(self.fetch("shaders")) as z:
                for name in ("shaders/shaders.spvpack", "shaders/results.tsv", "graphics-v1.cache"):
                    self.runner.check()
                    path = dest / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    with z.open(f"{TITLE_ID}/port/{name}") as source, open(path, "wb") as out:
                        shutil.copyfileobj(source, out, 1 << 20)
            (dest / ".complete").write_text("ok\n")
        return dest

    # --- build --------------------------------------------------------------------------------
    def build(self):
        if self.full_title and not self.is_done("build"):
            self.winbuild([], "Building eboot.bin", "build")
            self.mark("build")
        if "store" in self.formats and not self.is_done("package"):
            self.winbuild(["--only", "package"], "Building the game module", "store")
            self.mark("package")

    def winbuild(self, extra, what, step):
        t = self.toolchain
        config = {
            "zig": str(self.zig), "recomp_include": str(self.release_recomp / "include"), "sdk": str(t / "sdk"),
            "radv_archive": str(t / "radv/libvulkan_radeon.ps5.a"), "radv_include": str(t / "radv/include"),
            "vk_native": str(t / "vk/native"), "vk_unwind_script": str(t / "vk/ps5-pie-unwind.ld"),
            "vk_libc_prx": str(t / "vk/libc.prx"), "vk_stubs": str(t / "vk/stubs"),
            "radv_local_map": str(t / "radv-platform-local.map"), "link_recipe": str(t / "link-recipe.json"),
            "builtins": str(t / "libclang_rt.builtins-x86_64.a"), "opus_lib": str(t / "opus/libopus.a"),
            "native_tool": str(t / "ps5-native-tool.exe"),
            "lift": {n: str(self.work / "lift" / n) for n, *_ in LIFTS}, "modules": GAME.module_names(),
            "modules_dir": str(self.src / "loader-probe/generated"), "shader_cache": str(self.work / "shaders"),
            "icon": str(self.icon_path()), "work": str(self.work / "build"), "out": str(self.out),
        }
        cfg = self.work / "winbuild.json"
        cfg.write_text(json.dumps(config, indent=1), encoding="utf-8")
        counts = re.compile(r"^\S+ (.+?): (\d+)/(\d+)$")

        def line(text):
            # winbuild logs "<time> game main: 40/230" while compiling, then "<time> linking"
            m = counts.match(text)
            if m:
                label, done, total = m.group(1), int(m.group(2)), int(m.group(3))
                progress("build", done, total, f"Compiling {label}: {done} of {total}")
            elif text.endswith(" linking"):
                progress("build", 0, 1, "Linking eboot.bin")
            elif text.endswith(" linking game module"):
                progress(step, 0, 1, "Linking the game module")
        self.runner.run(self.python() + [self.src / "ps5/build/winbuild.py", "--config", cfg, "--jobs", self.jobs]
                        + extra, what, env=self.env, on_line=line)

    def icon_path(self):
        if self.icon and self.icon.is_file():
            return self.icon
        return HERE / "default-icon0.png"

    # --- title and exports --------------------------------------------------------------------
    def title(self):
        folder = self.out / TITLE_ID          # winbuild.py wrote eboot.bin, sce_sys, modules and shaders here
        if not (folder / "eboot.bin").is_file():
            (self.done_dir / "build").unlink(missing_ok=True)
            raise Fail(f"{folder} has no eboot.bin; run the build again.")
        icon = self.icon_path()
        dest_icon = folder / "sce_sys/icon0.png"
        if not dest_icon.is_file() or sha256(icon) != sha256(dest_icon):
            dest_icon.parent.mkdir(parents=True, exist_ok=True)
            tmp = dest_icon.with_name(f".icon0-{uuid.uuid4().hex}.tmp")
            try:
                shutil.copyfile(icon, tmp)
                os.replace(tmp, dest_icon)
            finally:
                tmp.unlink(missing_ok=True)
        if not self.no_shaders and not self.shader_pack:
            (folder / "port").mkdir(exist_ok=True)
            shutil.copy2(self.port_files() / "graphics-v1.cache", folder / "port/graphics-v1.cache")
        shutil.copy2(self.src / "ps5/title/splash/splash.qoi", folder / "splash.qoi")
        if self.is_done("title") and (folder / "romfs").is_dir():
            return folder
        shutil.rmtree(folder / "romfs", ignore_errors=True)
        files = sorted(p for p in self.romfs.rglob("*") if p.is_file())
        total = sum(p.stat().st_size for p in files)
        done = 0
        for p in files:
            self.runner.check()
            dest = folder / "romfs" / p.relative_to(self.romfs)
            dest.parent.mkdir(parents=True, exist_ok=True)
            try:
                os.link(p, dest)            # same NTFS volume as the dump: no second copy of the game data
            except OSError:
                shutil.copyfile(p, dest)
            done += p.stat().st_size
            progress("title", done >> 20, max(total >> 20, 1), f"Copying the game data: {done >> 20} of {total >> 20} MiB")
        self.mark("title")
        return folder

    def store_package(self):
        """<out>/PokopiaGamePackage from winbuild (pokopia-game.json + <package-id>/ with the module, modules
        and shaders), plus the game's romfs. Hard links where the dump is on the same NTFS volume."""
        root = self.out / "PokopiaGamePackage"
        packages = [p for p in root.glob("*") if (p / "za-game.elf").is_file()] if root.is_dir() else []
        if len(packages) != 1 or not (root / "pokopia-game.json").is_file():
            (self.done_dir / "package").unlink(missing_ok=True)
            raise Fail(f"{root} is incomplete; run the build again.")
        package = packages[0]
        romfs = package / "romfs"
        if (romfs / GAME.romfs_marker).is_file() and self.is_done("store"):
            return root
        shutil.rmtree(romfs, ignore_errors=True)
        files = sorted(p for p in self.romfs.rglob("*") if p.is_file())
        total = sum(p.stat().st_size for p in files)
        done = 0
        for p in files:
            self.runner.check()
            dest = romfs / p.relative_to(self.romfs)
            dest.parent.mkdir(parents=True, exist_ok=True)
            try:
                os.link(p, dest)
            except OSError:
                shutil.copyfile(p, dest)
            done += p.stat().st_size
            progress("store", done >> 20, max(total >> 20, 1), f"Adding the game data: {done >> 20} of {total >> 20} MiB")
        self.mark("store")
        return root

    def export_exfat(self, folder):
        sys.path.insert(0, str(HERE))
        from mkpfs_exfat import write_exfat_image
        from mkpfs_exfat.pbar import Progress
        image = self.out / f"{TITLE_ID}.exfat"
        tmp = image.with_suffix(".exfat.part")
        for p in (image, tmp):
            p.unlink(missing_ok=True)

        def step(phase, done, total):
            self.runner.check()
            progress("exfat", done >> 20, max(total >> 20, 1),
                     f"Writing the exFAT image: {done >> 20} of {total >> 20} MiB")
        write_exfat_image(folder, tmp, progress=Progress(step))
        os.replace(tmp, image)
        return image

    def export_ffpkg(self, folder):
        tool_dir = self.cache / "UFS2Tool-4.1"
        if not (tool_dir / ".complete").exists():
            archive = self.fetch("ufs2tool")
            if tool_dir.exists():
                shutil.rmtree(tool_dir)
            with zipfile.ZipFile(archive) as z:
                z.extractall(tool_dir)
            (tool_dir / ".complete").write_text("ok\n")
        exe = next(tool_dir.rglob("UFS2Tool.exe"), None)
        if not exe:
            raise Fail(f"UFS2Tool.exe is missing from {tool_dir}; delete that folder and run again.")
        image = self.out / f"{TITLE_ID}.ffpkg"
        if image.exists():
            image.unlink()
        progress("ffpkg", 0, 2, "Writing the UFS2 image (.ffpkg)")
        self.runner.run([exe, "newfs", "-D", folder, image], "UFS2Tool newfs", on_line=lambda l: say("log", l))
        progress("ffpkg", 1, 2, "Checking the UFS2 image")
        self.runner.run([exe, "fsck_ufs", "-n", image], "UFS2Tool fsck_ufs", on_line=lambda l: say("log", l))
        progress("ffpkg", 2, 2, "UFS2 image ready")
        return image

    def export_ftp(self, folder):
        required = ("eboot.bin", "sce_sys/param.json", "sce_sys/icon0.png", "sce_module/libc.prx",
                    "shaders/shaders.spvpack", "shaders/results.tsv", f"romfs/{GAME.romfs_marker}",
                    *(f"modules/{n}.bin" for n in GAME.module_names()))
        for name in required:
            if not (folder / name).is_file() or not (folder / name).stat().st_size:
                raise Fail(f"Cannot upload the incomplete title: {folder / name} is missing or empty.")
        paths = sorted(folder.rglob("*"))
        total = sum(path.stat().st_size for path in paths if path.is_file())
        stage = f".{TITLE_ID}.upload-{uuid.uuid4().hex}"
        lock = f".{TITLE_ID}.publish-lock"
        created_dirs, attempted_files = [], []
        locked = False
        sent = reported = 0
        size_supported = True

        def uploaded(block):
            nonlocal sent, reported
            self.runner.check()
            sent += len(block)
            if sent - reported >= 8 << 20:
                progress("ftp", sent >> 20, max(1, total >> 20), f"Uploading to PS5: {sent >> 20} of {total >> 20} MiB")
                reported = sent

        try:
            with ftp_session(self.ftp_endpoint) as ftp:
                ftp_destination(ftp, create_root=True)
                self.runner.check()
                ftp.mkd(stage)
                created_dirs.append(stage)
                progress("ftp", 0, max(1, total >> 20), "Uploading the title to the PS5")
                for path in paths:
                    self.runner.check()
                    name = stage + "/" + path.relative_to(folder).as_posix()
                    if path.is_dir():
                        ftp.mkd(name)
                        created_dirs.append(name)
                        continue
                    attempted_files.append(name)
                    with path.open("rb") as stream:
                        expected = path.stat().st_size
                        start = sent
                        ftp.storbinary("STOR " + name, stream, 1 << 20, uploaded)
                    if sent - start != expected:
                        raise Fail(f"The local file changed during FTP upload: {path}.")
                    if size_supported:
                        # STOR selected TYPE I. A permission or missing-file
                        # error is a failed verification, not missing SIZE support.
                        try:
                            actual = ftp.size(name)
                        except ftplib.error_perm as exc:
                            if str(exc)[:3] not in ("500", "502", "504"):
                                raise
                            size_supported = False
                            say("log", "The FTP server does not implement SIZE. Using completed binary transfers.")
                        else:
                            if actual != expected:
                                raise Fail(f"FTP size mismatch for {path.name}: expected {expected} bytes, received {actual}.")
                # Serialize publishers from this app; recheck the final name
                # immediately before the same-parent RNFR/RNTO.
                self.runner.check()
                try:
                    ftp.mkd(lock)
                except ftplib.error_perm as exc:
                    raise Fail(f"Cannot acquire FTP publishing lock {FTP_ROOT}/{lock}: {exc}") from exc
                locked = True
                ftp_destination(ftp)
                self.runner.check()
                ftp.rename(stage, TITLE_ID)
                created_dirs.clear()
                attempted_files.clear()
        finally:
            if created_dirs or locked:
                try:
                    # A cancelled STOR can leave its control stream mid-reply.
                    # Reconnect and touch only paths this attempt created.
                    with ftp_session(self.ftp_endpoint) as clean:
                        clean.cwd(FTP_ROOT)
                        if locked:
                            clean.rmd(lock)
                        for name in reversed(attempted_files):
                            try:
                                clean.delete(name)
                            except ftplib.error_perm as exc:
                                if not str(exc).startswith("550"):
                                    raise
                        for name in reversed(created_dirs):
                            clean.rmd(name)
                except Fail as exc:
                    say("log", f"FTP cleanup needs attention in {FTP_ROOT} ({stage if created_dirs else lock}): {exc}")
        progress("ftp", max(1, total >> 20), max(1, total >> 20), "Title uploaded to the PS5")
        host, port = self.ftp_endpoint
        authority = f"[{host}]" if ":" in host else host
        return f"ftp://{authority}:{port}{FTP_ROOT}/{TITLE_ID}"

    # --- all ----------------------------------------------------------------------------------
    def run(self):
        self.work.mkdir(parents=True, exist_ok=True)
        cancel = self.work / "cancel"
        if cancel.exists():
            cancel.unlink()
        self.runner = Runner(cancel)
        if self.ftp_endpoint:
            say("log", "Checking the PS5 FTP connection and destination")
            with ftp_session(self.ftp_endpoint) as ftp:
                ftp_destination(ftp)
        stamp_path = self.work / "state.json"
        if self.nup:
            self.extract_nup()
            if stamp_path.exists() and json.loads(stamp_path.read_text(encoding="utf-8")).get("dump") != str(self.nup):
                (self.done_dir / "verify").unlink(missing_ok=True)  # another .nup: check its files again
        if not self.is_done("verify"):
            self.verify()
            self.mark("verify")
        self.tools()
        stamp = {"format": FORMAT, "main_build_id": MAIN_BUILD_ID, "dump": str(self.nup or self.dump)}
        old = json.loads(stamp_path.read_text(encoding="utf-8")) if stamp_path.exists() else None
        if old != stamp:
            for d in ("src", "lift", "shaders", "build", "title"):
                shutil.rmtree(self.work / d, ignore_errors=True)
            for marker in list(self.done_dir.glob("*")) if self.done_dir.exists() else []:
                if marker.name != "verify":
                    marker.unlink()
            stamp_path.write_text(json.dumps(stamp, indent=1), encoding="utf-8")
        if free_gib(self.work) < 25 and not self.is_done("build"):
            say("log", f"Only {free_gib(self.work):.0f} GiB free for the temporary files; the build needs about 25 GiB "
                       "while it runs (the finished title is about 6.5 GiB).")
        t0 = time.time()
        self.make_source()
        self.lift()
        self.generate()
        self.shaders()
        self.build()
        outputs = []
        if "store" in self.formats:
            outputs.append(self.store_package())
        if not self.full_title:
            self.finish(t0, outputs)
            return
        folder = self.title()
        if "exfat" in self.formats:
            outputs.append(self.export_exfat(folder))
        if "ffpkg" in self.formats:
            outputs.append(self.export_ffpkg(folder))
        if self.ftp_endpoint:
            try:
                outputs.append(self.export_ftp(folder))
            except Fail as exc:
                raise Fail(f"{exc} The completed local title is available at {folder} for retry.") from exc
            except Cancelled:
                say("log", f"The completed local title is available at {folder} for retry.")
                raise
        if "folder" in self.formats:
            outputs.insert(0, folder)
        else:
            shutil.rmtree(folder, ignore_errors=True)
            for step in ("build", "title"):
                (self.done_dir / step).unlink(missing_ok=True)
        self.finish(t0, outputs)

    def finish(self, t0, outputs):
        if not self.keep:
            for d in ("lift", "build", "zig-cache"):
                shutil.rmtree(self.work / d, ignore_errors=True)
            for step in ("lift", "build", "package"):
                (self.done_dir / step).unlink(missing_ok=True)
        say("log", f"Finished in {(time.time() - t0) / 60:.0f} minutes")
        for path in outputs:
            say("done", path)


def wanted_recomp_file(name):
    """The parts of the Pokopia PC 0.1.1 zip the PS5 build uses. Zig needs only its executable and clang's own
    headers (lib/include): the PS5 build compiles against the PS5 SDK, never Zig's libc or libc++ trees."""
    rel = name.split("/", 1)[1] if "/" in name else ""
    if rel in ("LICENSE.txt", "README.txt") or rel.startswith("licenses/"):
        return True
    if rel.startswith("tools/build/zig/"):
        return rel in ("tools/build/zig/zig.exe", "tools/build/zig/LICENSE") or rel.startswith("tools/build/zig/lib/include/")
    return rel.startswith(("tools/build/recomp/", "tools/python/"))


def lift_one(recomp, args):
    """Child process: one lifter run with the given lifter (keeps its process pool out of the main process)."""
    sys.path.insert(0, recomp)
    os.chdir(recomp)
    from nxrecomp.__main__ import main as nx_main
    return nx_main(json.loads(args)) or 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump")
    ap.add_argument("--out")
    ap.add_argument("--formats", default="folder")
    ap.add_argument("--ps5-ip", help="PS5 FTP IP address or hostname, optionally with a port (default 2121)")
    ap.add_argument("--icon")
    ap.add_argument("--work", help="temporary files (default <out>/work), best on an NTFS drive")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    ap.add_argument("--keep", action="store_true", help="keep the intermediate files (lifted code, SPIR-V, objects)")
    ap.add_argument("--cache", help=argparse.SUPPRESS)
    ap.add_argument("--toolchain", help=argparse.SUPPRESS)
    ap.add_argument("--source", help=argparse.SUPPRESS)
    ap.add_argument("--shader-pack", help=argparse.SUPPRESS)   # reuse a packed shaders folder (testing)
    ap.add_argument("--no-shaders", action="store_true", help="bring-up: an empty shader pack (no extraction)")
    ap.add_argument("--recomp", help="an unpacked Pokopia PC 0.1.1 folder to use instead of downloading it")
    ap.add_argument("--lift-one", nargs=2, help=argparse.SUPPRESS)
    a = ap.parse_args()
    if a.lift_one:
        return lift_one(*a.lift_one)
    if not a.dump or not a.out:
        ap.error("--dump and --out are required")
    try:
        Builder(a).run()
        return 0
    except Cancelled:
        say("cancelled", "Stopped. Start again to continue where it stopped.")
        return 2
    except Fail as e:
        say("error", str(e))
        return 1
    except Exception as e:  # an unexpected failure: say what it was
        import traceback
        say("error", f"{type(e).__name__}: {e}\n{traceback.format_exc()}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
