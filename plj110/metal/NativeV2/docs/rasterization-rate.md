# NativeMetal rasterization rate maps / VRS：Mali-G1 Ultra 有原生 VRS 状态，但 Metal 语义须分带 warp（2026-12-21）

## 先查硬件（用户纠正的执行结果）：原生支持存在，不默认模拟

结论：**v14 描述符集里有可 emit 的原生 VRS 状态**，与 tessellation/mesh
那种"枚举存在但无状态"不同；但它单独实现不了 Metal rate map 的语义
（见下），所以路线是"分带 warp 为主、原生 VRS 为辅"，不是纯模拟，
也不是把 Vulkan FSR 当 Metal 交付。证据链：

| 查处 | 结果 |
|---|---|
| DT `.local/references/oppo-modules-dt-mt6993/.../mt6993.dts:6182` | 只有 `mali@48000000`，compatible `mediatek,mali` / `arm,mali-valhall`，reg 0x48000000+0x480000；无 VRS 节点/属性，能力只能读 GPU_ID/arch |
| GPU 身份 | gpu_id `0xe8800010`；Mesa pan_model `PAN_PROD_ID(14,8,0)` variant 4 = G1-Ultra（arch 14） |
| Mesa v14 genxml（`.local/references/mesa-panfrost/src/panfrost/genxml/v14.xml`） | `Primitive Flags 2`（:1685 起）：VRS Draw Rate 4 bit（1x1=0,1x2=1,1x4=2,2x1=4,2x2=5,2x4=6,4x1=8,4x2=9,4x4=10）+ VRS Combiner 0/1 各 3 bit（Keep/Replace/Min/Max/Mul）；fragment SR 枚举 `VRS_IMAGE=48`（:1501）；`VRS Image` struct 2 word（:2332）：rate 3 bit（Granule 8x8/16x16/32x32）+ plane 地址 59 bit @bit5；DCD Flags 0 有 `Disable VRS Clamp 2x2`（:2713） |
| PanVK（同树 `panvk_vX_physical_device.c:1235,1271`） | 明示 "We don't implement VK_KHR_fragment_shading_rate"：Mesa 只给描述符布局，**没有 VRS image plane 的 texel 格式/stride/原点 worked example**；decode_csf.c:1219 只 dump 该寄存器 |
| 安卓 vendor 源码（`.local/.../vendor/mediatek/kernel_modules/gpu`） | kbase 侧无 fragment shading rate / VRS 字样（用户态闭源驱动的事）；原厂 Vulkan 是否报 VK_KHR_fragment_shading_rate 未在本机核实，不宣称 |
| 本仓现状 | NativeV2：device 无 `supportsRasterizationRateMapWithLayerCount:` / `newRasterizationRateMapWithDescriptor:` 实现，`PLJ110NMV2Encoders.mm:873` 对 `d.rasterizationRateMap` refuse；`draw.rs::primitive_flags` 的 PrimitiveFlags2 恒 default（rate=1x1、combiner=Keep）；`render.rs::emit_fragment_pass` 不写 SR 48。General 前端同样 refuse（NativeBridgeMetalFrontend.mm:1481） |

## 语义差：为什么原生 VRS 单独不够

Metal rate map（SDK 头 `MTLRasterizationRate.h`）：渲染被**压缩进更小的
physical framebuffer**（`physicalSizeForLayer:` < screenSize），app 用
`mapScreenToPhysicalCoordinates:`/parameter buffer 做 unwarp；质量样本
编译时可向上取整（round up），永不向下。Vulkan FSR / Mali VRS 是
full-size framebuffer 里粗着色，布局不变。只开 Mali VRS 而报 Metal
rate map，app 按 physical 尺寸分配的纹理会被写错布局——那是伪造。

Metal 正确路径 = 可分离分带 warp：每轴 PLF 按 16px granule 量化
（质量向上取整到 scale ∈ {1, 1/2, 1/4}，尾带 physical 长度 ceil，
有效 scale 永不低于请求），相邻同 scale 带合并；draw 按 band cell
重放，每 cell 用仿射 viewport 把该 cell 的 screen 矩形映射到 physical
矩形 + scissor 裁 physical 矩形。fragment 调用数 = physical 像素数，
是真省，不是改名。均匀 map 退化为单 cell，可叠加原生 per-draw VRS
rate。原生 VRS image 只规划给 full-size 内部 pass，**禁止与分带 warp
叠加**（rate 会被施加两次、质量低于请求）。

## 量化（host 模型，非真机测量）

`rate.rs::LayerPlan::estimate(vertex_share)`：fragment = physical 面积，
vertex 按 cell 数重放，relative_cost = vs*cells + (1-vs)*fragment_ratio。

| 场景 | physical | fragment ratio | cells | 盈亏平衡 vertex share |
|---|---|---|---|---|
| 均匀 0.5，1024x1024 | 512x512 | 0.25 | 1 | 恒赢（UniformWarp + 原生 2x2） |
| 均匀 0，1024x512 | 256x128 | 0.0625 | 1 | 恒赢（原生 4x4） |
| 注视点 PLF [0,1,0]²，1024x1024 | 704x704 | 0.47 | 25 | vertex < ~2.2% 才赢 |
| 注视点 PLF [0,1,0]²，1254x2760（本机屏） | 874x1906 | 0.48 | 25 | 同上量级 |

即分带重放只适合 fragment-bound 场景；vertex 占比高时
`recommended()` 回退 FullRate（质量向上取整到 1、physical=screen，
Metal 语义恒正确）而不是硬上 warp 拖慢。免重放的两条路都未解锁：
vertex shader warp 注入（编译器线，parameter buffer 格式须其定义
MSL `rasterization_rate_map` 类型）与原生 VRS image + resample 到
physical 布局（image plane 布局未钉，见下）。

画质量化代价：scale 只有三档，q=0.51→1、q=0.26→0.5，质量永不低于
请求但省得比理想 PLF 积分少；granule 16 使 warp 在带内仿射、带界
折线，unwarp 必须用同一 band 表（`parameter_data` 给自家 helper 的
PLJR 格式，**不是** Apple opaque parameter 格式，app shader 用 MSL
类型读它会读错——`copyParameterDataToBuffer:` 接线前须编译器线定格式）。

## 本轮落码（只改 metal/ rate 相关，避开 tile seed 线）

- 新增 `rust/plj110nm-plan/src/rate.rs`（lib.rs 加一行 mod），host 测试 12 项：
  - 硬件 verdict 常量（gpu_id、SR slot 48、granule、MIN_SCALE=1/4）；
  - `compile_rate_map`：PLF 求值、granule 内取质量最大值向上量化、
    band 合并、physical 尺寸、screen↔physical 双向映射（单调、互逆）、
    层数 1..=8 与样本/NaN fail closed；
  - 策略 FullRate/UniformWarp/BandedWarp + `estimate`/`recommended`
    成本模型与回退；
  - 原生状态打包：`pack_primitive_flags2`（draw rate+combiner，
    只用 draw rate 时 combiner 取 Replace/Keep 防 image/primitive rate
    暗中再粗化）、`plan_vrs_image`（granule 8/16/32、texel 字节
    `(log2 fw<<2)|log2 fh`、stride 64B 对齐，`layout_verified=false`）、
    `pack_vrs_image_descriptor`（SR48 的 2-word 描述符、地址对齐检查）；
  - `parameter_data`（PLJR 自家格式）+ `RateStatus::api_advertisable`
    三门（encoder 接线、编译器 parameter 类型、真机验证）现全 false。
- 本文档。未动：tile 线文件、Encoders/Device 能力报告
  （supports 仍未实现、render pass 仍 refuse——接线等 integrator 串行，
  且必须先钉下面未核实项）。

### 未核实、接线前必须钉（不许猜）

1. **VRS image plane 布局**：texel 格式（现假设 R8、Vulkan FSR 编码）、
   stride 对齐、原点方向、granule 与 tile 的关系。钉法：原厂安卓
   Vulkan 若报 VK_KHR_fragment_shading_rate，抓其 attachment 写入；
   或真机 probe（写已知 pattern 的 plane、读回 shading 粒度）。
   钉死前 `layout_verified=false`，不许 emit 到硬件。
2. **combiner 阶段对应**：combiner0/1 各与哪一路 rate（image/primitive）
   组合、顺序与 Vulkan 是否一致，未核实；只用 draw rate 时已用
   Replace/Keep 隔离。
3. **Disable VRS Clamp 2x2 语义**：何时需要置位（rate>2x2 时是否被
   clamp）未核实，现不置位。
4. **Apple parameter buffer 格式**：MSL `rasterization_rate_map` 类型
   期望的 opaque 布局须编译器线定义/核对，PLJR 格式只供自家 unwarp。
5. **分带重放的 encoder 接线细节**：load action 只首 cell、store 只末
   cell、depth/stencil/visibility 在多 cell 下的语义、viewport/scissor
   状态恢复——integrator 接线时逐项定，host 模型只给 band 表与成本。
