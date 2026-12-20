"""Host checks for fdt_reserved_mblock (shim): LK renumbers /reserved-memory
children mblock-<n>-<name> between boots (r2175 scp_share=45, r2192 =43), so
the SCP and GPUEB handoffs look nodes up by name suffix, never by number."""
import ctypes
import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHIM = ROOT / 'plj110/shim'


def fdt(tree):
    """tree: (name, [(key, bytes)], [children]) -> FDT v17 blob."""
    strings = bytearray()
    offsets = {}
    body = bytearray()

    def soff(k):
        if k not in offsets:
            offsets[k] = len(strings)
            strings.extend(k.encode() + b'\0')
        return offsets[k]

    def pad():
        while len(body) % 4:
            body.append(0)

    def node(n):
        name, props, kids = n
        body.extend(struct.pack('>I', 1) + name.encode() + b'\0')
        pad()
        for k, v in props:
            body.extend(struct.pack('>III', 3, len(v), soff(k)) + v)
            pad()
        for c in kids:
            node(c)
        body.extend(struct.pack('>I', 2))

    node(tree)
    body.extend(struct.pack('>I', 9))
    rsv = 40
    start = rsv + 16
    strs = start + len(body)
    total = strs + len(strings)
    hdr = struct.pack('>10I', 0xd00dfeed, total, start, strs, rsv, 17, 16, 0, len(strings), len(body))
    return hdr + bytes(16) + bytes(body) + bytes(strings)


def rmem(*names, extra=()):
    kids = [(n, [('reg', bytes(16))], []) for n in names]
    return ('', [], [('reserved-memory', [], kids)] + list(extra))


class ReservedMblock(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        lib = Path(cls.tmp.name) / 'fdt_property.dylib'
        cmd = ['cc', '-O2', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror', SHIM / 'fdt_property.c', '-o', lib]
        sdk = '/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk'  # same pin as test_awdl_roc_glue.py
        if os.path.isdir(sdk):
            cmd[1:1] = ['-isysroot', sdk]
        subprocess.run(cmd, check=True)
        cls.f = ctypes.CDLL(str(lib)).fdt_reserved_mblock
        cls.f.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]

    def look(self, blob, suffix, cap=128):
        buf = ctypes.create_string_buffer(len(blob) + 8)
        base = (ctypes.addressof(buf) + 7) & ~7
        ctypes.memmove(base, blob, len(blob))
        out = ctypes.create_string_buffer(cap)
        rc = self.f(base, suffix.encode(), out, cap)
        return rc, out.value.decode()

    def test_number_moves(self):
        for n in (43, 45, 7):
            blob = fdt(rmem('mblock-44-SCP-reserved', f'mblock-{n}-reserve-memory-scp_share'))
            self.assertEqual(self.look(blob, 'reserve-memory-scp_share'),
                             (1, f'/reserved-memory/mblock-{n}-reserve-memory-scp_share'))
            self.assertEqual(self.look(blob, 'SCP-reserved'), (1, '/reserved-memory/mblock-44-SCP-reserved'))

    def test_exact_suffix_only(self):
        blob = fdt(rmem('mblock-43-reserve-memory-scp_share_x', 'mblock-4x-reserve-memory-scp_share',
                        'mblock--reserve-memory-scp_share', 'reserve-memory-scp_share'))
        self.assertEqual(self.look(blob, 'reserve-memory-scp_share')[0], -2)

    def test_duplicate_refused(self):
        blob = fdt(rmem('mblock-43-reserve-memory-scp_share', 'mblock-45-reserve-memory-scp_share'))
        self.assertEqual(self.look(blob, 'reserve-memory-scp_share'), (-1, ''))

    def test_outside_reserved_memory_ignored(self):
        other = ('soc', [], [('mblock-43-reserve-memory-scp_share', [], [])])
        blob = fdt(rmem('mblock-44-SCP-reserved', extra=[other]))
        self.assertEqual(self.look(blob, 'reserve-memory-scp_share')[0], -2)

    def test_small_buffer_and_bad_blob(self):
        blob = fdt(rmem('mblock-43-reserve-memory-scp_share'))
        self.assertEqual(self.look(blob, 'reserve-memory-scp_share', cap=24)[0], -1)
        self.assertEqual(self.look(b'\0' * 64, 'reserve-memory-scp_share')[0], -1)


if __name__ == '__main__':
    unittest.main()
