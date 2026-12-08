# X9 Metal 实现总览

本目录有两条 Metal 线，都以 `X9GeneralMetal<N>.bundle` 形式交给 backboardd 发现（同名 bundle、同一 principal class），由 boot token 选择。

## 两条线

| 线 | 选择方式 | 数据通路 | 修订号 | 状态 |
|---|---|---|---|---|
| **General**（默认） | 无 token 即默认；`x9_metal_render=1`（内核默认值，General 插件读取） | Apple Metal API → metal2vulkan 运行时 + PanVK（Mesa）→ 内核 `SweetX9Render` 用户客户端 → CSF 渲染引擎 | 170–1999 | 在用 |
| **NativeV2**（直达 Mali） | boot token `x9_metal_native=1` | ObjC++ 前端 → Rust planner/FFI → 内核 `SweetX9Render`（ABI v2）；AIR→NIR→Mali v14 编译器 | 2001+ | 开发中，未编译、未上机 |

插件包经 [`../mailbox/README.md`](../mailbox/README.md) 投递。

## 目录

- `General/`：General 线源码。`bridge/`（`NativeBackendProbe.mm` 是唯一发现入口，transport）、`panvk/`（X9 侧 PanVK 集成）、`X9GeneralMetalFactory.mm`（插件工厂，读 `x9_metal_native` 分流）、渲染/资源/捕获 `*.inc`、`X9GeneralMetal.primelist`。
- `NativeV2/`：新线。`objc/`（前端，`X9NativeMetalV2.mm` 等）、`rust/`（`x9nm-plan`、`x9nm-ffi`、`x9nm-schema`）、`cpp/`（编译器）、`schema/`（四份合同，唯一来源）、`plugin/`、`tools/`（生成器、对账、宿主检查）、`docs/`。
- NativeV2 设计文档：
  - [`NativeV2/docs/emitter.md`](NativeV2/docs/emitter.md)：CSF 发射器
  - [`NativeV2/docs/binding-model.md`](NativeV2/docs/binding-model.md)：着色器绑定约定
  - [`NativeV2/docs/p4-p6-contract.md`](NativeV2/docs/p4-p6-contract.md)：Phase 4–6 合同（frontend ⇄ planner ⇄ compiler ⇄ kernel）
  - [`NativeV2/docs/present.md`](NativeV2/docs/present.md)：呈现（零拷贝 / RESOLVE 拷贝到 scan-out / CPU 拷贝回退）
- `NativeV2/docs/reconciliation/`：Metal API 对账表（28 张 TSV + SUMMARY.md）。

## 构建入口

都只做交叉编译，不执行产物；需要 Mac 上的 Xcode / iOS SDK。

- `x9/build/scripts/build-general-metal.py --revision N [--line auto|legacy|native] [--archive]`：General 线；`auto` 按修订号选线，`--archive` 构建不含 NativeV2 的归档版本。
- `x9/build/scripts/build-native-metal.py --revision 2001 [--compiler-dir DIR]`：NativeV2 bundle，无 metal2vulkan/PanVK 输入。需先在 Mac 上交叉编译 `NativeV2/cpp`（默认 `NativeV2/cpp/build-ios`）。

## 宿主检查（Linux，无 iOS SDK）

`x9/metal/NativeV2/tools/run_host_checks.sh`：schema 与 FFI 头校验、`reconcile.py --check`、Rust 测试、内核 v2 宿主夹具（`x9/tools/tests/x9_render_v2_host.cpp`）。

## 对账

`python3 x9/metal/NativeV2/tools/reconcile.py --check`：校验对账表与实现计数。

## 状态

- General 线：默认在用。旧版 pan166–pan171 长篇记录已从本文删除，需要时看 `git show 74d3211a:x9/metal/README.md`；当前交接见 `NOTES.md`。
- NativeV2：代码在分支 `feat/native-metal-v2`；**没有任何部分在 iOS 上编译过，也没有上过机**。进度与阻塞以 `NOTES.md` 为准。

## 启动参数与日志

boot token：
- `x9_metal_render=1`：General 线（默认）。
- `x9_metal_native=1`：切到 NativeV2；同时默认开启 group lease（`x9_group_lease`，置 0 回到 held 模型）和全局 tiler heap 上限（`x9_tiler_heap_mb`，默认 256 MiB）。
- `x9_present_cpu_copy`：与 `x9_metal_native` 一起决定 scan-out 路径（`SweetFramebuffer.cpp` 的 `X9 SCANOUT` 日志会打印两者取值）。

上机时的日志（`~/NNN.txt`）：
- General：`X9 CSF BOOT:`、`X9 CSF QUEUE:`、`X9 RENDER CLIENT:`、`X9 RENDER DISCOVERY:`、`X9 RENDER ASYNC:`、`X9 RENDER PARK:`、`X9 RENDER CLOSE:`、`X9 SCANOUT:`。
- NativeV2：`X9 NMV2: device class built`、`X9 NMV2: device published gpu_id=… kernel_abi=…`、`X9 NMV2: selftest PASS`、`X9 RENDER LEASE: group lease ON`、`X9 RENDER TILER: global tiler heap limit 256 MiB`。
- 环境变量：`NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS`（fence 等待，默认 30 s，钳到 1–120 s）。

## 已下线：legacy compute 线

- 已删除用户态文件：`X9Metal.m`、`X9Metal.h`、`X9MetalABI.h`、`X9MetalPolicy.h`、`x9-metal-probe.m`（待提交，commit-to-be：`x9/metal: retire legacy compute line (X9Metal.m, x9-metal-probe)`）。
- 内核 `SweetX9ComputeService.inc`（`SweetX9Compute` 服务，`x9_metal_system=1|2` 发布）**保留**：它的状态与 render 共用——`metal_service_lock`（`sweet_x9_render_owner_enter/leave`、display try-enter）、`desktop_frame_lock`（`SweetX9DesktopWorker.inc`）、`metal_startup_verified`（CSF 启动校验，Resident 也读它）、`sweet_x9_metal_discovery_ready`（`SweetFramebuffer.cpp` 的 IOAcceleratorES 属性）。删除需单独的内核改动，且须在能构建内核的环境验证。
