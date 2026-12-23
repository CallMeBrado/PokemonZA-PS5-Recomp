#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Z-A: collect every shader program of the player's own dump, as if the console had saved them all as missing
(za-shader-corpus.py turns the result into the translation harness's corpus).

The console's captures (za-shader-corpus.py) only hold shaders of places somebody has visited. The game keeps its
shaders as BNSH files: whole files in romfs/arc packs, embedded in effect (VFXB) and UI layout (SARC) files, and in the
main module (--main: its uncompressed image, modules/main.bin of a built title). Each program is a pair of pointers, NVN1
control then code. The code's size is found as the runtime finds it
(gfx-bridge/nvn_front.c), so the SHA-1 keys match the console's lookups.

Packs are Oodle compressed. Pass the path of an oo2core_*.dll you have (many PC games install one); it is not
distributed with this project.

Usage: za-shader-dump.py --romfs <romfs dir> --oodle <oo2core_9_win64.dll> --out <capture dir>
                         [--main <main.bin>] [--skip <results.tsv of a pack>] [--jobs N]
"""
import argparse
import ctypes
import hashlib
import multiprocessing
import runpy
import struct
from pathlib import Path

corpus = runpy.run_path(str(Path(__file__).with_name('za-shader-corpus.py')))
CONTROL = struct.pack('<I', 0x98761234)
GRAPHICS, COMPUTE = struct.pack('<I', 0x12345678), struct.pack('<I', 0x12345679)
BRANCH_TO_SELF = (0xe2400fffff87000f, 0xe2400fffff07000f)
CONTROL_BYTES = 0x880
# Shader header stage (bits 10..13 at +0x30), as nvn_front.c names them.
SPH_STAGES = {0: 'vertex', 1: 'vertex', 2: 'tess_control', 3: 'tess_evaluation', 4: 'geometry', 5: 'fragment'}


def read(fmt, data, at):
    return struct.unpack_from(fmt, data, at)[0]


def table(data, at):
    """Offsets of a flatbuffer table's fields (0 = absent)."""
    vtable = at - read('<i', data, at)
    fields = (read('<H', data, vtable) - 4) // 2
    offsets = [read('<H', data, vtable + 4 + 2 * k) for k in range(fields)]
    return [at + o if o else 0 for o in offsets]


def vector(data, at):
    start = at + read('<I', data, at)
    return read('<I', data, start), start + 4


def packs(path):
    """(offset, size) of every pack in data.trpfs."""
    with open(path, 'rb') as f:
        if f.read(8) != b'ONEPACK\0':
            raise SystemExit(f'{path}: not a trpfs archive')
        end = struct.unpack('<Q', f.read(8))[0]
        f.seek(end)
        index = f.read()
    count, at = vector(index, table(index, read('<I', index, 0))[1])
    starts = sorted(struct.unpack_from(f'<{count}Q', index, at))
    return [(a, b - a) for a, b in zip(starts, starts[1:] + [end])]


def pack_files(pack):
    """(compression, size, stored bytes) of every file in a pack."""
    fields = table(pack, read('<I', pack, 0))
    count, at = vector(pack, fields[1])
    for i in range(count):
        entry = at + 4 * i
        f = table(pack, entry + read('<I', pack, entry)) + [0] * 5
        stored, start = vector(pack, f[4])
        # The schema's default compression is Oodle; 255 means stored.
        yield pack[f[1]] if f[1] else 3, read('<Q', pack, f[3]), pack[start:start + stored]


def shader_files(data):
    """(bytes, end of the code section) of every BNSH in data; its pointers count from its own start."""
    at = data.find(b'BNSH\0\0\0\0')
    while at >= 0:
        size = read('<I', data, at + 0x1c) if at + 0x80 <= len(data) else 0
        if 0x80 <= size <= len(data) - at and data[at + 0x60:at + 0x64] == b'grsc':
            yield data[at:at + size], min(size, 0x60 + read('<I', data, at + 0x68))
        at = data.find(b'BNSH\0\0\0\0', at + 8)


def program_pairs(data):
    """Every (control offset, code offset) pointer pair."""
    controls, at = set(), data.find(CONTROL)
    while at >= 0:
        controls.add(at)
        at = data.find(CONTROL, at + 4)
    words = struct.unpack_from(f'<{len(data) // 8}Q', data)
    pairs = {(a, b) for a, b in zip(words, words[1:])
             if a in controls and b + 0x100 <= len(data) and data[b:b + 4] in (GRAPHICS, COMPUTE)}
    return sorted(pairs)


def program_size(data, code, limit):
    """(bytes, constants offset, constants bytes) as nvn_front.c computes them, or None without a program end."""
    start = 0x100 if data[code:code + 4] == COMPUTE else 0x80
    end = 0
    for at in range(start, min(1 << 20, limit - code) - 7, 8):
        if (at - start) & 31 and read('<Q', data, code + at) in BRANCH_TO_SELF:
            end = at + 8
            break
    if not end:
        return None
    constants = constants_end = (end + 0xff) & ~0xff
    for block in range(constants, constants + 0x2000, 0x100):
        if code + block + 0x100 > limit:
            break
        chunk = data[code + block:code + block + 0x100]
        if chunk[:4] in (GRAPHICS, COMPUTE):
            break
        if any(chunk):
            constants_end = block + 0x100
    if constants_end > constants:
        return constants_end, constants, constants_end - constants
    return (end + 31) & ~31, 0, 0


def programs(data):
    """{key: (code, control, constants offset, constants bytes)} of a file, and how many had no program end."""
    found, endless = {}, 0
    if b'BNSH\0\0\0\0' not in data:
        return found, endless
    for bnsh, limit in shader_files(data):
        for control, code in program_pairs(bnsh):
            size = program_size(bnsh, code, limit)
            if size is None:
                endless += 1
                continue
            block = bnsh[code:code + size[0]]
            found.setdefault(hashlib.sha1(block).hexdigest()[:16],
                             (block, bnsh[control:control + CONTROL_BYTES], size[1], size[2]))
    return found, endless


def stage_of(code):
    return 'compute' if code[:4] == COMPUTE else SPH_STAGES.get((read('<I', code, 0x30) >> 10) & 0xf)


def write_captures(found, out):
    """The programs as one console pull: manifest.tsv, code_<key>.bin and ctrl_<key>.bin."""
    out.mkdir(parents=True, exist_ok=True)
    with open(out / 'manifest.tsv', 'w', newline='\n') as manifest:
        manifest.write('\t'.join(corpus['HEADER']) + '\n')
        for key, (code, control, const_off, const_size) in sorted(found.items()):
            stage = stage_of(code)
            if not stage:
                print(f'{key}: unknown stage, left out')
                continue
            (out / f'code_{key}.bin').write_bytes(code)
            (out / f'ctrl_{key}.bin').write_bytes(control)
            manifest.write('\t'.join([f'za_{key}', stage, '0x0', hex(len(code)), '0x0', hex(len(control)), '0x0',
                                      hex(len(code)), hex(const_off), hex(const_size), key, f'code_{key}.bin',
                                      f'ctrl_{key}.bin']) + '\n')


def worker(archive, oodle):
    global archive_file, decompress
    archive_file = open(archive, 'rb')
    decompress = ctypes.CDLL(str(oodle)).OodleLZ_Decompress
    decompress.restype = ctypes.c_longlong
    decompress.argtypes = [ctypes.c_char_p, ctypes.c_longlong, ctypes.c_void_p, ctypes.c_longlong] + \
        [ctypes.c_int] * 3 + [ctypes.c_void_p, ctypes.c_longlong] + [ctypes.c_void_p] * 3 + \
        [ctypes.c_longlong, ctypes.c_int]


def scan(span):
    archive_file.seek(span[0])
    found, files, failed, endless = {}, 0, 0, 0
    for compression, size, stored in pack_files(archive_file.read(span[1])):
        files += 1
        if compression == 3:
            out = ctypes.create_string_buffer(size + 64)
            if decompress(stored, len(stored), out, size, 1, 0, 0, None, 0, None, None, None, 0, 3) != size:
                failed += 1
                continue
            data = out.raw[:size]
        elif len(stored) == size:
            data = stored
        else:
            failed += 1
            continue
        more, bad = programs(data)
        found.update(more)
        endless += bad
    return found, files, failed, endless


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--romfs', required=True, type=Path)
    ap.add_argument('--oodle', required=True, type=Path)
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--main', type=Path)
    ap.add_argument('--skip', type=Path, help='leave out the shaders this results.tsv already has')
    ap.add_argument('--jobs', type=int, default=8)
    a = ap.parse_args()
    archive = a.romfs / 'arc/data.trpfs'
    spans = sorted(packs(archive), key=lambda span: -span[1])
    found, files, failed, endless = {}, 0, 0, 0
    with multiprocessing.Pool(a.jobs, worker, (archive, a.oodle)) as pool:
        for more, n, bad, no_end in pool.imap_unordered(scan, spans, 8):
            found.update(more)
            files, failed, endless = files + n, failed + bad, endless + no_end
    print(f'{len(spans)} packs, {files} files, {failed} unreadable; {len(found)} shaders, {endless} without an end')
    if a.main:
        more, bad = programs(a.main.read_bytes())
        print(f'{len(more.keys() - found.keys())} more in {a.main.name}, {bad} without an end')
        found.update(more)
    if a.skip:
        with open(a.skip, encoding='utf-8') as f:
            have = {line.split('\t', 1)[0] for line in f}
        found = {key: value for key, value in found.items() if key not in have}
        print(f'{len(found)} of them are not in {a.skip}')
    write_captures(found, a.out)


if __name__ == '__main__':
    main()
