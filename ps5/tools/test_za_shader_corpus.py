"""Regression checks using artificial shader headers and payload sizes."""
import csv
import runpy
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

api = runpy.run_path(str(Path(__file__).with_name('za-shader-corpus.py')))


def control(x=8, y=4, z=1, shared=256):
    data = bytearray(0x878)
    struct.pack_into('<6I', data, 0, 0x98761234, 1, 16, 0x120, 11, 0x878)
    struct.pack_into('<I', data, 0x20, 0x880)
    struct.pack_into('<I', data, 0x708, 0x100)
    struct.pack_into('<I', data, 0x714, 5)
    struct.pack_into('<4I', data, 0x748, x, y, z, shared)
    return data


def capture(folder, ctrl, hashes):
    folder.mkdir()
    with (folder / 'manifest.tsv').open('w', newline='') as f:
        writer = csv.writer(f, delimiter='\t')
        writer.writerow(api['HEADER'])
        for key, stage in hashes:
            code = bytearray(0x300)
            struct.pack_into('<I', code, 0, 0x12345679 if stage == 'compute' else 0x12345678)
            (folder / f'code_{key}.bin').write_bytes(code)
            (folder / f'ctrl_{key}.bin').write_bytes(ctrl)
            writer.writerow([key, stage, 0, hex(len(code)), 0, hex(len(ctrl)), 0, hex(len(code)),
                             '0x200', '0x100', key, f'code_{key}.bin', f'ctrl_{key}.bin'])


class CorpusTest(unittest.TestCase):
    def test_layout_requires_valid_metadata(self):
        parse = api['compute_layout']
        self.assertEqual(parse(control()), (8, 4, 1, 256))
        self.assertEqual(parse(control(20, 11)), (20, 11, 1, 256))
        for invalid in [control()[:0x120], control(x=0), control(y=1024),
                        control(z=65), control(shared=0x10001), bytes(0x878)]:
            self.assertIsNone(parse(invalid))

    def test_recapture_and_filters(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            old, new, out = root / 'old', root / 'new', root / 'out'
            shader = ('aaaabbbbccccdddd', 'compute')
            vertex = ('ddddccccbbbbaaaa', 'vertex')
            capture(old, control()[:0x120], [shader, vertex, ('0000000000000000', 'compute')])
            capture(new, control(), [shader, shader])
            for options in ([], ['--compute-only']):
                argv = ['za-shader-corpus.py', str(old), str(new), '--out', str(out), *options]
                with patch.object(sys, 'argv', argv):
                    api['main']()
                with (out / 'manifest.tsv').open(newline='') as f:
                    rows = list(csv.DictReader(f, delimiter='\t'))
                self.assertEqual([r['stage'] for r in rows], ['compute'] if options else ['vertex', 'compute'])
                self.assertEqual(rows[-1]['program_start'], '0x100')
                self.assertEqual(rows[-1]['program_bytes'], '0x100')
                ctrl = (out / rows[-1]['ctrl_file']).read_bytes()
                self.assertEqual(len(ctrl), 0x800)
                self.assertEqual(struct.unpack_from('<3I', ctrl, 0x6f8), (0x100, 0x100, 0x200))
                self.assertEqual(struct.unpack_from('<I', ctrl, 0x708)[0], 0x100)
                self.assertEqual(struct.unpack_from('<I', ctrl, 0x714)[0], 5)
                self.assertEqual(struct.unpack_from('<4I', ctrl, 0x748), (8, 4, 1, 256))
                if not options:
                    self.assertEqual(rows[0]['program_start'], '0x30')
                    self.assertEqual(rows[0]['program_bytes'], '0x1d0')


if __name__ == '__main__':
    unittest.main()
