#!/usr/bin/env python3
"""Put back the image atomics the shader translator leaves out.

SURED changes an image texel atomically and returns nothing. The translator treats it like an atomic whose result is
never read and drops it, so the shader writes nothing. Z-A has one such shader: the pass that projects the scene
onto the water planes (SURED.B.2D_ARRAY.MAX.U32). Without it the water reflects nothing at all.

Every SURED of the corpus is translated again as a plain store to the same texel, and the store is then replaced in
the SPIR-V by the atomic. Run it between the translation (spirv_harness --batch) and pack-shaders.py.

Usage: fix-image-atomics.py --corpus <dir> --spirv <dir with results.tsv> --harness <spirv_harness.exe>
"""
import argparse, csv, struct, subprocess, tempfile
from pathlib import Path

# opcode numbers of the SPIR-V specification
TYPE_INT, TYPE_IMAGE, TYPE_POINTER, CONSTANT, VARIABLE, LOAD, IMAGE_TEXEL_POINTER = 21, 25, 32, 43, 59, 61, 60
COMPOSITE_CONSTRUCT, IMAGE_WRITE, BITCAST = 80, 99, 124
ATOMIC = {0: 234, 1: 237, 2: 239, 5: 240, 6: 241, 7: 242}     # add, unsigned min, unsigned max, and, or, xor
UNIFORM_CONSTANT, IMAGE_STORAGE, FORMAT_R32UI = 0, 11, 33


def is_sured(word):
    return word >> 53 == 0xEB5 >> 1 and word >> 52 & 1


def instructions(code):
    """Offsets and words of the instructions; every fourth word schedules the next three."""
    for offset in range(0, len(code) - 7, 8):
        if offset // 8 % 4:
            yield offset, struct.unpack_from('<Q', code, offset)[0]


def as_store(word):
    """SUST.B with the same data register, coordinates, dimension and image, writing the red component."""
    if word >> 20 & 7:
        raise ValueError('only 32-bit unsigned atomics are handled')
    keep = (0xffff | 7 << 16 | 0x7ff << 33 | 0xf << 44 | 0xf << 48)
    return 0xeb20 << 48 | word & keep & ~(0xf << 48) | 1 << 20


def make_atomic(spirv, op):
    words = list(struct.unpack(f'<{len(spirv) // 4}I', spirv))
    items, at = [], 5
    while at < len(words):
        n = words[at] >> 16
        items.append([words[at] & 0xffff, *words[at + 1:at + n]])
        at += n
    result = {}                                  # id -> instruction, for those used here
    for item in items:
        if item[0] in (TYPE_IMAGE, TYPE_INT, TYPE_POINTER):
            result[item[1]] = item
        elif item[0] in (VARIABLE, LOAD, COMPOSITE_CONSTRUCT, BITCAST, CONSTANT):
            result[item[2]] = item
    writes = [item for item in items if item[0] == IMAGE_WRITE]
    if len(writes) != 1:
        raise ValueError(f'{len(writes)} image writes instead of one')
    write, = writes
    load = result[write[1]]
    variable = result[load[3]]
    image = result[result[variable[1]][3]]
    texel = result[write[3]]
    value = result[texel[3]]                     # the float made from the integer to write
    if load[0] != LOAD or texel[0] != COMPOSITE_CONSTRUCT or value[0] != BITCAST:
        raise ValueError('the store does not look as expected')
    if sum(item[0] == LOAD and item[3] == variable[2] for item in items) != 1:
        raise ValueError('the image is used elsewhere too')
    uint = next(item[1] for item in items if item[0] == TYPE_INT and item[2:] == [32, 0])
    if items.index(result[uint]) > items.index(variable):
        items.remove(result[uint])
        items.insert(next(i for i, item in enumerate(items) if item[0] == TYPE_INT), result[uint])
    new = words[3]
    image_type, image_pointer, texel_pointer, zero, one, bits, pointer, old = range(new, new + 8)
    words[3] = new + 8
    where = items.index(variable)
    items[where:where] = [[TYPE_IMAGE, image_type, uint, *image[3:8], FORMAT_R32UI],
                          [TYPE_POINTER, image_pointer, UNIFORM_CONSTANT, image_type],
                          [TYPE_POINTER, texel_pointer, IMAGE_STORAGE, uint],
                          [CONSTANT, uint, zero, 0], [CONSTANT, uint, one, 1]]
    variable[1] = image_pointer
    items.remove(load)
    where = items.index(write)
    items[where:where + 1] = [[BITCAST, uint, bits, value[3]],
                              [IMAGE_TEXEL_POINTER, texel_pointer, pointer, variable[2], write[2], zero],
                              [ATOMIC[op], uint, old, pointer, one, zero, bits]]    # device scope, relaxed
    out = words[:5]
    for item in items:
        out += [len(item) << 16 | item[0], *item[1:]]
    return struct.pack(f'<{len(out)}I', *out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--corpus', required=True, type=Path)
    ap.add_argument('--spirv', required=True, type=Path)
    ap.add_argument('--harness', required=True, type=Path)
    a = ap.parse_args()
    with open(a.corpus / 'manifest.tsv', newline='', encoding='utf-8') as f:
        shaders = list(csv.DictReader(f, delimiter='\t'))
    with open(a.spirv / 'results.tsv', newline='', encoding='utf-8') as f:
        reader = csv.DictReader(f, delimiter='\t')
        fields, rows = reader.fieldnames, list(reader)
    key = 'code_sha1_16' if 'code_sha1_16' in fields else fields[0]
    by_hash = {row[key].removeprefix('za_'): row for row in rows}
    fixed = 0
    for shader in shaders:
        code = bytearray((a.corpus / shader['code_file']).read_bytes())
        found = [(offset, word) for offset, word in instructions(code) if is_sured(word)]
        if not found:
            continue
        name = shader['code_sha1_16']
        if len(found) != 1:
            raise SystemExit(f'{name}: {len(found)} image atomics, only one is handled')
        (offset, word), = found
        struct.pack_into('<Q', code, offset, as_store(word))
        with tempfile.TemporaryDirectory() as tmp:
            store, out = Path(tmp, 'code.bin'), Path(tmp, 'out.spv')
            store.write_bytes(code)
            subprocess.run([a.harness, store, a.corpus / shader['ctrl_file'], '-o', out], check=True,
                           stdout=subprocess.DEVNULL)
            spirv = make_atomic(out.read_bytes(), word >> 24 & 7)
        (a.spirv / f'{name}.spv').write_bytes(spirv)
        by_hash[name]['spv_bytes'] = str(len(spirv))
        fixed += 1
        print(f'{name}: image atomic at {offset:#x} restored')
    with open(a.spirv / 'results.tsv', 'w', newline='', encoding='utf-8') as f:
        writer = csv.DictWriter(f, fields, delimiter='\t', lineterminator='\n')
        writer.writeheader()
        writer.writerows(rows)
    print(f'{fixed} shaders fixed')


if __name__ == '__main__':
    main()
