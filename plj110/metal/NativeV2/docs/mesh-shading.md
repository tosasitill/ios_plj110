# NativeMetal mesh shading：Mali-G1 Ultra 无原生 mesh，compute 模拟映射（2026-12-21）

## 先查硬件（用户纠正的执行结果）：光追原生，mesh 不原生

同一颗 GPU 两个结论相反，不能一概而论：

| 功能 | 硬件原生？ | 证据 |
|---|---|---|
| 光追 | **是**（RTUv2/核） | kbase GPU_FEATURES bit2=ray_intersection、bit5=ray_traversal（`.local/references/oppo-modules-dt-mt6993/vendor/mediatek/kernel_modules/gpu/gpu_mali/mali_avalon/r53p0/.../mali_kbase_gpuprops.c:206-211`）；CSF REQ_RESOURCE 有 rt 位（`mali_v14.rs` cs_rt_resources）；Arm 规格 RTUv2 mandatory；原厂安卓 Vulkan（r54p1）暴露 VK_KHR_ray_query/acceleration_structure/opacity_micromap。详见 docs/ray-tracing-rtu.md |
| mesh/object shader | **否** | GPU_FEATURES 只有 bit2 光追/bit3 cross-stream/bit4 neural/bit5 ray-traversal，**无 mesh 位**；Mesa genxml v14.xml 的 CS 指令只有 RUN_COMPUTE/RUN_IDVS2/RUN_FRAGMENT2/RUN_FULLSCREEN，REQ_RESOURCE 无 mesh 位，IDVS stage 只有 internal/compute/vertex/tess-control/tess-eval/geometry；Arm G1-Ultra 规格表列 RTUv2/VRS/MSAA/AFBC，无 mesh；原厂安卓 Vulkan 扩展表（170 个）无 VK_EXT_mesh_shader（同表有 ray_query，证明不是驱动太旧）；PanVK 明示 "no Bifrost or Valhall GPU has them in hardware"，GS/tessellation 同样无硬件、靠 compute 模拟 |
| tessellation/geometry | 否（驱动模拟） | 原厂 Vulkan 报 tessellationShader/geometryShader=通过，是闭源驱动 compute 模拟；PanVK 同法 |
| VRS / fragment density map / barycentric | 是 | 原厂扩展表有 VK_KHR_fragment_shading_rate、VK_EXT_fragment_density_map{,2}、VK_KHR_fragment_shader_barycentric；Arm 规格 VRS 至 4x4 |
| DT | 无独立节点 | `.local/plj110/modem/live.dts` 只有 `mali@48000000`（mediatek,mali / arm,mali-valhall，reg 0x48000000+0x480000），mesh/RT 都不在 DT 里声明，能力只能读 GPU_ID/GPU_FEATURES 寄存器 |

注：个别 SEO 站点称 G1 Ultra "Mesh Shading: Yes"，与 Arm 规格、kbase 寄存器定义、
原厂驱动扩展表三处一手证据矛盾，不采信。gpu_id `0xe8800010`（v14，12 核）与
`mali_v14.rs` 头注释一致。

## 根因：现在为什么 refuse

- `supportsMeshShaders=NO`（PLJ110NativeMetalV2.mm:888），
  `newRenderPipelineStateWithMeshDescriptor:` 直接 NSError
  （PLJ110NMV2Pipelines.mm:731-739），encoder 的 setObject*/setMesh*/
  drawMesh* 全 refuse（PLJ110NMV2Encoders.mm:1265-1293），编译器
  pan_pipeline.cpp:388 把 mesh/object 列 honest-unsupported。
- 这不是能力报告问题：没有硬件指令可发，必须真实现 compute 模拟全链，
  通了才许把 supportsMeshShaders 改 YES（Apple7 家族报告同理，
  mesh shading 是 Apple7 特性，现只报 Common1/Apple1/Apple2）。

## 实现路线（compute 模拟，与 PanVK GS/tess 同法）

```
drawMeshThreadgroups
  ├─ object compute（可选）：每 object 线程组写 payload 槽 + mesh grid dims
  ├─ prefix-sum compute：mesh 线程组总数 → 间接 dispatch 参数；每 mesh 组
  │   反查所属 object 组/payload 槽
  ├─ mesh compute：每 mesh 线程组写固定槽顶点记录 + u32 索引 + primitive
  │   数据 + live counts（set_primitive_count 落 counts）
  ├─ compaction compute：prefix-sum counts，压实索引/primitive 数据，
  │   写 MTLDrawIndexedPrimitivesIndirectArguments（20 B）
  └─ IDVS 间接索引 draw（现有 RUN_IDVS2 路径）+ fragment
```

- 顶点记录不搬动：固定槽 + 索引里折入 vertex base，压实只动索引和
  primitive 数据。FixedSlot 变体（退化索引填充、无压实 pass）保留给
  满占用场景，planner 两种都算。
- 同步：compute→compute→IDVS 之间靠现有 stream scoreboard/barrier，
  REQ_RESOURCE 只需 compute+idvs+fragment 位，**不许**置 rt 位冒充。
- 编译器降级：object/mesh 函数按 kernel 编译（payload=threadgroup 共享
  的 arena 槽指针、mesh 输出=槽指针+counts 指针、mesh_grid_properties
  写 dims 缓冲）；AIR intrinsic 清单须以真实 metallib 为准逐个核
  （set_primitive_count / set_threadgroups_per_grid 一类），未核到的
  fail closed 并打印名字，不许猜。
- 限制（Metal 口径，planner 已强制）：payload ≤16 KiB、metal::mesh
  结构体 ≤16 KiB、顶点 ≤256/组、图元 ≤512/组、object 每组至多启动
  1024 mesh 组、object/mesh 线程组 ≤1024 线程。

## 本轮落码（只改 metal/ mesh 相关，避开 tile seed 线）

- 新增 `rust/plj110nm-plan/src/mesh.rs`（host 可测，lib.rs 加一行 mod）：
  - 硬件 verdict 常量（GPU_FEATURES 位表，注明无 mesh 位）；
  - `MeshPipelineShape::validate`：上述 Metal 限制 fail closed；
  - `plan_arena`：object/mesh 网格 → payload/顶点/索引/primitive/counts/
    间接参数 arena 上界（256 B 对齐，索引 u32 宽化）；
  - `expand_object_grids` / `compact_indices`：object 展开与索引压实的
    golden model（GPU kernel 的语义基准，含 base 折入、越界拒绝）；
  - `cost`：arena 流量量化（见下）；
  - `MeshEmulationStatus::api_advertisable`：编译器降级、encoder 接线、
    真机验证三者齐了才许报 YES，现全 false。
- 本文档。未动：tile 线文件（air_to_nir imageblock、render seed）、
  Pipelines/Encoders（17:50 有并行线在改，接线等 integrator 串行）、
  能力报告（仍 NO）。

## 量化（planner cost 模型，主机测试钉住）

典型 meshlet 管线（64 顶点×32 B、126 三角形、payload 256 B），
32 object 组、至多 1024 mesh 组：

- arena 上界：顶点 2 MiB + 索引 1.48 MiB + payload 8 KiB + counts 8 KiB
  ≈ 3.5 MiB/管线实例（按 draw 分配、fence 回收，不常驻）。
- 满占用流量：写+读 = 7,323,648 B/帧（6.98 MiB）→ 60 Hz 约 0.41 GiB/s、120 Hz 约
  0.82 GiB/s。原生 mesh 是片上直达 rasterizer、零 arena 流量，这就是
  模拟的全部代价；对照 LPDDR5X 理论带宽（天玑 9500 约 85 GB/s 量级）
  占比约 0.5–1%，瓶颈不在带宽而在多两个 compute pass 的启动/同步延迟
  与 IDVS 顶点位置着色（DVS 延迟着色下死顶点若被退化索引引用仍可能
  被着色，FixedSlot 须实测，Compact 无此问题）。
- object 剔除收益：live mesh 组降到 256（剔 75%）时流量降至一半以下
  （测试断言），剔除越狠模拟越便宜——这正是 mesh 管线的设计点，
  模拟保留了该收益，只多付 arena 往返。

## 待 integrator/后续线（按序）

1. 编译器：提取真实 mesh metallib（或自编 MSL 样本经 Mac metal 编译），
   核 AIR object/mesh intrinsic 与 metadata，pan_pipeline 放行两 stage
   并降级为 compute kernel + 槽指针参数。
2. Encoder/PSO：MTLMeshRenderPipelineDescriptor 建 PSO（存 shape）、
   setObject*/setMesh* 绑定、drawMesh* 记录进 batch；emit 侧按
   plan_arena 分配、发 object→prefix→mesh→compact→IDVS 序列。
3. 真机探针（验收判据，日志须出现）：
   `PLJ110 NMV2 MESH: object_groups=N mesh_groups=M verts=V prims=P arena=B`
   且画面与 CPU golden model（compact_indices）逐像素/逐索引一致；
   剔除场景 mesh_groups 随 object 输出变化；supportsMeshShaders 在此
   之前保持 NO，Apple 家族报告不升级。
4. 性能实测：同场景 mesh 模拟 vs 等价 vertex-shader draw 的帧时间与
   GPU 计数器（EXEC_CORE_ACTIVE），替换上面的模型数字。
