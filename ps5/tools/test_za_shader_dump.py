"""Checks of za-shader-dump.py on an artificial shader file."""
import hashlib
import runpy
import struct
import unittest
from pathlib import Path

api = runpy.run_path(str(Path(__file__).with_name('za-shader-dump.py')))
END = struct.pack('<Q', 0xe2400fffff87000f)


def program(words, constants=b'', magic=0x12345678, stage=5):
    code = bytearray(0x80 + 8 * words)
    struct.pack_into('<I', code, 0, magic)
    struct.pack_into('<I', code, 0x30, stage << 10)
    code += END
    if constants:
        code += bytes(-len(code) % 0x100) + constants
    return bytes(code)


def bnsh(codes, tail=b''):
    """Pointer pairs, controls, then the code section; `tail` follows it inside the file."""
    controls, at = 0x400, 0x2000
    data = bytearray(at)
    data[:8] = b'BNSH\0\0\0\0'
    for i, code in enumerate(codes):
        control = controls + 0x900 * i
        struct.pack_into('<2I', data, control, 0x98761234, 1)
        struct.pack_into('<2Q', data, 0x100 + 0x40 * i, control, len(data))
        data += code + bytes(-len(code) % 0x100)
    data[0x60:0x64] = b'grsc'
    struct.pack_into('<I', data, 0x68, len(data) - 0x60)
    data += tail
    struct.pack_into('<I', data, 0x1c, len(data))
    return bytes(data)


class DumpTest(unittest.TestCase):
    def test_size_covers_constants_but_not_the_next_section(self):
        plain, tabled = program(5), program(9, b'\1' * 0x20)
        found, endless = api['programs'](b'pad' + bytes(5) + bnsh([tabled, plain], tail=b'\7' * 0x300))
        self.assertEqual(endless, 0)
        self.assertEqual(len(found), 2)
        by_size = sorted(found.values(), key=lambda value: len(value[0]))
        self.assertEqual((len(by_size[0][0]), by_size[0][2:]), (0xc0, (0, 0)))
        self.assertEqual((len(by_size[1][0]), by_size[1][2:]), (0x200, (0x100, 0x100)))
        for key, value in found.items():
            self.assertEqual(key, hashlib.sha1(value[0]).hexdigest()[:16])
            self.assertEqual(api['stage_of'](value[0]), 'fragment')

    def test_program_without_an_end_is_counted(self):
        broken = program(5).replace(END, bytes(8))
        found, endless = api['programs'](bnsh([broken]))
        self.assertEqual((found, endless), ({}, 1))


if __name__ == '__main__':
    unittest.main()
