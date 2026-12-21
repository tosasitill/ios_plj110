# NativeMetal V2 (Mali v14) shader binding model

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

Contract between the compiler (`cpp/`, AIR -> NIR -> Panfrost v14 binary) and the command emitter
(`rust/plj110nm-plan`, CSF + Mali descriptors). The compiler's reflection reports every location below;
the emitter never hardcodes them beyond this contract.

GPU: MT6993 Mali, gpu_id 0xe8800010, Panfrost arch 14 (Valhall family, CSF).

## Resources

| Metal | Mali v14 location |
|---|---|
| `[[buffer(b)]]`, b = 0..30 (device / constant / argument buffer) | 64-bit GPU address in the push-uniform (FAU) area, byte offset `8*b`; shaders use global loads/stores |
| buffer lengths (bounds, `get_buffer_size` style needs) | u32 at FAU byte offset `256 + 4*b` |
| `[[texture(t)]]`, t = 0..127 | Shader resource table TEXTURE, entry t (Valhall texture descriptor) |
| `[[sampler(s)]]`, s = 0..15 | Shader resource table SAMPLER, entry s (Valhall sampler descriptor) |
| inline `constexpr sampler` k | SAMPLER table entry `16 + k`; the compiler reflects the decoded state so the emitter fills it |
| argument buffer field `[[id(f)]]` of buffer b | Tier 2: read through the buffer address (GPU-side layout); buffer fields are 64-bit GPU addresses, texture/sampler fields are MTLResourceIDs (descriptor-heap slots) the shader indexes into the device-global heaps bound as SRT tables 3 (TEXTURE heap, 4096 entries) / 4 (SAMPLER heap, 2048 entries) in every SRT, beside the per-draw direct tables 1/2 |
| `[[color(i)]]` framebuffer fetch | tile-buffer read of render target i (Mali native); reflected per shader |
| LD_VAR fragment inputs (generic varyings) | Shader resource table entry 0: ATTRIBUTE descriptors (32 bytes each, index = Metal VAR index), bound per draw; see `emitter.md` |

Table numbering (which resource table index is TEXTURE / SAMPLER) is chosen by the compiler port
and reported in the reflection (`texture_table`, `sampler_table`).

## Stage inputs

- Vertex `[[stage_in]]`: vertex pulling. The compile request carries the MTLVertexDescriptor
  (attribute format/offset/buffer index, layout stride/step function/step rate); the shader loads
  from the bound buffer addresses. One binary per (function, vertex descriptor) key.
- System values (vertex_id, instance_id, base_vertex, base_instance, threadgroup / grid sizes, ...):
  Panfrost's own sysval handling where it exists; anything the driver must supply lives in the FAU
  area at byte offset 512 and up, reported in the reflection.

## Outputs

- Fragment `[[color(i)]]`: Panfrost fragment output lowering against the render target formats in
  the compile request (attachment formats are part of the cache key).
- Depth / stencil / sample mask outputs: reflected flags.

## Cache key (Format-v3 disk cache, NMAIRPK1 seed packs)

compiler revision + shader bitcode hash + function-constant values hash + attachment formats + sample
count + vertex descriptor hash + linked-function hash.
