# NativeMetal Apple3–Apple9 能力清单审计（2026-12-21）

> 范围：只审计、不改代码。逐项对照 Apple 官方 Metal Feature Set Tables
> （2026-10-23 版，developer.apple.com/metal/metal-feature-set-tables.pdf）
> 中 Apple3–Apple9 各代新增功能与当前 NativeV2 实现/能力报告，
> 给出日志撞到优先级与能力报告升级条件。
> 基线：Mac `~/ios_plj110` HEAD `f62f8517` + 当日未提交工作区（多线并行中，
> 本文引用行号以审计时工作区为准，integrator 落码后行号会漂移）。
> 状态口径沿用项目三级：真机成立 / 落码未验 / 未通；本文另用
> 「部分」「拒绝（honest-no）」「未见」描述代码面，**落码≠真机修好**。

## 0. 结论先行

1. **当前能力报告是 Apple2**：`supportsFamily:` 只对 Common1/Apple1/Apple2
   返回 YES，Apple3+ 全 NO
   （`objc/PLJ110NativeMetalV2.mm:788-803`）。这是刻意的：MPSCore
   `MPSDevice::GetMPSDevice` 只接受 Apple2..Apple8，报 Apple2 是为了让
   MPS 在 iOS 上拿到设备；Apple2 不引入 tile shaders/imageblocks/
   raster order groups（Apple4+），所以当时不算过度承诺。
2. **实现面早已越过 Apple2、但没有一整代是齐的**：argument buffers
   Tier 2（Apple6）、BC 压缩（Apple9）、1024 线程/threadgroup、
   32 KiB threadgroup memory、128 纹理槽（Apple4/Apple6 级上限）、
   SIMD/quad 归约与 shuffle 的 AIR lowering（Apple4/6/7）、
   barycentric/primitive_id lowering（Apple7）、residency set
   （Apple6）、binary archive 本体（Apple3）等都已落码；
   但每一代都至少缺 2–5 项硬功能（见 §3），**现在把 supportsFamily
   提到任何一代都是过度承诺**。
3. **报告与实现多处不一致，两个方向都有**（§4）：一类是实现已有、
   报告说 NO（SIMD/quad、barycentric、programmable blending 的
   framebuffer fetch、binary archives、memoryless、YCbCr 转换路径）——
   调用方查到 NO 会走降级甚至放弃，功能白做；另一类是报告已超
   Apple2 名义（Tier2/BC/上限值），与 family 答案自相矛盾，
   框架若交叉校验会得出不可预测结论。
4. **日志真正撞到的只有少数几项**（§5）：tile/imageblock
   （VCPRender/relight，相机断言，P0）、stitched libraries
   （Maps 5 次 refused，P1）；mesh/ray/tessellation/ICB 等目前是
   「管线创建 refuse」但无系统路径依赖的实证，属 P2/P3。
   改能力报告救不了 P0——cameracaptured 无回退，报 YES 只会让它
   更放心地建管线然后在 encode/编译处失败（见
   `docs/tile-shading-imageblock.md`）。
5. **升级路径建议**：不追求整代跳升，先把「已实现且真机验过」的
   单项 `supports*` 逐个翻 YES（Metal 本就允许逐项查询），
   family 保持 Apple2；整代升级的门槛清单见 §6，
   最近的可达目标是 Apple3，但卡在 tessellation 与 ICB 两项大工程，
   在系统路径没有真实需求前不建议为凑代数投入。

## 1. 当前能力报告快照

出处：`objc/PLJ110NativeMetalV2.mm`（device 类由
`PLJ110NMV2DeviceMethods` 方法表动态拼装，base `_MTLDevice`；
未实现 selector 走 forwarding 并打 `unimplemented class=...` 日志）。

| 查询 | 当前答案 | 行号 | 名义代际 |
|---|---|---|---|
| supportsFamily | Common1/Apple1/Apple2 = YES，其余 NO | 788 | Apple2 |
| supportsFeatureSet 等三入口 | 由 supportsFamily 映射（families 表只到 Apple5） | 750-759 | ≤Apple2 实际 YES |
| featureProfile | 0（中性，无 Apple GPU profile）+ 探针日志 | 760-764 | — |
| argumentBuffersSupport | **Tier2** | 728 | Apple6 |
| supportsArgumentBuffers / supportsResourceHeaps | YES / YES | 778-779 | Apple2 |
| readWriteTextureSupport | **TierNone** | 727 | <Apple4 |
| supportsRaytracing / FromRender / PrimitiveMotionBlur | NO | 731-733 | Apple6/9 |
| supportsFunctionPointers / FromRender | NO | 734-735 | Apple6 |
| areRasterOrderGroupsSupported / supportsRasterOrderGroups | NO | 736, 880 | Apple4 |
| supportsShaderBarycentricCoordinates / areBarycentricCoordsSupported | NO | 737-738 | Apple7 |
| supportsDynamicLibraries / supportsRenderDynamicLibraries | NO | 739-740 | Apple6 |
| supportsVertexAmplificationCount: / supportsVertexAmplification | 仅 1 / NO | 741, 911 | Apple6 |
| sparseTileSizeInBytes | 0 | 742 | Apple6 |
| counterSets / supportsCounterSampling | 空 / NO | 743-744 | — |
| supportsSampleCount | 1/2/4 | 767 | Apple2–9 均为 4 |
| isFramebufferReadSupported | NO | 768 | Apple2（programmable blending） |
| isASTCPixelFormatsSupported / supportsASTCTextureCompression | YES / YES | 772-776, 897 | Apple2 |
| supportsBCTextureCompression / isBCTextureCompressionSupported | **YES** | 895-896 | Apple9 |
| isDepth24Stencil8PixelFormatSupported | NO | 726, 777 | —（格式表有行，见 §3.7 注） |
| supportsNativeHardwareFP16 | YES | 877 | Apple2+ |
| supportsTileShaders / supportsImageBlocks | NO / NO | 878-879 | Apple4 |
| supportsProgrammableBlending | NO | 881 | Apple2 |
| supportsSIMDGroup / ShufflesAndBroadcast / Reduction | NO | 882-884 | Apple6/7 |
| supportsQuadGroup / ShufflesAndBroadcast / Reduction | NO | 885-887 | Apple4/7 |
| supportsMeshShaders | NO | 888 | Apple7 |
| supportsYCBCRFormats / 12 / Packed12 | NO | 889-891 | 私有格式面 |
| supportsMemorylessRenderTargets | NO（注释：按 private 背衬） | 902 | Apple2 |
| supportsTextureSwizzle / supportsSRGBwrites | YES / YES | 903-904 | Apple2 |
| supports32BitFloatFiltering | YES | 905-906 | — |
| supportsBaseVertexInstanceDrawing | YES | 907 | Apple3 |
| supportsSamplerCompareFunction | YES | 908 | Apple3 |
| supportsBinaryArchives / supportsPipelineLibraries | NO / NO | 909-910 | Apple3 / Metal3 |
| supportsDynamicAttributeStride | NO | 912 | Apple4 |
| supportsSharedTextureHandles / supportsResourceDetachBacking | NO | 913-914 | — |
| supportsBackgroundAppRole | YES | 715 | SPI |
| hasUnifiedMemory / isLowPower / isHeadless | YES / NO / NO | 717, 708-709 | — |

上限值（同文件 915-949 及 `PLJ110NMV2Pipelines.mm:28-31,824-825`）：
maxColorAttachments 8、maxVertex/Fragment/ComputeBuffers 31、
maxVertex/Fragment/ComputeTextures **128**、samplers 16、
maxVertexAttributes 31、maxInterpolants 15 / maxInterpolatedComponents 60、
maxViewportCount **1**、maxTexture 16384（3D 2048）、maxTextureLayers 2048、
maxTextureBufferWidth 1<<26、maxFunctionConstantIndices 65536、
maxVertexAmplificationCount 1、maxPointSize 511、
maxThreadsPerThreadgroup **1024**、maxThreadgroupMemoryLength **32768**、
minConstantBufferAlignmentBytes 16（官方各代为 4，报 16 是保守但合法）、
iosurfaceTextureAlignmentBytes 32。

对照官方上限表：纹理槽 128 是 Apple6 级（Apple2/3 为 31、Apple4/5 为 96）；
1024 线程与 32 KiB 是 Apple4 级（Apple2/3 为 512 / 16 KiB）；
interpolant 组件 60 是 Apple2/3 级（Apple4+ 为 124）；
viewport 1 是 Apple2–4 级（Apple5+ 为 16）；
纹理边长 16384 是 Apple3 级（Apple2 为 8192）。
即上限面本身就是跨代拼盘，family 答案 Apple2 与之并不自洽（§4.2）。

## 2. 状态图例

- **已实现**：代码路径完整存在（不保证真机验过，注明证据等级）。
- **部分**：有 lowering/holder/降级路径，语义不完整或未接线。
- **拒绝**：显式 honest-no（encoder refuse / PSO error / 能力 NO），
  失败可观测、不伪造。
- **未见**：审计范围内无代码痕迹（可能走 base 类默认 0/NO，
  或 forwarding 打 unimplemented 日志）。
- **报告**列：能力查询当前答案与实现是否一致。

## 3. 逐代清单（官方新增 → 当前状态）

官方表按「该功能起始代」归组；高代包含低代全部功能。
芯片对应：Apple3=A9/A10，Apple4=A11，Apple5=A12，Apple6=A13，
Apple7=A14/M1，Apple8=A15/A16/M2，Apple9=A17Pro/A18/M3/M4。

### 3.1 Apple3（A9/A10）新增

| 功能 | 当前状态 | 证据 / 说明 | 报告 |
|---|---|---|---|
| Compressed volume texture formats | 部分 | 格式表由 Mesa pan_format 生成（`rust/plj110nm-plan/src/formats.rs`），ASTC/ETC2/BC 有硬件行；3D 压缩纹理未单独验 | 无单项查询 |
| Extended range pixel formats | 部分 | RGBA32Float 等格式行存在；`supports32BitFloatFiltering=YES`；无 extendedRange 专项痕迹 | — |
| MSAA depth resolve | 部分 | resolveTexture 路径存在（`PLJ110NMV2Encoders.mm:736-775`）；depth resolve filter min/max 拒绝（:776） | — |
| Array of textures (read) | 部分 | 2DArray/CubeArray 类型与 slice 计数存在（`PLJ110NMV2Resources.mm:307`）；shader 侧 texture array 参数未单独审计 | — |
| Array of samplers | 未见专项 | sampler 槽 16；AIR sampler array 未核 | — |
| Sampler comparison functions | 已实现（落码） | `supportsSamplerCompareFunction=YES`；`PLJ110NMV2States.mm:228` compare 写入描述符 | 一致 YES |
| Counting occlusion query | 部分 | planner 有 counting 模式（`rust/.../draw.rs:125-130`），boolean 模式拒绝；visibility buffer 真机未验 | — |
| Base vertex/instance drawing | 已实现（落码） | `supportsBaseVertexInstanceDrawing=YES`；AIR BaseVertex（`air_to_nir.cpp:1887`）；encoder 有 baseVertex 入口（`PLJ110NMV2Encoders.mm:1167`，但 :1181 有一处传 0 的转发需核） | 一致 YES |
| Combined MSAA store+resolve | 部分 | storeAction/resolve 均记录（:744,736）；组合语义未单独验 | — |
| Memory barriers | 已实现（落码） | render/compute memoryBarrier 与 textureBarrier 均落到 planner barrier（:1212-1216,1450-1451）；官方注：fragment/tile stage 与 renderTargets scope 本就不支持 | — |
| ICB memory barriers (compute) | 拒绝 | ICB 本体不支持（见下） | — |
| **Tessellation** | **拒绝** | encoder 全套 refuse（:1236-1247）；per-patch step function 编译拒绝（`mali_nir_passes.c:525`）；maxTessellationFactor 无 | 一致（无查询，靠失败） |
| Read/write buffers in functions | 已实现 | compute/storage buffer 为主路径（真机在用） | — |
| Indirect draw/dispatch arguments | 已实现（落码） | drawPrimitives:indirectBuffer:（:1187）、dispatchThreadgroupsWithIndirectBuffer:（:1440）、planner indirect 参数解析（`emit_draw.rs:199`） | — |
| **Indirect command buffers (render+compute)** | **拒绝** | argument encoder 注释明示无 ICB（`PLJ110NMV2ArgumentEncoder.mm:395-397`）；`supportsGFX/CMPIndirectCommandBuffers` 据此回答 | 一致 NO |
| 64-bit integer math | 部分 | AIR i64 类型存在与否未专项核；无 int64 lowering 实证，记未验 | — |
| Binary archives | **部分（本体已实现）** | `PLJ110NMV2BinaryArchive` 真实存在、compiler 先查 archive（`PLJ110NMV2Compiler.mm:338-359`）；reconciliation 表 17/17 implemented | **报告 NO，不一致** |
| MetalFX spatial upscaling | 未见 | 无痕迹；属框架层，依赖 MPS/私有管线 | — |

Apple3 缺口小结：**tessellation、ICB 两项大工程** + binary archive
报告翻转 + 若干未验项。没有这两项，不能诚实报 Apple3。

### 3.2 Apple4（A11）新增

| 功能 | 当前状态 | 证据 / 说明 | 报告 |
|---|---|---|---|
| Cube map texture arrays | 部分 | CubeArray 类型/slice/blit 计数存在（`PLJ110NMV2Encoders.mm:1579-1580`）；shader 采样未验 | — |
| Read/write textures in functions | 部分 | storage image bind 位与 imageStore meta 路径存在（`formats.rs:30`、`mali_meta.c:221`）；但 readWriteTextureSupport=TierNone，Tier1 语义（同纹理读写）未承诺 | **报告 TierNone，偏保守** |
| Read/write cube map textures | 未见 | — | — |
| **Imageblocks** | **部分** | compute imageblock 延迟变体已落码（PSO defer、setImageblockWidth:height: 存尺寸、首次 dispatch 按 WxH 编译变体，`PLJ110NMV2Encoders.mm:1375-1415`；AIR intrinsic 清单见 tile 文档）；render-pass tile dispatch 仍 refuse（缺 attachment seed/writeback）；fragment [[imageblock_data]] own-pixel 形式部分支持、非 own-pixel 拒绝 | 报告 NO（与 render 侧一致，与 compute 侧不一致） |
| **Tile shaders** | **拒绝** | setTile*/dispatchThreadsPerTile 全 refuse（:1248-1264）；tile PSO maxTotalThreadsPerThreadgroup=0（`PLJ110NMV2Pipelines.mm:277`） | 一致 NO |
| Imageblock sample coverage control | 拒绝 | coverage intrinsic fail-closed 并打印名字（tile 文档） | — |
| Post-depth coverage | 未见 | 无痕迹 | — |
| Quad-scoped permute | 部分 | AIR quad shuffle/broadcast lowering 存在（`air_to_nir.cpp:6633+`）；真机未验 | 报告 NO，不一致 |
| **Raster order groups** | **拒绝** | 两查询均 NO；无实现痕迹 | 一致 NO |
| Nonuniform threadgroup size | 未见 | dispatchThreads（非 threadgroup 倍数）语义未核；encoder 有 threadsPerThreadgroup 上限校验（:1415） | — |
| Dynamic stride for attribute buffers | 拒绝（报告） | supportsDynamicAttributeStride=NO；实现面未见 | 一致 NO |
| Relaxed math | 部分 | 编译器 fast-math 标志面未专项审计 | — |
| 上限跃升：1024 线程 / 32 KiB TG mem / 96 纹理槽 / 124 interpolant 组件 / tessellation factor 16 | 部分 | 线程与 TG mem 已达（1024/32768）；纹理槽 128 超过；interpolant 仍 60；tessellation 无 | 拼盘（§1） |

Apple4 缺口小结：**tile shaders、raster order groups** 为硬缺口；
imageblock 只通 compute 半边。这正是当前相机日志撞到的代际。

### 3.3 Apple5（A12）新增

| 功能 | 当前状态 | 证据 / 说明 | 报告 |
|---|---|---|---|
| Layered rendering | 部分 | AIR viewport/layer index 解析存在（`air_metadata.cpp:292`、vs_layer_regid 缓存键）；renderTargetArrayIndex 写入未见，maxViewportCount=1 | — |
| Multiple viewports | 拒绝（上限） | maxViewportCount=1；注释「只有 viewport 0 可寻址，写 [[viewport_array_index]] 的 shader 被编译器拒绝」（`PLJ110NMV2Encoders.mm:993`） | 一致（上限 1） |
| Stencil feedback / stencil resolve | 未见 | 无 stencilResolve 痕迹 | — |
| Nonsquare tile dispatch | 拒绝 | 随 tile shaders 一并 refuse；supportsNonSquareTileShaders 无实现（走默认） | 一致 NO |
| Indirect tessellation arguments / tessellation in ICB | 拒绝 | tessellation 与 ICB 均无 | — |
| MTLAttributeFormat floatRGB9E5 / floatRG11B10 | 部分 | 格式表生成自 Mesa，顶点属性格式行未专项核 | — |
| MetalFX frame interpolation | 未见 | — | — |
| 上限：tessellation factor 64、viewport 16 | 未达 | 见上 | — |

Apple5 缺口小结：layered/multiple viewports、stencil feedback/resolve
全缺；且继承 Apple3/4 全部缺口。

### 3.4 Apple6（A13）新增

| 功能 | 当前状态 | 证据 / 说明 | 报告 |
|---|---|---|---|
| Array of textures (write) | 部分 | storage image 存在；texture array 写未验 | — |
| Argument buffers tier 2 | **已实现（落码，真机在用）** | GPU 地址布局 + 描述符堆 resource ID（`PLJ110NMV2ArgumentEncoder.mm` 全文件）；tccd argument buffer 拒收已清零（NOTES 12/19 实测） | **报告 Tier2，一致；但与 family=Apple2 矛盾** |
| Quad-scoped ballot | 部分 | AIR ballot lowering 存在（`air_to_nir.cpp:6790-6815`，simd_ballot 为主，quad 形式未单独核） | 报告 NO |
| SIMD-scoped permute | 部分 | simd_shuffle/shuffle_and_fill_down lowering（:6693-6700） | 报告 NO |
| Sparse textures | **拒绝** | sparseTileSizeInBytes=0；无 sparse 实现（grep 命中均为无关 sparse 槽位） | 一致 NO |
| Variable rasterization rate | **拒绝** | rasterizationRateMap 非空即 refuse（`PLJ110NMV2Encoders.mm:801`） | 一致 |
| Vertex amplification | **拒绝** | count>1 refuse（:1094）；PSO maxVertexAmplificationCount>1 报错（`PLJ110NMV2Pipelines.mm:405`） | 一致 NO |
| Render/compute dynamic libraries | **部分（holder）** | MTLDynamicLibrary holder 存在（存 library/install name、serialize 写 metallib），newDynamicLibrary: 返回 honest error（`PLJ110NMV2FunctionTables.mm:13-15,126-154`）；compiler 不链接动态库 | 一致 NO |
| Ray tracing (compute/render) | **拒绝** | supportsRaytracing=NO；acceleration structure encoder refuse；argument buffer 内 AS/IFT refuse（`PLJ110NMV2ArgumentEncoder.mm:417-418`）。硬件 RTU 映射另见 `docs/ray-tracing-rtu.md`（他线，结论：硅支持、软件未接、BVH 格式不在开源源码） | 一致 NO |
| Function pointers (compute/render) | **部分** | visible function table holder + linked functions 编译面存在（`air_cache.cpp:147,195,585`；VFT reconciliation 26/28）；render 侧 setVertex/FragmentVisibleFunctionTable refuse（`PLJ110NMV2Encoders.mm:1294-1297`）；注释明示「无 shader 经表调用」 | 一致 NO |
| Texture atomics | 部分 | AIR atomic lowering 存在（`air_to_nir.cpp:4423+` map_atomic_op，含 fp）；texture atomic 专项未验 | — |
| bfloat 数据类型 | 部分 | AIR BFloat16 类型与 function-constant 识别存在（`air_module.hpp:15`、`air_to_nir.cpp:1234`）；运算 lowering 未验 | — |
| Global built-ins/bindings、shader 内存一致性 | 部分 | Tier2 全局地址路径即此面；一致性语义未专项验 | — |
| Per-pipeline shader validation、shader logging | 拒绝/未见 | logs 返回 nil（`PLJ110NativeMetalV2.mm:419`，注释待 Phase 3 编译器） | — |
| Residency sets | **已实现（落码）** | MTLResidencySet 真实集合语义（`PLJ110NMV2Resources.mm:982+`，reconciliation 22/24）；encoder useHeap/useResource 在用 | 无单项查询 |
| 上限：argument buffer 内 buffer 无限/texture 1M/sampler 128、纹理槽 128、visibility offset 256K | 部分 | 纹理槽 128 已达；argument buffer 内上限未核 | — |

Apple6 缺口小结：sparse、VRR、vertex amplification、ray tracing
四项硬缺口；dynamic libraries/function pointers 半成品。

### 3.5 Apple7（A14/M1）新增（Metal 3 起点代）

| 功能 | 当前状态 | 证据 / 说明 | 报告 |
|---|---|---|---|
| Border color | 部分 | sampler borderColor 写入描述符（`PLJ110NMV2States.mm:227`、`desc.rs:39`）；Mali sampler 侧是否真生效未验 | — |
| Layered rendering to MSAA | 未见 | layered 本体未通（Apple5） | — |
| Quad/SIMD-scoped reduction | 部分 | simd_/quad_ sum/product/min/max/and/or/xor lowering 齐（`air_to_nir.cpp:6642-6649`） | 报告 NO，不一致 |
| SIMD-scoped matrix multiply | 未见 | simdgroup matrix intrinsic 未核到 | — |
| Primitive ID | 部分 | AIR primitive_id → NIR VARYING_SLOT_PRIMITIVE_ID（`air_to_nir.cpp:1950-1963`）；反射标志位存在（`pan_pipeline.cpp:699`） | — |
| Barycentric coordinates | 部分 | load_barycentric pixel/sample/centroid lowering 存在（:1910-2184） | **报告 NO，不一致** |
| Floating-point atomics | 部分 | map_atomic_op 含 is_fp 分支（fadd 等）；真机未验 | — |
| Mesh shading | **拒绝** | object/mesh encoder 全 refuse（:1265-1293）；PSO 阶段 honest-unsupported（`pan_pipeline.cpp:388`） | 一致 NO |
| MetalFX temporal upscaling | 未见 | — | — |
| Fragment visibility count accumulation | 部分 | counting occlusion 同源（Apple3 行） | — |
| Acquire/release atomics、generic address space、2x1/1x2 block reads、clamp-to-edge reads、integer coordinate offsets | 未见专项 | Tier2 全局地址部分覆盖 generic address；其余未核 | — |
| Argument tables / command allocators / command barriers / tensors / ML encoding 等 Metal 4 面 | 未见 | 属 Metal 4 编程模型（Apple7 起）；当前前端为 Metal 3 面，MTL4 类未见 | — |
| Texture view pools、color attachment mapping | 未见 | — | — |
| 上限：implicit imageblock 128 B/px、vertex amplification 8、mesh grid 1024 | 未达 | imageblock 仅 compute scratch；amplification 1；mesh 无 | — |

Apple7 缺口小结：mesh shading 硬缺口；reduction/barycentric/
primitive_id 已落码但报告压着 NO，是最容易先翻的单项（§6.1）。

### 3.6 Apple8（A15/A16/M2）新增

| 功能 | 当前状态 | 证据 / 说明 | 报告 |
|---|---|---|---|
| Sparse depth/stencil textures | 拒绝 | sparse 本体无（Apple6） | 一致 NO |
| Lossy texture compression | 未见 | 无痕迹 | — |
| SIMD shift and fill | 部分 | simd_shuffle_and_fill_down lowering 存在（`air_to_nir.cpp:6700`）；与官方 shift-and-fill 是否同义未核 | 报告 NO |
| Query texture LOD | 未见 | supportsQueryTextureLOD 无实现（走默认 NO）；AIR lod query 未核 | 一致 NO（默认） |
| Placement sparse buffers/textures (Metal 4) | 拒绝 | 同 sparse | — |
| 64-bit atomics min/max（macOS 限定注） | 未见 | iOS 面不适用全集 | — |

Apple8 缺口小结：新增项几乎全缺，且继承此前全部缺口；
本代无系统路径需求实证。

### 3.7 Apple9（A17Pro/A18/M3/M4）新增

| 功能 | 当前状态 | 证据 / 说明 | 报告 |
|---|---|---|---|
| BC pixel formats | **已实现（采样）** | BC1–BC7 硬件行（clump 48-57，`formats.rs` BC_FIRST/LAST）；sample-only、无 render target；报告 YES 与注释一致 | **报告 YES，一致；但与 family=Apple2 矛盾** |
| Indirect mesh draw arguments / ICB containing mesh draws | 拒绝 | mesh 与 ICB 均无 | — |
| MetalFX denoised upscaling | 未见 | — | — |
| 64-bit atomics（全集） | 未见 | — | — |
| ICB memory barriers (rendering) | 拒绝 | ICB 无 | — |
| Ray tracing 增强（row-major AS、per-component motion、on-chip intersection storage、AS build options、intersection function buffers、address-driven builds） | 拒绝 | RT 本体无（Apple6 行） | 一致 NO |
| 上限：implicit imageblock 256 KB、mesh grid 1,048,575 | 未达 | — | — |

注：Depth24Stencil8 官方各代格式表有行、当前报告 NO 而格式表
（`desc.rs:1176-1185`）有 hw/clump 行与 X24S8 视图处理——
属格式面不一致，建议单独核（可能为保守报告，也可能视图路径未通）。

## 4. 报告与实现不一致清单（优先修报告，不必等整代升级）

### 4.1 实现已有（至少落码）、报告说 NO —— 调用方被误导降级

| 项 | 实现证据 | 报告 | 翻 YES 前还差 |
|---|---|---|---|
| SIMD/quad shuffle+broadcast+reduction | AIR lowering 齐（`air_to_nir.cpp:6633-6815`） | supportsSIMD*/supportsQuad* 全 NO | 真机小核验证（lane 语义、quad 2x2 映射、非均匀控制流）；Mali subgroup 宽度与 Metal simdgroup 32 的对应关系须钉死 |
| Barycentric coordinates | load_barycentric 三形式 lowering | NO | 真机验证 sample/centroid 语义 |
| Programmable blending / framebuffer read | [[color(rt)]] framebuffer fetch = Mali LD_TILE（`air_to_nir.cpp:1987`、`mali_nir_passes.h:64`） | supportsProgrammableBlending=NO、isFramebufferReadSupported=NO | 确认 fetch 覆盖的格式/MSAA/多 RT 范围；QuartzCore/CoreImage 是否因此走慢路径需日志实证 |
| Binary archives | 本体 + compiler 查档路径 | supportsBinaryArchives=NO | archive 序列化/反序列化往返真机验；与 stitched libraries 的关系（§5 P1） |
| Memoryless render targets | 按 private 背衬（功能等价、只是不省内存） | supportsMemorylessRenderTargets=NO | 语义上可报 YES（Apple 允许背衬实现）；确认 load/store action 与 discard 语义不破 |
| YCbCr 格式 | 500/540 双平面转换路径 + 503 444f→RGBA8 已真机清零拒收 | supportsYCBCRFormats=NO | 区分「私有格式能建纹理」与官方 YCbCr 查询语义；12-bit/packed 仍 NO |
| Imageblocks (compute) | 延迟变体落码 | supportsImageBlocks=NO | 真机验 VCPRender/relight 编译与出图（tile 文档判据）；render 侧通之前报 YES 有风险，见 §6.2 |
| Read/write textures | storage image 路径 | TierNone | 定 Tier1 语义边界后报 Tier1 |
| Residency sets | 真实集合语义 | 无查询（类存在即信号） | — |
| Border color | 描述符写入 | 无查询 | 真机验 sampler 实际颜色 |

### 4.2 报告已超 Apple2 名义 —— 与 family 答案矛盾

argumentBuffersSupport=Tier2（Apple6）、supportsBCTextureCompression=YES
（Apple9）、maxFragmentTextures=128（Apple6）、1024 线程/32 KiB
（Apple4）、maxTexture 16384（Apple3）、supportsBaseVertexInstanceDrawing
与 supportsSamplerCompareFunction（Apple3）。
这些单项本身大多属实，问题只在与 supportsFamily=Apple2 并存：
按官方语义，报 Apple2 的设备不应有 Tier2。框架若以 family 为准
会不用 Tier2（功能浪费），若以单项为准则无事；目前真机证据是
后者（argument buffer 在用且拒收清零）。**不要为自洽而把单项
改回 NO**——那会真退化；自洽的解法是 §6 的逐项翻 YES +
最终整代升级，或接受拼盘并在此文档登记。

### 4.3 报告保守但合法

minConstantBufferAlignmentBytes=16（官方 4）、maxInterpolants 15/60、
maxViewportCount=1、supportsSampleCount 上限 4（与 Apple2–9 一致）、
counterSets 空。调用方按这些值规划不会出错，只是可能少用性能。

## 5. 日志撞到优先级

证据来源：NOTES.md「NMV2 缺失 Metal 特性（2026-12-21 按 r2200
日志真实失败排序）」、tile 文档（r2200）、代码注释中登记的历史
崩溃（498/503/545、r2175、r2194 等）。无日志实证的不升优先级。

| 优先级 | 项 | 日志实证 | 后果 | 与能力报告的关系 |
|---|---|---|---|---|
| **P0** | Tile shading render-pass dispatch + imageblock seed/writeback（Apple4） | r2200：cameracaptured 建 VCPRender（30 s）/relightFullsizeInput（65/70 s）管线，relight 断言失败；NOTES 多轮登记 imageblock 编译失败 -8 | 拍照/人像 still 处理失败 | 报告已诚实 NO，调用方无回退；改报告无用，必须真实现或让管线降级成功。compute 半边已落码待真机验 |
| **P1** | Stitched libraries（动态库链接面，Apple6 dynamic libraries 邻域） | r2200 前后：Maps 等 5 次 refused（NOTES 缺失清单第 2）；r2194 地图 173.147–173.207 s 拒绝 5 次 stitched library，未证实关联玻璃/锁屏 | 地图等功能降级或缺图（未定性） | supportsDynamicLibraries=NO 已诚实；需求在链接实现，不在报告 |
| **P1** | YCbCr 私有格式 500/540、503（格式面） | 历史：format=503 拒收 88 次 + XRGB 1898 次（已修清零）；500/540 双平面仍未支持（NOTES r2115 段） | 视频/壁纸路径黑帧或拒收 | supportsYCBCRFormats=NO 与私有格式建纹理是两回事，勿混 |
| **P2** | Mesh/object、ray tracing、tessellation（Apple7/6/3） | 管线创建 refuse（NOTES 清单第 3）；无系统路径依赖实证 | 第三方/游戏内容缺失 | 报告一致 NO；有真实 app 需求再排 |
| **P2** | Rasterization rate maps、counter sample buffers、ICB（Apple6/—/3） | encoder refuse（NOTES 清单第 4） | 性能/调试面缺失 | 同上 |
| **P2** | Function pointers / VFT（render 侧，Apple6） | render 侧 refuse（NOTES 清单第 5） | 同上 | holder 已有，差 render 接线与真调用验证 |
| **P3** | Sparse、VRR、vertex amplification、MetalFX、lossy compression、query LOD、64-bit atomics 等 | 无日志实证 | 无已知后果 | 保持 NO |
| 已解决（勿回退） | MPS 设备接受域 | 历史 545：mediaserverd/AppleCVAPhoto、MobileSlideShow sig6，Photos 黑；报 Apple2 后解决 | — | **supportsFamily 不得低于 Apple2，也不得在无 §6 门槛时高于 Apple2** |
| 已解决（勿回退） | supportsFeatureSet 入口 | 历史 498：backboardd 启动 QuartzCore 问 supportsFeatureSet 崩溃；三入口映射后解决 | — | 升级 family 时 families 映射表须同步扩 |
| 已解决（勿回退） | FP16 报告 | 历史 503：supportsNativeHardwareFP16=NO 致 QuartzCore 要 float 变体、metallib 无此变体而 abort | — | 保持 YES |
| 已解决（勿回退） | ASTC 两查询一致性 | r2175：isASTC=YES 而 supportsASTC=NO 致 ImageIO ATX 写失败+快照重试风暴 | — | 成对查询必须同答（BC、Depth24 同理自查） |
| 已解决（勿回退） | supportsBackgroundAppRole | r2194：PosterKit 每快照 worker 问 24 次，未实现被读作 NO | — | 保持 YES |

## 6. 能力报告升级条件

### 6.1 单项翻 YES 的门槛（推荐先走这条）

逐项独立，不要求整代齐备。每项须同时满足：

1. **实现完整**：encoder/PSO/compiler 三面无 refuse 残留，
   失败路径仍 fail-closed 并打印具体名字（沿用现有风格）。
2. **真机判据先行**：翻之前写明日志判据（探针行/拒收计数归零/
   目标 app 行为），翻之后在真机日志核对；主机测试通过不算。
3. **成对/成组查询同答**：如 supportsASTC 与 isASTC、
   supportsQuadGroup 与 Shuffles/Reduction 的包含关系、
   areRasterOrderGroupsSupported 与 supportsRasterOrderGroups。
4. **上限同步**：翻功能的同时核对相关 max*（如 viewport、
   interpolant、amplification count），不得功能 YES 而上限 1。
5. **回退开关**：新翻项保留 boot-arg 或等价开关一个候选周期，
   出问题可单项回退不回滚整包（沿用项目默认开+可关惯例）。

候选顺序（按 §4.1 实现成熟度 × 调用方收益）：
memoryless（语义等价、零风险）→ binary archives（与 P1 stitched
同域，先查清关系）→ SIMD/quad（需 subgroup 宽度钉死）→
barycentric → programmable blending/framebuffer read（需格式/MSAA
覆盖面清单）→ readWriteTexture Tier1 → imageblocks（等 render
侧 seed/writeback 或证明 compute-only 报告不误导 cameracaptured）。

### 6.2 整代升级（supportsFamily 提到 AppleN）的门槛

全部满足才可提，缺一不可：

1. 该代及以下每一项功能在 §3 表中为「已实现」且真机验过，
   或有书面豁免（说明为何系统/目标 app 不依赖、失败形态可观测）。
   当前各代硬缺口：Apple3=tessellation+ICB；Apple4=+tile
   shaders+raster order groups+imageblock 全语义；Apple5=
   +layered/multiple viewports+stencil feedback/resolve；
   Apple6=+sparse+VRR+vertex amplification+ray tracing+
   dynamic libraries/function pointers 全语义；Apple7=+mesh
   shading+SIMD matrix multiply；Apple8=+lossy compression+
   sparse depth/stencil+query LOD；Apple9=+64-bit atomics+
   RT 增强+indirect mesh。
2. 上限表整列达标：interpolant 组件（Apple4+ 124）、viewport
   （Apple5+ 16）、tessellation factor、imageblock 分配
   （explicit 32 KB / implicit 128–256 KB）、argument buffer
   内上限、visibility offset 等逐项核对官方 limits 表。
3. 报告面同步翻转：supportsFamily、supportsFeatureSet 映射表
   （现表只到 Apple5，须扩）、全部 supports*、featureProfile
   （现为 0；框架若按 profile 选管线，0 与高代 family 并存
   需实证无害）、成对查询一致性。
4. 调用方回归：MPS（Apple2..8 接受域——**提 Apple9 会越出
   MPSCore 已知接受域，须先实证 24A446 的 MPS 接受上限**）、
   QuartzCore（backboardd 启动）、CoreImage、cameracaptured、
   Maps、Photos、PosterKit 逐个过真机日志，无新增 refuse/
   断言/重试风暴。
5. 候选隔离：family 升级单独成候选，不与其它功能改动同包，
   以便归因；刷机前核镜像身份与内核尺寸（项目既有纪律）。

### 6.3 不建议做的事

- 为凑代数先报 family、后补实现：cameracaptured 已证明调用方
  不查或查了也不回退，报高只会把失败点后移、更难归因。
- 把 §4.2 的超代单项改回 NO 求自洽：真退化，argument buffer
  与 BC 已在真机路径上。
- 用 stub 伪造 sparse/RT/mesh 的成功返回：违反项目
  「不 stub 权威/后端」纪律；保持 honest-no。
- 在 MPS 接受域未实证前报 Apple9：可能重演 545 类崩溃。

## 7. 证据索引

- 能力报告本体：`objc/PLJ110NativeMetalV2.mm:699-949`
  （family 788、featureSet 750-764、Capabilities 类 877-949）。
- Encoder 拒绝面：`objc/PLJ110NMV2Encoders.mm:547,776,801-803,
  993,1089-1094,1212-1216,1235-1297,1375-1451`。
- PSO 拒绝/上限：`objc/PLJ110NMV2Pipelines.mm:28-31,277-283,405,824-825`。
- Argument buffer Tier2 与 ICB/AS 拒绝：
  `objc/PLJ110NMV2ArgumentEncoder.mm:63-66,395-418`。
- Dynamic library / VFT holder：`objc/PLJ110NMV2FunctionTables.mm:3-15,126-154`。
- Binary archive：`objc/PLJ110NMV2Compiler.mm:338-359,818`。
- Residency set：`objc/PLJ110NMV2Resources.mm:982+`；CubeArray :307；
  PVRTC CPU 解码 :24+；YCbCr 转换 `objc/PLJ110NMV2Internal.h:172-178`。
- Sampler border/compare：`objc/PLJ110NMV2States.mm:227-228,281-283`。
- AIR lowering：`cpp/air-to-nir/src/air_to_nir.cpp:107-108`
  （imageblock scratch）、`1887`（baseVertex）、`1910-2184`
  （barycentric）、`1950-1963`（primitive_id）、`1987`
  （framebuffer fetch）、`4423+`（atomics）、`6633-6815`
  （SIMD/quad）；`pan_pipeline.cpp:388,699`；
  `mali_nir_passes.c:525`（tessellation 拒绝）；
  `mali_meta.c:221,926`（imageStore、PVRTC 无硬件路径）。
- 格式表：`rust/plj110nm-plan/src/formats.rs`（BC/PVRTC/ASTC 行）、
  `desc.rs:39,1176-1185`；occlusion `draw.rs:125-130`。
- 文档：`docs/tile-shading-imageblock.md`（P0 根因与 compute
  延迟变体）、`docs/imageblock-test-acceptance.md`、
  `docs/ray-tracing-rtu.md`（他线未跟踪，RT 硬件证据）、
  `docs/reconciliation/SUMMARY.md`（类方法面 1141/1728 implemented，
  口径为源码存在非真机验）。
- 日志排序：仓库根 `NOTES.md` 尾部「NMV2 缺失 Metal 特性
  （2026-12-21 按 r2200 日志真实失败排序）」及各轮条目。
- 官方表：Apple Metal Feature Set Tables 2026-10-23 版
  （feature availability + GPU implementation limits 两表）。

## 8. 审计局限

- 未逐项核：texture array/sampler array 的 shader 侧参数、
  i64 运算 lowering、nonuniform threadgroup、relaxed math 标志、
  SIMD matrix multiply、generic address space 语义、argument
  buffer 内上限、格式表逐行 filter/write/color/blend/MSAA 能力
  （官方表后半）。这些记「未见/未验」，不等于不存在。
- 行号为审计时工作区快照；多线并行落码后须以符号名反查。
- 真机证据只引 NOTES/文档已登记结论，本轮未刷机、未取新日志。
