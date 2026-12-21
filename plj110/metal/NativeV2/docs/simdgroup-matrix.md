# simdgroup_matrix 8x8 on Mali v14 (MMUL)

Status: lowered in `air_to_nir.cpp` (`is_matrix_type()` fragment contract +
dispatch in `lower_intrinsic_call`), host layout simulation and MSL/AIR
probe in `cpp/tests/test_simdgroup_matrix.py`. **Not yet device-verified.**
Compiler revision tag: `+sgmat-mmul`.

## Hardware facts (from `.local` Mesa/PanVK, arch 14 target)

- Subgroup = 16 lanes (`pan_subgroup_size(arch >= 9) == 16`).
- Valhall **MMUL** (ISA.xml group MMUL, FMA unit, arch >= 11 in PanVK's
  `KHR_cooperative_matrix` gate; this target is arch 14) is a 4x4
  cooperative multiply-accumulate over a 4x4 lane grid: lane
  `(g0 = lane/4, g1 = lane%4)` supplies `A[g0][g1]`, `B[g0][g1]` and holds
  `C[g0][g1]`. Destination register must differ from A/B operands
  (register allocator enforces, `bi_ra.c`).
- Variants: `MMUL.f32` (4x4x4), `MMUL.v2f16` (operand register packs two
  adjacent columns: `A[r][2j..2j+1]` at lane `4r+j`, same packing for B
  along its columns; accumulator f32), `MMUL.v4s8/v4u8` (4x16x16, i32
  accumulator). No bf16 variant. Layout evidence:
  `panvk_nir_lower_cooperative_matrix.c`, `bifrost_compile.c`
  (`nir_intrinsic_cmat_muladd_pan`), advertised configs in
  `panvk_physical_device.c` (f32 4x4x4, f16 4x8x8, s8/u8 4x16x16).
- MSL has no int8 `simdgroup_matrix` element type, so the v4s8/v4u8 MMUL
  (1024 MAC/instr) is unreachable from Metal shaders today.

## AIR surface (verified by compiling probe MSL, metal 32023.35)

`air.simdgroup_matrix_8x8_{load,store,multiply_accumulate,init_diag,
init_filled}` with `<64 x T>` values, T in {f32, f16, bf16}:

- `load(ptr, i64 stride_elems, <2 x i64> origin, i1 transpose) -> v64`
- `store(v64, ptr, stride, origin, transpose)`
- `multiply_accumulate(a, b, c) -> d` (mixed element kinds allowed)
- `init_diag(scalar)` — the `simdgroup_matrix<T,8,8>(scalar)` constructor
- `init_filled(scalar)` — `make_filled_simdgroup_matrix`

Origin is `(x = column, y = row)` in elements. Transpose is implemented
as `M[r][c] = S[origin.y + c][origin.x + r]` (origin in stored-array
coordinates, r/c swapped within the tile) — **assumption to verify on
device** against an Apple reference.

## Fragment layout

The `<64 x T>` AIR value is held as a NIR vec4 fragment: component
`p = 2*br + bc` of lane `(g0, g1)` holds `M[4*br + g0][4*bc + g1]`
(2x2 grid of 4x4 MMUL tiles). Consequences:

- One 8x8x8 multiply-accumulate = **8 MMULs**, f32/bf16 operands already
  in the right lane (zero shuffles). f16x f16 packs v2f16 operands with
  CLPER shuffles (`read_invocation`), packed operands reused across the
  two tiles on the other axis. Every other kind combination (bf16 held
  as exact f32, mixed A/B kinds) converts to f32 and uses `MMUL.f32`,
  converting the result back with a single final rounding.
- Load/store = 4 scalar accesses per lane at the fragment addresses
  (device or threadgroup memory, via the generic `lower_load/lower_store`
  pointer machinery, so argument-buffer/global-address pointers work).
- `thread_elements()[idx]` extract/insert use whole-matrix element
  semantics (`idx = row*8 + col`, cross-lane read / owner-lane select).
  This is self-consistent at the AIR level but is **not** Apple's
  per-thread fragment coordinate layout; kernels hard-coding Apple
  fragment coordinates (some llama.cpp bias paths) will not match.
  Load/multiply/store kernels (MPS/MLX style) are exact.
- Generic load/store of a matrix value (local array/struct spill) stores
  the 4 fragment components contiguously; constant matrices, undef,
  zero, phi temp vars and shufflevector are handled on the fragment.
- Scalar/vector bf16 arithmetic stays fail-closed; bf16 only exists
  inside matrix fragments (held as f32). bf16 scalar constants
  materialise as raw i16 bits so `simdgroup_matrix<bfloat,8,8>(0)`
  accumulator init compiles.

## Performance quantification (instruction counts, not measured clocks)

Per 8x8x8 multiply-accumulate (512 MAC):

| path | instr / subgroup | notes |
|---|---|---|
| MMUL.f32 (f32 or bf16 operands) | 8 MMUL | operands in-lane |
| MMUL.v2f16 (f16x f16) | 8 MMUL + 16 CLPER + 8 pack | pack amortises with operand reuse across accumulator tiles (4x4 acc grid: ~6/muladd) |
| cooperative scalar FMA f32 (for comparison) | 32 FMA + ~16 broadcast shuffles | per-lane fragment arithmetic |
| cooperative scalar FMA v2f16 | 16 FMA + ~16 shuffles | |

MMUL sits on the FMA unit; `.local` has no MMUL latency/throughput table,
so the peak-rate claim is conditional: *if* MMUL issues at the FMA rate,
f32 peak is 64 MAC/instr/subgroup vs 16 for scalar FMA (4x), and the
issue-slot count per muladd drops ~6x vs a shuffle+FMA lowering. Loads
are 4 scalar loads/lane/matrix (16 B f32, 8 B f16/bf16 per lane);
fragment register cost is 4 regs per matrix. Device clocks must confirm
the issue-rate assumption before quoting GFLOPS.

## Gaps / follow-ups

1. **Device verification pending.** Acceptance: probe GEMM (f32, f16,
   bf16, transposed load, non-zero origin) vs CPU reference on device,
   MMUL opcodes present in the Valhall disassembly.
2. `supportsSIMDGroup` and the other SIMD/quad answers now return YES in
   the ObjC frontend (`PLJ110NativeMetalV2.mm`, integrator flip after the
   subgroup lowering landed); device verification (1) is still pending, and
   MPS/CoreML may now take matrix paths that must be watched on device.
3. `threads_per_simdgroup` reports 16 (hardware), not Apple's 32.
   Kernels assuming 32-wide simdgroups need adaptation; dispatch
   threadgroups should be a multiple of 16 so subgroups are full —
   partial subgroups would compute wrong tiles silently.
4. Transpose+origin semantics (above) and extract/insert divergence
   need an explicit decision recorded after device tests.
5. int8 MMUL is unreachable from MSL; quantized ML paths would need a
   private intrinsic surface, out of scope here.
