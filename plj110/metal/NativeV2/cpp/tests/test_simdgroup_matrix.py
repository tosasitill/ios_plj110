#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for the simdgroup_matrix 8x8 -> Mali MMUL lowering.

Three layers, each honest about what it proves:

1. Layout simulation (always runs, no GPU/Mesa/Xcode): re-implements the
   fragment layout contract from air_to_nir.cpp is_matrix_type() in Python
   -- 16 lanes, vec4 fragment, component p = 2*br + bc of lane (g0, g1)
   holding M[4*br + g0][4*bc + g1] -- plus the 4x4 MMUL tile decomposition
   (8 MMULs per 8x8x8), the v2f16 operand packing shuffle, load/store
   addressing (stride/origin/transpose), init_diag/init_filled and
   extract/insert element semantics.  Compared against naive matrix math
   on randomised inputs.  This validates the *design math*, not the C++
   codegen.

2. MSL probe (skipped without Xcode `metal`): compiles our own
   simdgroup_matrix kernels and asserts the AIR intrinsic names/signatures
   the lowering dispatches on actually appear (load/store/
   multiply_accumulate/init_diag/init_filled, f32/f16/bf16).

3. NIR check (only when a plj110nm_compile path is passed as argv[1]):
   feeds the probe metallib through the real compiler and asserts each
   multiply_accumulate became 8 cmat_muladd_pan intrinsics with no
   unsupported-intrinsic error.  This is the layer that proves the C++
   lowering; run it wherever the host compiler is built (Linux + Mesa).

Usage: python3 tests/test_simdgroup_matrix.py [path/to/plj110nm_compile]
"""
import random
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

# --------------------------------------------------------------------------
# Layer 1: layout simulation
# --------------------------------------------------------------------------

def frag_of(mat):
    """8x8 matrix -> per-lane vec4 fragments: frag[lane][p]."""
    frag = [[None] * 4 for _ in range(16)]
    for lane in range(16):
        g0, g1 = lane // 4, lane % 4
        for p in range(4):
            br, bc = p // 2, p % 2
            frag[lane][p] = mat[4 * br + g0][4 * bc + g1]
    return frag


def mat_of(frag):
    mat = [[None] * 8 for _ in range(8)]
    for lane in range(16):
        g0, g1 = lane // 4, lane % 4
        for p in range(4):
            br, bc = p // 2, p % 2
            mat[4 * br + g0][4 * bc + g1] = frag[lane][p]
    return mat


def mmul_4x4(a_op, b_op, c_op):
    """One hardware MMUL: lane (g0,g1) supplies A[g0][g1], B[g0][g1] and
    holds C[g0][g1] of a 4x4 tile.  a_op/b_op/c_op are per-lane scalars."""
    a = [[a_op[4 * r + k] for k in range(4)] for r in range(4)]
    b = [[b_op[4 * k + c] for c in range(4)] for k in range(4)]
    out = [None] * 16
    for r in range(4):
        for c in range(4):
            out[4 * r + c] = c_op[4 * r + c] + sum(a[r][k] * b[k][c]
                                                   for k in range(4))
    return out


def muladd_f32(a_frag, b_frag, c_frag):
    """8 MMULs: 4 output tiles x 2 K slices, operands already in-lane."""
    acc = [[c_frag[lane][p] for lane in range(16)] for p in range(4)]
    for br in range(2):
        for bc in range(2):
            for s in range(2):
                a_op = [a_frag[lane][2 * br + s] for lane in range(16)]
                b_op = [b_frag[lane][2 * s + bc] for lane in range(16)]
                acc[2 * br + bc] = mmul_4x4(a_op, b_op, acc[2 * br + bc])
    return [[acc[p][lane] for p in range(4)] for lane in range(16)]


def pack_v2f16_operand(frag, comp):
    """MMUL.v2f16 operand register per lane: lane (g0,g1) packs the pair
    (elem at lane (g0, 2j), elem at lane (g0, 2j+1)), j = g1 & 1, gathered
    with the CLPER shuffle in lower_matrix_muladd()."""
    out = []
    for lane in range(16):
        g0, g1 = lane // 4, lane % 4
        j = g1 & 1
        lo = frag[4 * g0 + 2 * j][comp]
        hi = frag[4 * g0 + 2 * j + 1][comp]
        out.append((lo, hi))
    return out


def mmul_v2f16(a_packed, b_packed, c_op):
    """Hardware semantics of the packed operands: A[r][2j], A[r][2j+1] sit
    in lane 4r+j; B[k][2j], B[k][2j+1] sit in lane 4k+j (panvk layout)."""
    a = [[None] * 4 for _ in range(4)]
    b = [[None] * 4 for _ in range(4)]
    for r in range(4):
        for j in range(2):
            a[r][2 * j], a[r][2 * j + 1] = a_packed[4 * r + j]
    for k in range(4):
        for j in range(2):
            b[k][2 * j], b[k][2 * j + 1] = b_packed[4 * k + j]
    out = [None] * 16
    for r in range(4):
        for c in range(4):
            out[4 * r + c] = c_op[4 * r + c] + sum(a[r][k] * b[k][c]
                                                   for k in range(4))
    return out


def muladd_f16(a_frag, b_frag, c_frag):
    acc = [[c_frag[lane][p] for lane in range(16)] for p in range(4)]
    aop = {(br, s): pack_v2f16_operand(a_frag, 2 * br + s)
           for br in range(2) for s in range(2)}
    bop = {(bc, s): pack_v2f16_operand(b_frag, 2 * s + bc)
           for bc in range(2) for s in range(2)}
    for br in range(2):
        for bc in range(2):
            for s in range(2):
                acc[2 * br + bc] = mmul_v2f16(aop[(br, s)], bop[(bc, s)],
                                              acc[2 * br + bc])
    return [[acc[p][lane] for p in range(4)] for lane in range(16)]


def load_frag(mem, stride, origin, transpose):
    """matrix_elem_ptr(): M[r][c] at mem[(oy+r)*stride + ox+c], transposed
    swaps r/c in the address: mem[(oy+c)*stride + ox+r]."""
    ox, oy = origin
    mat = [[None] * 8 for _ in range(8)]
    for r in range(8):
        for c in range(8):
            mat[r][c] = (mem[(oy + c) * stride + ox + r] if transpose
                         else mem[(oy + r) * stride + ox + c])
    return frag_of(mat)


def store_mem(frag, stride, origin, transpose, size):
    ox, oy = origin
    mem = [None] * size
    mat = mat_of(frag)
    for r in range(8):
        for c in range(8):
            idx = ((oy + c) * stride + ox + r if transpose
                   else (oy + r) * stride + ox + c)
            mem[idx] = mat[r][c]
    return mem


def naive_muladd(a, b, c):
    return [[c[r][col] + sum(a[r][k] * b[k][col] for k in range(8))
             for col in range(8)] for r in range(8)]


def rand_mat(rng):
    return [[rng.randint(-4, 4) for _ in range(8)] for _ in range(8)]


class LayoutSimulation(unittest.TestCase):
    def setUp(self):
        self.rng = random.Random(20261221)

    def test_fragment_roundtrip(self):
        for _ in range(50):
            m = rand_mat(self.rng)
            self.assertEqual(mat_of(frag_of(m)), m)

    def test_muladd_f32_matches_naive(self):
        for _ in range(200):
            a, b, c = rand_mat(self.rng), rand_mat(self.rng), rand_mat(self.rng)
            got = mat_of(muladd_f32(frag_of(a), frag_of(b), frag_of(c)))
            self.assertEqual(got, naive_muladd(a, b, c))

    def test_muladd_f16_packing_matches_naive(self):
        for _ in range(200):
            a, b, c = rand_mat(self.rng), rand_mat(self.rng), rand_mat(self.rng)
            got = mat_of(muladd_f16(frag_of(a), frag_of(b), frag_of(c)))
            self.assertEqual(got, naive_muladd(a, b, c))

    def test_load_store_stride_origin_transpose(self):
        stride, origin = 24, (5, 3)
        mem = [self.rng.randint(-99, 99) for _ in range(stride * 16)]
        for transpose in (False, True):
            frag = load_frag(mem, stride, origin, transpose)
            back = store_mem(frag, stride, origin, transpose, len(mem))
            for r in range(8):
                for c in range(8):
                    idx = ((origin[1] + c) * stride + origin[0] + r if transpose
                           else (origin[1] + r) * stride + origin[0] + c)
                    self.assertEqual(back[idx], mem[idx])

    def test_init_diag_and_filled(self):
        v = 7
        # init_diag fragment: comp p of lane (g0,g1) is v iff p in {0,3}
        # and g0 == g1, else 0 (lowering's on_diag select).
        frag = []
        for lane in range(16):
            g0, g1 = lane // 4, lane % 4
            d = v if g0 == g1 else 0
            frag.append([d, 0, 0, d])
        mat = mat_of(frag)
        for r in range(8):
            for c in range(8):
                self.assertEqual(mat[r][c], v if r == c else 0)
        filled = mat_of([[v] * 4 for _ in range(16)])
        self.assertTrue(all(x == v for row in filled for x in row))

    def test_extract_insert_element(self):
        # matrix_extract_const/insert_const: idx = row*8+col lives in lane
        # 4*(row%4)+(col%4), component 2*(row/4)+(col/4).
        m = rand_mat(self.rng)
        frag = frag_of(m)
        for idx in range(64):
            row, col = idx // 8, idx % 8
            owner = 4 * (row % 4) + (col % 4)
            comp = 2 * (row // 4) + (col // 4)
            self.assertEqual(frag[owner][comp], m[row][col])
            frag2 = [row_[:] for row_ in frag]
            frag2[owner][comp] = 12345
            self.assertEqual(mat_of(frag2)[row][col], 12345)


# --------------------------------------------------------------------------
# Layer 2: MSL probe -> AIR intrinsic names
# --------------------------------------------------------------------------

PROBE_MSL = r"""
#include <metal_stdlib>
#include <metal_simdgroup_matrix>
using namespace metal;
kernel void sg_f32(device const float *a [[buffer(0)]],
                   device const float *b [[buffer(1)]],
                   device float *c [[buffer(2)]],
                   constant ulong2 &org [[buffer(3)]]) {
    simdgroup_matrix<float, 8, 8> ma, mb, mc(0.0f);
    simdgroup_load(ma, a, 64, org, true);
    simdgroup_load(mb, b, 64);
    simdgroup_multiply_accumulate(mc, ma, mb, mc);
    simdgroup_store(mc, c, 64, org, false);
    simdgroup_matrix<float, 8, 8> mf = make_filled_simdgroup_matrix<float, 8, 8>(1.0f);
    simdgroup_store(mf, c + 4096, 8);
}
kernel void sg_f16(device const half *a [[buffer(0)]],
                   device const half *b [[buffer(1)]],
                   device float *c [[buffer(2)]]) {
    simdgroup_matrix<half, 8, 8> ma, mb;
    simdgroup_matrix<float, 8, 8> mc(0.0f);
    simdgroup_load(ma, a, 64);
    simdgroup_load(mb, b, 64);
    simdgroup_multiply_accumulate(mc, ma, mb, mc);
    simdgroup_store(mc, c, 64);
}
kernel void sg_bf16(device const bfloat *a [[buffer(0)]],
                    device const bfloat *b [[buffer(1)]],
                    device float *c [[buffer(2)]]) {
    simdgroup_matrix<bfloat, 8, 8> ma, mb, mz(0.0bf);
    simdgroup_matrix<float, 8, 8> mc(0.0f);
    simdgroup_load(ma, a, 64);
    simdgroup_load(mb, b, 64);
    simdgroup_multiply_accumulate(mc, ma, mb, mc);
    simdgroup_multiply_accumulate(mc, mz, mz, mc);
    simdgroup_store(mc, c, 64);
}
"""

EXPECTED_INTRINSICS = [
    "air.simdgroup_matrix_8x8_load.v64f32.p1f32",
    "air.simdgroup_matrix_8x8_store.v64f32.p1f32",
    "air.simdgroup_matrix_8x8_init_diag.v64f32.f32",
    "air.simdgroup_matrix_8x8_init_filled.v64f32.f32",
    "air.simdgroup_matrix_8x8_multiply_accumulate.v64f32.v64f32.v64f32.v64f32",
    "air.simdgroup_matrix_8x8_load.v64f16.p1f16",
    "air.simdgroup_matrix_8x8_multiply_accumulate.v64f32.v64f16.v64f16.v64f32",
    "air.simdgroup_matrix_8x8_load.v64bf16.p1bf16",
    "air.simdgroup_matrix_8x8_init_diag.v64bf16.bf16",
    "air.simdgroup_matrix_8x8_multiply_accumulate.v64f32.v64bf16.v64bf16.v64f32",
]


def build_probe(tmp):
    """Compile probe MSL to .air + .metallib; return (air_text, metallib)."""
    src = Path(tmp) / "sg_probe.metal"
    src.write_text(PROBE_MSL)
    air = Path(tmp) / "sg_probe.air"
    subprocess.run(["xcrun", "-sdk", "iphoneos", "metal", "-std=metal3.1",
                    "-c", str(src), "-o", str(air)],
                   check=True, capture_output=True, text=True)
    dump = subprocess.run(["xcrun", "-sdk", "iphoneos", "metal-objdump",
                           "--disassemble", str(air)],
                          check=True, capture_output=True, text=True).stdout
    lib = Path(tmp) / "sg_probe.metallib"
    subprocess.run(["xcrun", "-sdk", "iphoneos", "metallib", str(air),
                    "-o", str(lib)], check=True, capture_output=True, text=True)
    return dump, lib


@unittest.skipUnless(shutil.which("xcrun"), "requires Xcode metal toolchain")
class MslProbe(unittest.TestCase):
    def test_air_intrinsic_names(self):
        with tempfile.TemporaryDirectory() as tmp:
            dump, _ = build_probe(tmp)
            for name in EXPECTED_INTRINSICS:
                self.assertIn(name, dump, f"missing AIR intrinsic {name}")


# --------------------------------------------------------------------------
# Layer 3: real compiler NIR check (needs plj110nm_compile + Xcode)
# --------------------------------------------------------------------------

class NirCheck(unittest.TestCase):
    def test_cmat_muladd_pan_emitted(self):
        tool = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None
        if not tool or not shutil.which("xcrun"):
            self.skipTest("needs plj110nm_compile path argv[1] and Xcode metal")
        with tempfile.TemporaryDirectory() as tmp:
            _, lib = build_probe(tmp)
            total = 0
            for kernel in ("sg_f32", "sg_f16", "sg_bf16"):
                nir = Path(tmp) / (kernel + ".nir")
                out = subprocess.run(
                    [tool, "--nir", str(nir), "-o", str(Path(tmp) / (kernel + ".bin")),
                     str(lib), kernel],
                    capture_output=True, text=True)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                self.assertIn("subgroup_size 16\n", out.stdout)
                # Frontend NIR only; the dump repeats it after Panfrost
                # preprocessing.  4 multiply_accumulate calls in the probe
                # x 8 MMULs each = 32 across the three kernels.
                frontend = nir.read_text().split("// ---- NIR handed to Panfrost")[0]
                total += frontend.count("cmat_muladd_pan")
            self.assertEqual(total, 32)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + [a for a in sys.argv[1:]
                                        if a.startswith("-")], verbosity=2)
