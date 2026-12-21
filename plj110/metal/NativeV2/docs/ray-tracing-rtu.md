# NativeMetal 光追：Mali-G1 Ultra 硬件 RTU 映射（2026-12-21）

## 根因：不是硬件不支持，是软件全线 honest-no

用户纠正成立：本机 GPU 原生支持光追。此前 `supportsRaytracing=NO` 的原因是
NativeMetal 从未接 RT 路径，不是硅不支持。证据链（均为 .local 本地源码/日志）：

| 证据 | 出处 |
|---|---|
| gpu_id `0xe8800010`、12 核，真机日志 | `.local/plj110/logs/*-usb.txt`：`GPU_ID=e8800010`、`device published gpu_id=0xe8800010 cores=12` |
| `PAN_PROD_ID(14,8,0)` variant 4 = **Mali-G1-Ultra** | `.local/references/mesa-panfrost/src/panfrost/model/pan_model.c:134` |
| GPU_FEATURES **bit2 = RAY_TRACING** | kbase r48p0 `hw_access/regmap/mali_kbase_regmap_csf_macros.h:420-423`；`mali_kbase_gpuprops.c:206` `ray_intersection = UBFX64(gpu_features,2,1)`，注释 "Ray tracing intersection instructions supported" |
| CSF **REQ_RESOURCE.rt**（bit4，opcode 34） | Mesa `genxml/v14.xml` "CS RT Resources" / `CS REQ_RESOURCE`；`decode_csf.c:523` `.ray_tracing` |
| RTU 性能计数器 | kbase `mali_kbase_gator_hwcnt_names_tkrx.h`：`RT_RAYS_STARTED/RT_RAY_BOX/RT_RAY_TRI/RT_RAY_*_BIN_*`；Mesa `Mali-CounterInfo-04g-ShaderCore-RayTracingUnit.xml` |
| DT 无独立 RTU 节点 | `live.dtb` 只有 `mali@48000000`（`mediatek,mali`/`arm,mali-valhall`）：RTU 在 shader core 内，无独立 MMIO，路径 = REQ_RESOURCE.rt + shader ray 指令 + GPU VA 里的 BVH |

对照：G715/G720/G925-Immortalis 在 pan_model 里以
`required_gpu_features = GPU_FEAT_RAY_INTERSECTION (1<<2)` + 核数区分；
G1-Ultra 条目未带该门，说明 Mesa 侧尚未用它区分 G1 SKU——**本机 bit2 实际值
仍须真机探针读出**（见下），不能只凭型号宣称已验证。

## 现状缺口（为什么现在还不能报 YES）

1. **能力未透传**：`PLJ110NmDeviceInfo`（objc/plj110nm.h）有 gpu_id/cores，
   无 gpu_features；内核 caps（PLJ110RenderABI.h 有 gpu_features 字段）到
   NativeMetal 之间断链。探针未落，真机 bit2 未读。
2. **BVH 二进制格式与 ray 指令编码不在开源源码里**：Mesa panvk/kraid
   （isa-v9-v14.xml）无 ray 指令、无 BVH 构建；安卓上是闭源 Vulkan 驱动在做。
   编造节点格式 = 伪造，禁止。须从安卓闭源驱动行为/抓包（Vulkan ray query
   最小场景 + 内存转储）反推，或找到 Arm 公开的 BVH 规格。
3. **前端全线拒绝**：`supportsRaytracing{,FromRender}=NO`、AS command encoder
   refuse、heap AS 返回 nil、intersection function table refuse、编译器
   honest-unsupported（reconciliation TSV 多行 honest-no）。

## 本轮落码（只改 metal/ ray 相关，避开 tile seed 线）

- 新增 `rust/plj110nm-plan/src/ray.rs`（host 可测）：
  - 能力解码：gpu_id/gpu_features bit2 → Present/Absent/UnknownFeatures
    （未知 ≠ 不支持）；`api_advertisable` 要求 bit2 真机成立 **且** BVH 格式
    已证 **且** AIR intersection 降级已证，三者缺一仍报 NO。
  - `req_resource_rt_word(compute, fragment)`：CSF REQ_RESOURCE 置 rt bit4
    （opcode 34），ray dispatch 预留 RTU 资源的真实编码。
  - AS 尺寸/校验：binary BVH 节点上界 `2*leaves-1`、256B 对齐、build/update
    scratch、update 拓扑不变校验、intersection table 尺寸。PLANNING_* 是
    分配上界，**明确不是硬件节点格式**。
  - 量化示例（单测钉死）：1024 三角形 → 节点上界 2047、AS 196,608 B、
    scratch 32,768 B；1 三角形 → 1 节点。
  - `RtAcceptance` 验收门结构体 + `probe_line()` 探针格式。
- `cs.rs` 加 `req_resource_rt`（保留旧 `req_resource` 签名，不动 emit/render
  调用方）；`lib.rs` 注册 `pub mod ray`。
- 未动：ObjC 前端能力报告（等探针+ BVH 证明后由 integrator 一并翻）、
  tile/encoder/render 文件、内核。构建 integrator 统一。

## Metal → RTU 映射（目标形态）

- `MTLAccelerationStructure`（primitive/instance）→ GPU VA 中的硬件 BVH；
  `accelerationStructureSizes` 用 ray.rs 尺寸模型（格式证实后换真实节点尺寸）。
- AS build/update encoder → BVH 构建 dispatch（compute + REQ_RESOURCE.rt）；
  refit 只改节点 AABB，拓扑不变（validate_update 已钉）。
- `MTLIntersectionFunctionTable` + `intersector`（AIR）→ ray 指令降级；
  compute/render 两路都在 REQ_RESOURCE 里带 rt bit
  （`supportsRaytracingFromRender` 同理）。
- 能力报告升级顺序：探针 bit2=1 → 报告改「硬件真支持、软件未通」；
  BVH+降级真机证实 → `supportsRaytracing=YES`。禁止跳级。

## 真机验收指标（量化，全部满足才算通）

1. 探针日志：`PLJ110 GPU RT: gpu_id=e8800010 cores=12 gpu_features=<hex> ray_intersection=1`
   （integrator/内核线透传 gpu_features 后首刷必查；若 bit2=0，结论翻转为
   本 SKU 熔断无 RTU，报告如实降级）。
2. 最小场景：1 三角形 primitive AS build 成功，AS 字节数与 sizes 一致；
   1024×1024 = 1,048,576 条 ray dispatch，CS 流含 REQ_RESOURCE.rt
   （bit4=1、opcode 34，csf dump 可查）。
3. RTU 真在干活：`RT_RAYS_STARTED` 计数增量 ≥ 1,048,576，
   `RT_RAY_BOX/RT_RAY_TRI` 非零（排除 compute 模拟冒充）。
4. 结果正确：closest-hit primitive id / t 与 CPU 参考逐 ray 一致
   （抽样 ≥1024 条全对），miss 区域为 miss。
5. 无 GPU fault/hang，fence 正常完成；同场景跑 100 次结果稳定。
6. 性能基线（记录不设虚假门槛）：报告 1M ray 的 dispatch 耗时与
   rays/s（12 核），与安卓同场景 Vulkan ray query 对照，差距如实写。

## 下一步（按依赖序）

1. integrator/内核：透传 gpu_features 到 PLJ110NmDeviceInfo + 探针日志（跨线，
   本线未动内核/FFI ABI）。
2. 安卓侧最小 Vulkan ray-query 场景抓 BVH 内存与 shader 二进制，反推节点
   格式与 ray 指令（唯一能拿到真实格式的路径）。
3. AIR intersector 降级 + AS encoder/heap/IFT 前端接线，翻能力报告，
   按上表验收。
