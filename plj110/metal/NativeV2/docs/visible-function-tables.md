# Visible function tables / function pointers

Status: implemented in compute and vertex/fragment stages; tile stages refuse.
Intersection function tables refuse (no ray tracing: no acceleration structures,
no intersector lowering), and `supportsRaytracing` stays NO.

## Model

Metal semantics, not compile-time slot binding:

- `MTLLinkedFunctions` (functions + privateFunctions + binaryFunctions + groups,
  flattened) declares the dispatch universe at pipeline creation. Every target is
  inlined into a dispatch chain in the shader.
- Each visible function has a deterministic 64-bit id
  (`cpp/include/plj110nm_function_id.h`): hash of exported name, metallib entry,
  metallib bytes and function-constant specialization, bit 63 set, 0 = empty.
  `MTLFunctionHandle.gpuResourceID` is that id; the compiler stamps the same id on
  each linked target.
- `MTLVisibleFunctionTable` entries are those ids in a shared buffer.
  `air.get_function_pointer_visible_function_table` loads the id from the table
  buffer at dispatch time (direct `[[buffer(N)]]` tables via the bound FAU
  address, argument-buffer tables via the stored table VA), and the call compares
  it against the universe ids. Reordering/rewriting entries between dispatches
  works without recompiling. An empty slot or an id outside the universe yields a
  defined zero result.
- A direct function pointer loaded from a buffer/argument buffer (the handle
  gpuResourceID) dispatches the same way.
- `newCompute/RenderPipelineStateWithAdditionalBinaryFunctions:` recompiles with
  the wider universe (descriptor retained on the pipeline state).
- The legacy compile-time-bound table (`NmAirVisibleFunctionTable` in the C ABI,
  slot-index dispatch) still works for existing callers/tests.

## Quantified host evidence (2026-12-21)

MSL fixture (blend_add/blend_mul `[[visible]]`, table call in kernel, argument
buffer and fragment) compiled with `xcrun metal`:

- Before: 3/3 entries refused `unbound visible_function_table` even with linked
  functions supplied.
- After: 3/3 compile (384/256/256 B Mali binaries); NIR shows `load_global` of the
  entry plus `ieq` against both function ids; Valhall disasm shows the 64-bit
  load and per-id compare/select. Select/phi, constant-index and loop table calls
  also compile with the runtime load.
- `cpp/tests/test_visible_function_table.cpp` covers the above plus id contract,
  no-universe refusal and the bound-table path; wired into `cpp/Makefile` and
  `tools/run_host_checks.sh`.

Not yet device-verified: table buffer binding through the render/compute
encoders and CPU-write visibility of `setFunction` need a flashed candidate.
