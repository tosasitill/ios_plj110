# NativeMetal tessellation：Mali-G1 Ultra 无可发 tessellator，compute 生成 domain + IDVS 原生顶点（2026-12-21）

## 先查硬件（用户纠正的执行结果）：不要默认 compute，也不要默认原生

结论：**没有可直接 emit 的固定功能 tessellator 状态**；compute 模拟是查完
.local 安卓源码/DT/Mesa 后的决定，不是默认。证据链：

| 查处 | 结果 |
|---|---|
| DT `.local/references/oppo-modules-dt-mt6993/.../mt6993.dts:6182` | 只有 `mali@48000000`，compatible `mediatek,mali` / `arm,mali-valhall`，reg 0x48000000+0x480000；无 tessellation 节点/属性，能力只能读 GPU_ID/GPU_FEATURES |
| GPU 身份 | gpu_id `0xe8800010`；Mesa `pan_model.c:134` `PAN_PROD_ID(14,8,0)` variant 4 = G1-Ultra（arch 14） |
| Mesa v14 genxml（`.local/references/mesa-panfrost/src/panfrost/genxml/v14.xml`） | IDVS Pipeline Stage 枚举有 Tess Control=3 / Tess Eval=4 / Geometry=5（:636-642），RUN_IDVS2 带 Stage 字段（:806-813），内部 shader 有 "Tess Vertex Pack"=240（:269）——**但** Draw 描述符（:2762 起）只有 Vertex/Fragment shader+resources+FAU 槽，Primitive.draw_mode 只有 points/lines/triangles/strip/fan/polygon/quads（无 patch），IDVS SR 只有 vertex/fragment SRT/SPD/TSD/FAU 等槽（:1427 起，无 tess factor / control point 槽），全文件无 tessellator state struct |
| PanVK（同树 `panvk_vX_physical_device.c`） | `tessellationShader=false`（:316）、`geometryShader=false`（:315）、multiviewTessellation=false，maxTessellationGenerationLevel/PatchSize/各 component 上限全 0（:941-948） |
| 原厂安卓驱动 | Vulkan 报 tessellationShader/geometryShader 通过是闭源驱动 compute 模拟（见 docs/mesh-shading.md 同表，PanVK 明示 Bifrost/Valhall 无 GS/tess 硬件）；没有可镜像的描述符格式 |
| 本仓现状 | NOTES.md「NMV2 缺失 Metal 特性」第 3 条 mesh/ray/tessellation 管线创建 refuse；`supportsTessellation`/`supportsIndirectTessellation`/`maxTessellationFactor` honest-no，Encoders drawPatches/setTessellationFactor* 全 refuse，Library patchType=None，Pipelines per-patch step refuse，compiler 把 tessellation 列 honest-unsupported |

即：IDVS stage 枚举存在 ≠ 有 tessellator 可发。缺的是 factor 输入、patch
control point 计数、domain/spacing/partition 状态、primitive generator 的
全部描述符定义；猜字段就是伪造。原厂驱动自己也是 compute 模拟，我们同法，
但模拟只做 primitive generation，顶点着色仍走原生 IDVS（见下），不是整条
管线软件化。

## 实现路线（compute 生成 + IDVS）

```
drawPatches
  ├─ compute A（count）：读 factor buffer（half，step function 决定索引），
  │   partition 舍入 → 每 patch instance 的 vertex/triangle 数，prefix-sum，
  │   写 counts + MTLDrawIndexedPrimitivesIndirectArguments(20B)
  ├─ compute B（generate）：每 patch instance 生成 domain 坐标记录
  │   (f32x3 domain + u32 patch/instance = 16B/顶点) + u32 索引
  │   —— 语义基准就是 rust/plj110nm-plan/src/tessellation.rs::generate_patch
  └─ IDVS 间接索引 draw（现有 RUN_IDVS2 路径）+ fragment
      post-tessellation vertex function 经编译器降级读 buffer：
      [[position_in_patch]] ← domain 记录，[[patch]]/[[patch_control_point]]
      ← control point buffer（经 patch id + control point index），
      [[patch_id]]/instance ← 记录里的 packed id
```

- 边顶点严格落在 edge factor 的 spacing 位置上：相邻 patch 共用同一 edge
  factor 时边顶点重合，无裂缝（地形类管线 edge=邻居最小 factor、inside=自身
  factor 的常见用法被 general path 覆盖）。内部三角化 Metal 未规定，用
  annulus stitch（外圈 edge spacing + 内缩均匀网格）或均匀快路径。
- partition 四模式全实现：pow2 / integer / fractionalOdd / fractionalEven，
  fractional 的两端短段随 factor 连续变化，exact factor 时等距。
- factor ≤0 或 NaN 整 patch cull；factor 先 clamp 到 pipeline
  maxTessellationFactor（≤64）；control points 1..32。
- 同步：compute→IDVS 靠现有 stream scoreboard/barrier；REQ_RESOURCE 只需
  compute+idvs+fragment 位，不许置 rt 位冒充。factor 静态时 generate 结果
  可缓存（factor buffer 版本号），动态时每帧重生成，成本见量化。

## 本轮落码（只改 metal/ tessellation 相关，避开 tile seed 线）

- 新增 `rust/plj110nm-plan/src/tessellation.rs`（host 可测，lib.rs 加一行 mod）：
  - 硬件 verdict 常量（gpu_id、IDVS stage 值，注明 stage 存在≠可发）；
  - `TessellationShape::validate`：patch type / control points ≤32 /
    maxFactor ≤64 fail closed；partition/step/index-type 的 Metal 枚举映射；
  - `half_to_f32` + `Factors::decode`：triangle 8B / quad 12B factor struct；
  - `segment_positions`：四 partition 舍入 + spacing 位置 + cull 语义；
  - `generate_patch`：triangle（barycentric）+ quad（uv）domain 三角化，
    均匀快路径 + annulus general path，output winding 可翻；
  - `worst_case_counts` / `plan_arena`：max factor 上界 arena（domain/索引/
    factor/control-point-index/indirect/counts，256B 对齐，u32 索引空间检查）；
  - `cost_uniform`：均匀 factor 的顶点/三角形/arena 流量量化；
  - `TessellationStatus::api_advertisable`：编译器 patch 降级、encoder 接线、
    真机验证三者齐了才许报 YES，现全 false。
- 本文档。未动：tile 线文件、Pipelines/Encoders/Library 能力报告
  （supportsTessellation 仍 NO、drawPatches 仍 refuse——接线等 integrator
  串行，且必须先钉下面两件未核实项）。

### 未核实、接线前必须钉（不许猜）

1. **Apple factor edge 顺序**：本模块约定 triangle edge0=角0→角1、1=角1→角2、
   2=角2→角0；quad edge0=下、1=右、2=上（右→左）、3=左（上→下），
   inside[0]=u、inside[1]=v。接线层须对照 Apple 文档/样本核对，顺序不同只
   在接线层 permute，golden model 不动。
2. **AIR patch intrinsic 清单**：以真实 tessellation metallib 为准逐个核
   （patch/control-point/position_in_patch 的 metadata 与 intrinsic 名），
   未核到的 fail closed 并打印名字。

## 量化（planner cost 模型，主机测试钉住）

均匀 factor、单 patch：

| patch | factor | 顶点 | 三角形 |
|---|---|---|---|
| quad | 16 | 289 | 512 |
| quad | 64 | 4225 | 8192 |
| triangle | 16 | 153 | 256 |
| triangle | 64 | 2145 | 4096 |

典型地形 draw：1024 quad patch、factor 16：295,936 顶点 / 524,288 三角形；
arena 写 = 289·1024·16B + 512·1024·12B = 11,010,048 B ≈ 10.5 MiB，IDVS 读
同量，合计 ≈21 MiB/帧 → 60Hz 约 1.26 GiB/s。对 LPDDR5X 理论带宽
（天玑 9500 约 85 GB/s 量级）占比约 1.5%；瓶颈不在带宽，在多两个 compute
pass 的启动/同步延迟与 IDVS 顶点着色本身（原生 tessellator 的 domain 生成
是片上的、零 arena 流量，这就是模拟的全部代价）。factor 静态缓存时 generate
成本摊到 factor 变化帧，常态只剩 IDVS 读 domain+索引。

arena 上界按 maxFactor 预分配（factor 是 GPU 写的，CPU 不知道实际计数）：
quad maxFactor 64 单 patch 上界 4481 顶点 / 8704 三角形（general path 界），
1024 patch 即约 172 MiB domain+索引上界（domain 70 + 索引 102）——这是
上界不是常态占用，integrator 接线时应按 draw 的 patch 数 × maxFactor
分配、fence 回收；maxFactor 16 的管线同规模上界只有约 13 MiB。

## 待 integrator/后续线（按序）

1. 编译器：提取真实 tessellation metallib（或 Mac metal 编 MSL 样本），核
   AIR patch intrinsic/metadata，vertex function 降级为读 domain/control
   point buffer；同时钉 Apple factor edge 顺序。
2. Encoder/PSO：pipeline descriptor 的 tessellation 字段建 PSO（存 shape）、
   setTessellationFactorBuffer/Scale 记录、drawPatches 记录进 batch；emit 侧
   按 plan_arena 分配、发 count→generate→IDVS indirect 序列（indirect indexed
   draw 路径若不存在，先补它，不要 CPU readback 计数）。
3. 真机探针（验收判据，日志须出现）：
   `PLJ110 NMV2 TESS: patches=N instances=M verts=V tris=T arena=B`
   且画面/计数与 golden model（generate_patch）一致；edge factor 不等场景
   无裂缝；supportsTessellation/maxTessellationFactor 在此之前保持 NO/0，
   Apple 家族报告不升级。
4. 性能实测：同场景 tessellation 模拟 vs 等价预细分 vertex draw 的帧时间与
   GPU 计数器，替换上面的模型数字。
