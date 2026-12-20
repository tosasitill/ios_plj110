"""Host check: the kernel's embedded-file inflate (kern_exec.c plj110_inflate_file)
calls xz_dec_init(XZ_DYNALLOC, 1 << 21) and never xz_crc32_init(). With the
generator's settings (gen-sileo-app.py: CRC32, LZMA2 dict 2 MiB) a zero CRC table
made every stream end in XZ_DATA_ERROR (r2193: Sileo/installer/rootexec errno=22).
xz_dec_init itself must now build the table."""
import ctypes, lzma, os, subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
INC = ROOT / 'plj110/kernel/src/bsd/kern/plj110_xz_dec.inc'
HARNESS = r'''
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#define PLJ110_XZ_FREESTANDING
#define kmalloc_obj(type) calloc(1, sizeof(type))
#define kfree(ptr) free(ptr)
#define vmalloc(size) malloc(size)
#define vfree(ptr) free(ptr)
#include "%s"
int inflate(const uint8_t *in, size_t n, uint8_t *out, size_t m, size_t *got) {
    struct xz_dec *d = xz_dec_init(XZ_DYNALLOC, 1 << 21);   /* no xz_crc32_init(): kernel order */
    if (!d) return -1;
    struct xz_buf b = { .in = in, .in_pos = 0, .in_size = n, .out = out, .out_pos = 0, .out_size = m };
    enum xz_ret r = xz_dec_run(d, &b);
    xz_dec_end(d);
    *got = b.out_pos;
    return (int)r;
}
'''


class KernelXzCrc(unittest.TestCase):
    def test_crc32_stream_inflates_without_explicit_init(self):
        with tempfile.TemporaryDirectory() as t:
            c = Path(t) / 'h.c'; lib = Path(t) / 'h.dylib'
            c.write_text(HARNESS % INC)
            cmd = ['cc', '-O1', '-shared', '-fPIC', '-w', c, '-o', lib]
            sdk = '/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk'
            if os.path.isdir(sdk):
                cmd[1:1] = ['-isysroot', sdk]
            subprocess.run(cmd, check=True)
            f = ctypes.CDLL(str(lib)).inflate
            f.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
            data = os.urandom(300000) + b'PLJ110' * 200000
            packed = lzma.compress(data, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32,
                                   filters=[{'id': lzma.FILTER_LZMA2, 'preset': 9, 'dict_size': 1 << 21}])
            out = ctypes.create_string_buffer(len(data)); got = ctypes.c_size_t()
            rc = f(packed, len(packed), out, len(data), ctypes.byref(got))
            self.assertEqual(rc, 1, 'XZ_STREAM_END expected')   # enum xz_ret: XZ_OK=0, XZ_STREAM_END=1
            self.assertEqual(got.value, len(data))
            self.assertEqual(out.raw, data)


if __name__ == '__main__':
    unittest.main()
