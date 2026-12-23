# SPDX-License-Identifier: GPL-3.0-or-later
"""Prepares the units of recompiled game code for the compiler: a copy of each that begins with game_unit.h and has its scratch
registers in local variables (game_scratch.py). Checks what game_unit.h relies on and finds the memory fences that x86 needs an
instruction for."""
import bisect
import concurrent.futures
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

import game_scratch
from game_scratch import Unsupported

DMB_LOAD, DMB_STORE = 0xD50339BF, 0xD5033ABF
FUNCTION = re.compile(r"^(?:__attribute__\(\(noinline\)\) )?void ([fu])_([0-9a-f]+)\(Ctx \*__restrict c.*\{$", re.M)

def foreign_flags(body):
    """Does a path from the function's start or from a call reach a use of the flags without setting them? Jumps of a switch
    do not count: its cases list every address the table could reach, most of them in the middle of something else."""
    if "cond(c" not in body and "get_nzcv(c" not in body and not re.search(r"c->[NZCV]\b", body):
        return False
    events, labels = [], {}
    rows = body.split("\n") + [""]
    for number, line in enumerate(rows):
        label = re.match(r"(L_[0-9a-f]+):", line)
        if label:
            labels[label[1]] = len(events)
            events.append(("label", None))
        if " switch (" in line or line.startswith("  switch ("):
            events.append(("end", None))
            continue
        conditional = re.match(r"(L_[0-9a-f]+:)?\s*if ", line)
        paired = " else " in line
        for m in re.finditer(r"\b(?:(adds32|adds64|logic32|logic64|set_nzcv|fcmp)\(c,|(cond|get_nzcv)\(c\b|goto (L_[0-9a-f]+)|(return)\b"
                             r"|([fu]_[0-9a-f]+|call_indirect|host_import|nx_catch_call)\()|c->([NZCV])\b", line):
            if m[1]:
                if not conditional or paired:
                    events.append(("set", None))
            elif m[2] or m[6]:
                events.append(("use", None))
            elif m[3]:
                events.append(("jump", m[3]))
                if not conditional:
                    events.append(("end", None))
            elif m[4]:
                if not conditional:
                    events.append(("end", None))
            elif m[5]:
                # The block behind a call that does not return (abort, a throw) begins with a label.
                events.append(("call" if not re.match(r"L_[0-9a-f]+:", rows[number + 1]) else "end", None))
    # Positions reached with flags that are not the function's own: from its start and from behind every call.
    seen, work = set(), [0] + [i + 1 for i, (kind, _) in enumerate(events) if kind == "call"]
    while work:
        at = work.pop()
        while at < len(events) and at not in seen:
            seen.add(at)
            kind, target = events[at]
            if kind == "use":
                return True
            if kind in ("set", "end"):
                break
            if kind == "jump" and target in labels:
                work.append(labels[target])
            at += 1
    return False


def scan(path):
    """(functions that use foreign flags, [(address, [(line, follows a store-exclusive loop)])] of those with fences, addresses,
    {function: game_scratch.analyse()})"""
    text = path.read_text(encoding="utf-8")
    flags, fences, starts = [], [], []
    heads = list(FUNCTION.finditer(text))
    line, at = 1, 0
    for i, head in enumerate(heads):
        end = heads[i + 1].start() if i + 1 < len(heads) else len(text)
        body = text[head.end() + 1:end]
        if not body.startswith("  c->fn = "):
            raise Unsupported(f"{path.name}: {head[1]}_{head[2]} does not begin with c->fn")
        if head[1] == "f":
            starts.append(int(head[2], 16))
        if foreign_flags(body[:body.rfind("\n}")]):
            flags.append(head[2])
        if "__atomic_thread_fence" in body:
            line += text.count("\n", at, head.end() + 1)
            at = head.end() + 1
            rows, found = body.split("\n"), []
            for k, row in enumerate(rows):
                if "__atomic_thread_fence" in row:
                    retry = re.fullmatch(r"  if \(\(uint32_t\)c->x\[(\d+)\] != 0\) goto L_[0-9a-f]+;", rows[k - 1])
                    locked = bool(retry and re.match(r"(L_[0-9a-f]+:)?\s*c->x\[" + retry[1] + r"\] = \(uint32_t\)\(stx\d+\(", rows[k - 2])
                                  and row.startswith("  "))
                    found.append((line + k, locked))
            fences.append((int(head[2], 16), found))
    scratch = {}
    for name, start, end, callee in game_scratch.functions(text):
        scratch[name] = (0, {callee: game_scratch.ALL}, {}) if callee else game_scratch.analyse(text[start:end].split("\n"))
    return flags, fences, starts, scratch


def needed_fences(units, image, base):
    """{unit: lines of the fences that need an instruction}, from the DMB instructions of the module's image. A function whose
    fences do not match its instructions one to one keeps them all."""
    words = struct.unpack(f"<{len(image) // 4}I", image[:len(image) // 4 * 4])
    dmb = [i for i, w in enumerate(words) if w & 0xFFFFF0FF == 0xD50330BF]
    starts = sorted(s for _, _, unit_starts, _ in units.values() for s in unit_starts)
    result = {}
    for name, (_, fences, _, _) in units.items():
        lines = result[name] = []
        for address, found in fences:
            following = bisect.bisect_right(starts, address)
            end = starts[following] if following < len(starts) else base + len(image)
            own = dmb[bisect.bisect_left(dmb, (address - base) // 4):bisect.bisect_left(dmb, (end - base) // 4)]
            # CBNZ (32 bits) before the fence: the retry of a store-exclusive
            fits = len(own) == len(found) and all(not locked or words[i - 1] >> 24 == 0x35 for i, (_, locked) in zip(own, found))
            for k, (line, locked) in enumerate(found):
                if not fits or not (locked or words[own[k]] in (DMB_LOAD, DMB_STORE)):
                    lines.append(line)
    return result


def resolve(sources, units):
    """game_scratch.resolve() for all functions of the module"""
    home = {name: stem for stem, (_, _, _, scratch) in units.items() for name in scratch}
    texts = {}

    def body_of(name):
        stem = home[name]
        if stem not in texts:
            text = sources[stem].read_text(encoding="utf-8")
            texts[stem] = {f: text[start:end].split("\n") for f, start, end, _ in game_scratch.functions(text) if end}
        return texts[stem].get(name)

    return game_scratch.resolve({name: found for _, _, _, scratch in units.values() for name, found in scratch.items()}, body_of)


def write_unit(source, dest, full, receives, keep):
    """The copy of a unit that is compiled. #line: fences are found by their line."""
    text = source.read_text(encoding="utf-8")
    parts, at = [], 0
    for name, start, end, _ in game_scratch.functions(text):
        if end:
            parts += text[at:start], game_scratch.rewrite(text[start:end], receives, keep.get(name, 0))
            at = end
    text = ('#include "nxrecomp/game_unit.h"\n'
            f"static constexpr int nxu_full_fences[] = {{{', '.join(map(str, full or [0]))}}};\n"
            # A call may use the Ctx it is given but keeps no pointer to it, so the caller's registers stay private to it.
            "#pragma clang attribute push(__attribute__((noescape)), apply_to = variable(is_parameter))\n"
            f'#line 1 "{source.as_posix()}"\n' + "".join(parts) + text[at:] + "\n#pragma clang attribute pop\n").encode()
    if not dest.is_file() or dest.read_bytes() != text:
        dest.write_bytes(text)


def wrap(name, sources, image, base, folder):
    """Writes the units of a module that are compiled. sources: {file stem: the recompiler's unit}."""
    folder.mkdir(parents=True, exist_ok=True)
    done = folder / "done.json"
    tools = hashlib.sha256(b"".join(Path(module.__file__).read_bytes() for module in (sys.modules[__name__], game_scratch)))
    stamp = [tools.hexdigest(), hashlib.sha256(image).hexdigest()] + [[str(p), p.stat().st_mtime_ns, p.stat().st_size] for p in sources.values()]
    if done.is_file() and json.loads(done.read_text()) == stamp and all((folder / p.name).is_file() for p in sources.values()):
        return
    with concurrent.futures.ProcessPoolExecutor(12) as pool:
        units = dict(zip(sources, pool.map(scan, sources.values())))
        foreign = [f for flags, _, _, _ in units.values() for f in flags]
        if foreign:
            raise Unsupported(f"{name}: flags cross a call in {', '.join(foreign[:8])}; game_unit.h cannot keep them local")
        full = needed_fences(units, image, base)
        receives, keep = resolve(sources, units)
        total = sum(len(found) for _, fences, _, _ in units.values() for _, found in fences)
        print(f"{name}: {total} fences, {sum(map(len, full.values()))} need an instruction; "
              f"{len(keep)} of {sum(len(u[3]) for u in units.values())} functions keep scratch registers in the Ctx", flush=True)
        count = len(sources)
        list(pool.map(write_unit, sources.values(), [folder / p.name for p in sources.values()], [full[stem] for stem in sources],
                      [receives] * count, [{f: keep[f] for f in units[stem][3] if f in keep} for stem in sources]))
    (folder / "scratch.json").write_text(json.dumps([receives, keep]))    # for tests of the prepared code
    done.write_text(json.dumps(stamp))


if __name__ == "__main__":
    # <module> <its image> <its address, hexadecimal> <folder for the copies>; the units' paths on stdin, one per line
    module, image_path, address, target = sys.argv[1:]
    paths = [Path(row) for row in sys.stdin.read().splitlines() if row]
    try:
        wrap(module, {p.stem: p for p in paths}, Path(image_path).read_bytes(), int(address, 16), Path(target))
    except Unsupported as problem:
        sys.exit(str(problem))
