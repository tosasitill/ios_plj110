"""P1 read-only direct DMA + bounce pre-clean removal, kernel transport copy.

Modeled completions only (ufs_direct_harness.c): no MT6993 MMIO, SMMU, cache
or link behaviour is qualified here. The shim copy keeps test_ufs_ro.py.
"""
import ctypes as C
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SRC = ROOT / 'plj110/kernel/src/bsd/dev/plj110_ufs'
BOUNCE_PA = 0x140100000 + 0x4000


class Partition(C.Structure):
    _fields_ = [('first', C.c_uint64), ('count', C.c_uint64), ('guid', C.c_uint8 * 16)]


class Extent(C.Structure):
    _fields_ = [('file', C.c_uint64), ('part', C.c_uint64), ('count', C.c_uint64)]


class DirectTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='plj110-ufs-direct-')
        lib = Path(cls.tmp.name) / 'ufs_direct.dylib'
        # Default CLT SDK on this Mac breaks tapi linking; pin the known-good
        # shim SDK when present (same workaround as the host unit tests).
        shim = Path('/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk')
        sdk = ['-isysroot', str(shim)] if shim.exists() else []
        subprocess.run([shutil.which('clang'), '-O2', '-shared', '-fPIC', *sdk,
                        '-Wall', '-Wextra', '-Werror', '-I', str(SRC),
                        str(HERE / 'ufs_direct_harness.c'),
                        str(SRC / 'ufs_ro.c'), str(SRC / 'ufs_volume.c'),
                        '-o', str(lib)], check=True)
        cls.lib = C.CDLL(str(lib))
        cls.lib.test_arena.restype = C.c_void_p
        for name in ('test_direct_cmds', 'test_direct_bytes', 'test_bounce_read_cmds',
                     'test_fallbacks', 'test_sync_data_pre', 'test_sync_data_post',
                     'test_direct_sync_pre', 'test_direct_sync_post', 'test_last_prdt_pa0'):
            getattr(cls.lib, name).restype = C.c_uint64
        cls.lib.test_image_mapped.argtypes = [C.c_uint, C.POINTER(Partition),
                                              C.POINTER(Extent), C.c_size_t, C.c_uint64,
                                              C.c_uint64, C.c_void_p, C.c_size_t]
        cls.lib.test_read.argtypes = [C.c_uint, C.c_uint64, C.c_uint32, C.c_void_p]
        cls.lib.test_disk.argtypes = [C.c_void_p, C.c_size_t, C.c_uint64]
        cls.lib.test_inquiry.argtypes = [C.c_uint, C.c_void_p, C.c_size_t]
        cls.lib.test_bind_write.argtypes = [C.c_uint, C.POINTER(Partition),
                                            C.POINTER(Extent), C.c_size_t, C.c_uint64]
        cls.lib.test_write_image.argtypes = [C.c_uint64, C.c_void_p, C.c_size_t]
        cls.lib.test_disk_copy.argtypes = [C.c_void_p, C.c_size_t]

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def setUp(self):
        self.lib.test_reset()
        self.disk = bytes((i // 4096) % 251 for i in range(0x200000))
        # per-block pattern above is constant per block; make bytes distinct too
        self.disk = bytes(((i // 4096) * 7 + (i % 4096) // 64) % 256
                          for i in range(0x200000))
        buf = C.create_string_buffer(self.disk, len(self.disk))
        self.lib.test_disk(buf, len(self.disk), 512)

    def opened(self, direct=1):
        self.assertEqual(self.lib.test_open(direct), 0)
        self.assertEqual(self.lib.test_capacity(2), 0)

    def arena(self, offset=0, size=0x200000):
        return (C.c_char * size).from_address(self.lib.test_arena() + offset)

    def image_read(self, offset, length, dst_off=0):
        part = Partition(10, 400)
        ext = (Extent * 1)(Extent(0, 30, 200))
        dst = self.lib.test_arena() + dst_off
        return self.lib.test_image_mapped(2, C.byref(part), ext, 1, 200,
                                          offset, dst, length)

    def test_scattered_direct_read_skips_bounce_and_memcpy(self):
        self.opened()
        self.assertEqual(self.image_read(0, 512 * 1024), 0)
        self.assertEqual(self.arena(0, 512 * 1024).raw,
                         self.disk[40 * 4096:40 * 4096 + 512 * 1024])
        self.assertEqual(self.lib.test_direct_cmds(), 1)
        self.assertEqual(self.lib.test_direct_bytes(), 512 * 1024)
        self.assertEqual(self.lib.test_bounce_read_cmds(), 0)
        self.assertEqual(self.lib.test_fallbacks(), 0)
        # 512 KiB at scattered 16 KiB pages: many PRDs, none into bounce.
        self.assertGreater(self.lib.test_last_prdt_count(), 8)
        self.assertNotEqual(self.lib.test_last_prdt_pa0(), BOUNCE_PA)
        # Cache maintenance on the caller buffer, none on the bounce window.
        self.assertEqual(self.lib.test_direct_sync_pre(), 512 * 1024)
        self.assertEqual(self.lib.test_direct_sync_post(), 512 * 1024)
        self.assertEqual(self.lib.test_sync_data_pre(), 32)   # capacity only
        self.assertEqual(self.lib.test_forbidden(), 0)

    def test_full_2mib_direct_read_fits_prd_cap(self):
        self.opened()
        # extent window is 200 blocks; read raw LUN blocks for the full 2 MiB
        self.assertEqual(self.lib.test_read(2, 0, 512, self.lib.test_arena()), 0)
        self.assertEqual(self.arena().raw, self.disk)
        self.assertEqual(self.lib.test_direct_cmds(), 1)
        self.assertLessEqual(self.lib.test_last_prdt_count(), 160)
        self.assertEqual(self.lib.test_forbidden(), 0)

    def test_contiguous_segments_merge_and_cap_at_256kib(self):
        self.lib.test_mode(4)
        self.opened()
        self.assertEqual(self.lib.test_read(2, 0, 512, self.lib.test_arena()), 0)
        self.assertEqual(self.arena().raw, self.disk)
        self.assertEqual(self.lib.test_last_prdt_count(), 8)  # 2 MiB / 256 KiB

    def test_segment_failure_falls_back_to_bounce(self):
        self.opened()
        self.lib.test_mode(1)
        self.assertEqual(self.image_read(0, 64 * 1024), 0)
        self.assertEqual(self.arena(0, 64 * 1024).raw,
                         self.disk[40 * 4096:40 * 4096 + 64 * 1024])
        self.assertEqual(self.lib.test_direct_cmds(), 0)
        self.assertEqual(self.lib.test_bounce_read_cmds(), 1)
        self.assertEqual(self.lib.test_fallbacks(), 1)
        self.assertEqual(self.lib.test_last_prdt_pa0(), BOUNCE_PA)

    def test_corrupt_segment_sum_never_submits_direct(self):
        self.opened()
        self.lib.test_mode(2)
        before = self.lib.test_commands()
        self.assertEqual(self.image_read(0, 64 * 1024), 0)
        self.assertEqual(self.lib.test_commands(), before + 1)  # bounce only
        self.assertEqual(self.lib.test_direct_cmds(), 0)
        self.assertEqual(self.lib.test_fallbacks(), 1)
        self.assertEqual(self.arena(0, 64 * 1024).raw,
                         self.disk[40 * 4096:40 * 4096 + 64 * 1024])

    def test_unaligned_and_partial_reads_stay_on_bounce(self):
        self.opened()
        self.assertEqual(self.image_read(0, 4096, dst_off=8), 0)
        self.assertEqual(self.arena(8, 4096).raw, self.disk[40 * 4096:41 * 4096])
        self.assertEqual(self.lib.test_direct_cmds(), 0)
        self.assertEqual(self.lib.test_bounce_read_cmds(), 1)
        # partial-block chunk (skip != 0) never direct-DMAs past take
        self.assertEqual(self.image_read(512, 4096, dst_off=0), 0)
        self.assertEqual(self.arena(0, 4096).raw,
                         self.disk[40 * 4096 + 512:40 * 4096 + 512 + 4096])
        self.assertEqual(self.lib.test_direct_cmds(), 0)
        self.assertEqual(self.lib.test_bounce_read_cmds(), 2)

    def test_legacy_sector_edges(self):
        self.opened(direct=0)
        for offset, length in [(512, 512), (3584, 8192), (512, 199*4096 + 3584)]:
            self.assertEqual(self.image_read(offset, length), 0)
            start = 40*4096 + offset
            self.assertEqual(self.arena(0, length).raw, self.disk[start:start+length])
        self.assertEqual(self.lib.test_direct_cmds(), 0)

    def test_legacy_timeout_retains_private_dma(self):
        self.opened(direct=0)
        self.lib.test_mode(3)
        before = self.arena(0, 4096).raw
        self.assertNotEqual(self.image_read(0, 4096), 0)
        self.assertEqual(self.lib.test_poisoned(), 1)
        self.assertEqual(self.arena(0, 4096).raw, before)
        self.lib.test_mode(0)
        self.assertNotEqual(self.image_read(0, 4096), 0)

    def test_direct_disabled_is_pure_bounce(self):
        self.opened(direct=0)
        self.assertEqual(self.image_read(0, 128 * 1024), 0)
        self.assertEqual(self.lib.test_direct_cmds(), 0)
        self.assertEqual(self.lib.test_fallbacks(), 0)
        self.assertEqual(self.lib.test_bounce_read_cmds(), 1)
        self.assertEqual(self.arena(0, 128 * 1024).raw,
                         self.disk[40 * 4096:40 * 4096 + 128 * 1024])

    def test_bounce_read_has_no_preclean_but_management_and_write_do(self):
        self.opened(direct=0)
        pre0 = self.lib.test_sync_data_pre()
        self.assertEqual(self.image_read(0, 64 * 1024), 0)
        # block READ: no bounce pre-clean (post flush of prior command left
        # the window clean); post flush still happens.
        self.assertEqual(self.lib.test_sync_data_pre(), pre0)
        self.assertGreaterEqual(self.lib.test_sync_data_post(), 64 * 1024)
        out = C.create_string_buffer(36)
        self.assertEqual(self.lib.test_inquiry(2, out, 36), 0)
        self.assertEqual(self.lib.test_sync_data_pre(), pre0 + 36)
        # write path: bounce, pre-clean present, data lands, PRDT is bounce
        part = Partition(10, 400)
        ext = (Extent * 1)(Extent(0, 30, 200))
        self.assertEqual(self.lib.test_bind_write(2, C.byref(part), ext, 1, 200), 0)
        payload = bytes([0xA5]) * 8192
        pre1 = self.lib.test_sync_data_pre()
        self.assertEqual(self.lib.test_write_image(
            0, C.create_string_buffer(payload, len(payload)), len(payload)), 0)
        self.assertEqual(self.lib.test_sync_data_pre(), pre1 + len(payload))
        self.assertEqual(self.lib.test_last_prdt_pa0(), BOUNCE_PA)
        snap = C.create_string_buffer(0x200000)
        self.lib.test_disk_copy(snap, len(snap))
        self.assertEqual(snap.raw[40 * 4096:40 * 4096 + 8192], payload)
        self.assertEqual(self.lib.test_direct_cmds(), 0)

    def test_direct_timeout_poisons_and_stops_followups(self):
        self.opened()
        self.lib.test_mode(3)
        self.assertNotEqual(self.image_read(0, 64 * 1024), 0)
        self.assertEqual(self.lib.test_poisoned(), 1)
        self.lib.test_mode(0)
        self.assertNotEqual(self.image_read(0, 4096), 0)
        self.assertEqual(self.lib.test_direct_cmds(), 0)


if __name__ == '__main__':
    unittest.main()
