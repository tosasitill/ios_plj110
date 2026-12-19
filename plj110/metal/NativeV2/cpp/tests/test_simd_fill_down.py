#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host: python3 tests/test_simd_fill_down.py path/to/plj110nm_compile (requires Xcode Metal).

Build our own MSL, not a system metallib. Interpret the relevant SSA slice of the
actual frontend dump and compare lane-wise with MSL §6.10.2.1 (2026-06-04).
No GPU, camera or user data required.
"""
import functools
import operator
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


def shader(name, ty, args):
    return f"""
kernel void {name}(device const {ty} *a [[buffer(0)]],
                   device const {ty} *b [[buffer(1)]],
                   device {ty} *out [[buffer(2)]],
                   constant ushort &delta [[buffer(3)]],
                   uint i [[thread_position_in_grid]]) {{
    out[i] = simd_shuffle_and_fill_down(a[i], b[i], {args});
}}
"""


def evaluate(text, inputs, delta):
    # Only follow the stored value, not buffer addresses. Unknown operations
    # on this slice must fail the test instead of being assumed to be moves.
    frontend = text.split("// ---- NIR handed to Panfrost")[0]
    defs = dict(re.findall(r"%(\d+) = (.+)", frontend))
    outputs = re.findall(r"@store_ssbo \(%(\d+)", frontend)
    if len(outputs) != 1:
        raise ValueError(f"expected one frontend store, got {outputs}")
    binary = {"iand": operator.and_, "iadd": operator.add, "ior": operator.or_, "ult": operator.lt}

    @functools.cache
    def value(idx, lane):
        expr = defs[idx]
        op = expr.split()[0]
        args = re.findall(r"%(\d+)(?:\.([xyzw]+))?", expr)

        def src(n, at=lane):
            reg, swizzle = args[n]
            v = value(reg, at)
            if swizzle and isinstance(v, tuple):
                return v["xyzw".index(swizzle)]
            return v

        if op == "load_const":
            return int(re.search(r"0x[0-9a-f]+", expr)[0], 16)
        if op == "@load_ssbo":
            return inputs[src(0)][lane]
        if op == "@load_ubo":
            return delta
        if op == "@load_subgroup_invocation":
            return lane
        if op in ("mov", "u2u32"):
            return src(0)
        if op in binary:
            return binary[op](src(0), src(1))
        if op == "bcsel":
            return src(1) if src(0) else src(2)
        if op == "@shuffle":
            return src(0, src(1))
        if op in ("vec2", "vec3", "vec4"):
            return tuple(src(j) for j in range(int(op[-1])))
        raise ValueError(f"unhandled NIR: {expr}")

    return [value(outputs[0], i) for i in range(16)]


class ShuffleDown(unittest.TestCase):
    valid = [(f"down{n}", "half3", n) for n in (2, 4, 8, 16)]
    valid += [(f"default_{ty}", ty, None)
              for ty in ("half", "half2", "half3", "half4", "float", "float2", "float3", "float4")]
    rejected = [("tooWide", "half3", "delta,32"), ("odd", "half3", "delta,3"),
                ("unknown", "half3", "delta,delta"), ("over", "half3", "9,8"),
                ("integer", "uint", "delta")]

    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.path = Path(tmp.name)
        code = "#include <metal_stdlib>\nusing namespace metal;\n"
        for name, ty, width in cls.valid:
            code += shader(name, ty, "delta" if width is None else f"delta,{width}")
        for args in cls.rejected:
            code += shader(*args)
        (cls.path / "src.metal").write_text(code)
        subprocess.run(["xcrun", "-sdk", "iphoneos", "metal", "-std=metal3.0", "src.metal",
                        "-o", "probe.metallib"], cwd=cls.path, check=True, timeout=45)

    def compile(self, name):
        return subprocess.run([compiler, "--nir", name + ".nir", "-o", name + ".bin",
                               "probe.metallib", name], cwd=self.path, capture_output=True, text=True, timeout=30)

    def test_lanes(self):
        for name, ty, width in self.valid:
            with self.subTest(name=name):
                result = self.compile(name)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertGreater((self.path / (name + ".bin")).stat().st_size, 0)
                self.assertIn("subgroup_size 16\n", result.stdout)
                self.assertTrue(int(re.search(r"flags (0x\w+)", result.stdout)[1], 16) & (1 << 24))
                text = (self.path / (name + ".nir")).read_text()
                k = int(ty[-1]) if ty[-1].isdigit() else 1
                data, fill = [[tuple(100 * buf + 4 * lane + j for j in range(k))
                               if k > 1 else 100 * buf + lane for lane in range(16)] for buf in range(2)]
                w = width or 16
                for delta in range(w + 1):
                    expected = []
                    for base in range(0, 16, w):
                        block = data[base:base + w] + fill[base:base + w]
                        expected.extend(block[delta:delta + w])
                    self.assertEqual(evaluate(text, [data, fill], delta), expected, f"{name} delta={delta}")

    def test_fail_closed(self):
        for name, _, _ in self.rejected:
            with self.subTest(name=name):
                result = self.compile(name)
                self.assertEqual(result.returncode, 2, result)
                self.assertIn("unsupported_intrinsic", result.stderr)
                self.assertFalse((self.path / (name + ".bin")).exists())


if __name__ == "__main__":
    compiler = Path(sys.argv.pop(1)).resolve()
    unittest.main()
