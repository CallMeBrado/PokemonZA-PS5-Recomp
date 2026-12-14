#!/usr/bin/env python3
"""Z-A: turn the shaders the console saved as missing (debug/missing: manifest.tsv, code_<h>.bin, ctrl_<h>.bin with
the compact NVN1 control) into the translation harness's corpus layout (Wonder's manifest.tsv; ctrl = 0x800 bytes
with +0x6f8 program length, +0x708 program start, +0x714 NVN stage). Hashes stay the runtime's (SHA-1 of the whole
code block, first 16 hex digits), so results.tsv rows match the console's lookups.

Compute requires the full fixed NVN1 control. Older captures only contain its
0x120-byte prefix and are ignored unless a later pull supplies the missing fields.

Every manifest*.tsv in each input directory is read (keep one per pull).

Usage: za-shader-corpus.py <missing dir> [<missing dir> ...] --out <corpus dir> [--compute-only]
"""
import argparse, csv, os, shutil, struct
from pathlib import Path

STAGES = {'vertex': 0, 'fragment': 1, 'geometry': 2, 'tess_control': 3, 'tess_evaluation': 4, 'compute': 5}
HEADER = ['id', 'stage', 'code_off', 'code_size', 'ctrl_off', 'ctrl_size', 'program_start', 'program_bytes',
          'const_off', 'const_size', 'code_sha1_16', 'code_file', 'ctrl_file']


def compute_layout(control):
    """Get the declared work-group dimensions and shared memory, or reject the capture."""
    if len(control) < 0x878 or struct.unpack_from('<2I', control) != (0x98761234, 1):
        return None
    if (struct.unpack_from('<I', control, 0x14)[0] != 0x878 or
            struct.unpack_from('<I', control, 0x708)[0] != 0x100 or
            struct.unpack_from('<I', control, 0x714)[0] != STAGES['compute']):
        return None
    # The compiler's local dimensions can be non-powers of two (e.g. 20 x 11).
    # Keep the original code bytes and padded constants for the runtime hash.
    x, y, z, shared = struct.unpack_from('<4I', control, 0x748)
    if not (0 < x * y * z <= 1024 and z <= 64 and shared <= 0xc000):
        return None
    return x, y, z, shared


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('inputs', nargs='+')
    ap.add_argument('--out', required=True)
    ap.add_argument('--compute-only', action='store_true', help='build a compute-only corpus for incremental translation')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    seen, rows, skipped = set(), [], set()
    manifests = [os.path.join(src, n) for src in a.inputs for n in sorted(os.listdir(src))
                 if n.startswith('manifest') and n.endswith('.tsv')]   # manifest.tsv or one per pull
    for path in manifests:
        src = os.path.dirname(path)
        with open(path, newline='') as f:
            entries = list(csv.DictReader(f, delimiter='\t'))
        for r in entries:
            h = r['code_sha1_16']
            compute = r['stage'] == 'compute'
            if h in seen or (a.compute_only and not compute):
                continue
            ctrl = bytearray(0x800)
            if compute:
                control = Path(src, r['ctrl_file'])
                layout = compute_layout(control.read_bytes()) if control.is_file() else None
                if layout is None:
                    skipped.add(h)
                    continue
                struct.pack_into('<4I', ctrl, 0x748, *layout)
            code = Path(src, r['code_file']).read_bytes()
            magic, min_size, start = (0x12345679, 0x100, 0x100) if compute else (0x12345678, 0x80, 0x30)
            if len(code) <= min_size or struct.unpack_from('<I', code)[0] != magic:
                skipped.add(h)
                continue
            seen.add(h)
            const_off, const_size = int(r['const_off'], 0), int(r['const_size'], 0)
            if const_size > 0 and const_off > min_size and const_off + const_size <= len(code):
                struct.pack_into('<I', ctrl, 0x6fc, const_size)
                struct.pack_into('<I', ctrl, 0x700, const_off)
            else:
                const_off = const_size = 0
            struct.pack_into('<I', ctrl, 0x6f8, (const_off or len(code)) - start)
            struct.pack_into('<I', ctrl, 0x708, start)
            struct.pack_into('<I', ctrl, 0x714, STAGES[r['stage']])
            shutil.copyfile(os.path.join(src, r['code_file']), os.path.join(a.out, f'code_{h}.bin'))
            Path(a.out, f'ctrl_{h}.bin').write_bytes(ctrl)
            rows.append([f'za_{h}', r['stage'], '0x0', hex(len(code)), '0x0', '0x800', hex(start),
                         hex((const_off or len(code)) - start), hex(const_off), hex(const_size), h, f'code_{h}.bin', f'ctrl_{h}.bin'])
    with open(os.path.join(a.out, 'manifest.tsv'), 'w', newline='') as f:
        f.write('\t'.join(HEADER) + '\n')
        for row in rows:
            f.write('\t'.join(row) + '\n')
    print(f'{len(rows)} shaders in the corpus, {len(skipped - seen)} left out (incomplete control or unknown header)')


if __name__ == '__main__':
    main()
