#!/usr/bin/env python3
"""Z-A: turn the shaders the console saved as missing (debug/missing: manifest.tsv, code_<h>.bin, ctrl_<h>.bin with
the compact NVN1 control) into the translation harness's corpus layout (Wonder's manifest.tsv; ctrl = 0x800 bytes
with +0x6f8 program length, +0x708 program start, +0x714 NVN stage). Hashes stay the runtime's (SHA-1 of the whole
code block, first 16 hex digits), so results.tsv rows match the console's lookups.

Compute programs are left out: the compact control carries no work-group size.

Every manifest*.tsv in each input directory is read (keep one per pull).

Usage: za-shader-corpus.py <missing dir> [<missing dir> ...] --out <corpus dir>
"""
import argparse, csv, os, shutil, struct

STAGES = {'vertex': 0, 'fragment': 1, 'geometry': 2, 'tess_control': 3, 'tess_evaluation': 4, 'compute': 5}
HEADER = ['id', 'stage', 'code_off', 'code_size', 'ctrl_off', 'ctrl_size', 'program_start', 'program_bytes',
          'const_off', 'const_size', 'code_sha1_16', 'code_file', 'ctrl_file']


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('inputs', nargs='+')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    seen, rows, skipped = set(), [], 0
    manifests = [os.path.join(src, n) for src in a.inputs for n in sorted(os.listdir(src))
                 if n.startswith('manifest') and n.endswith('.tsv')]   # manifest.tsv or one per pull
    for path in manifests:
        src = os.path.dirname(path)
        for r in csv.DictReader(open(path, newline=''), delimiter='\t'):
            h = r['code_sha1_16']
            if h in seen:
                continue
            seen.add(h)
            if r['stage'] == 'compute':
                skipped += 1
                continue
            code = open(os.path.join(src, r['code_file']), 'rb').read()
            if struct.unpack_from('<I', code)[0] != 0x12345678 or len(code) <= 0x80:
                skipped += 1
                continue
            start = 0x30
            ctrl = bytearray(0x800)
            const_off, const_size = int(r['const_off'], 0), int(r['const_size'], 0)
            if const_size and const_off + const_size <= len(code):
                struct.pack_into('<I', ctrl, 0x6fc, const_size)
                struct.pack_into('<I', ctrl, 0x700, const_off)
            else:
                const_off = const_size = 0
            struct.pack_into('<I', ctrl, 0x6f8, (const_off or len(code)) - start)
            struct.pack_into('<I', ctrl, 0x708, start)
            struct.pack_into('<I', ctrl, 0x714, STAGES[r['stage']])
            shutil.copyfile(os.path.join(src, r['code_file']), os.path.join(a.out, f'code_{h}.bin'))
            open(os.path.join(a.out, f'ctrl_{h}.bin'), 'wb').write(ctrl)
            rows.append([f'za_{h}', r['stage'], '0x0', hex(len(code)), '0x0', '0x800', hex(start),
                         hex((const_off or len(code)) - start), hex(const_off), hex(const_size), h, f'code_{h}.bin', f'ctrl_{h}.bin'])
    with open(os.path.join(a.out, 'manifest.tsv'), 'w', newline='') as f:
        f.write('\t'.join(HEADER) + '\n')
        for row in rows:
            f.write('\t'.join(row) + '\n')
    print(f'{len(rows)} shaders in the corpus, {skipped} left out (compute or unknown header)')


if __name__ == '__main__':
    main()
