# X9 Metal 实现总览

> **状态更新 · 2026-12-18 r2156：** 下文插件修订号 2103 与 r93/r94 记录已过时。r2156 真机 GPU enqueued/completed 3286/3286，活跃窗 presented 约 38.8 fps、dropped 9、gpu_defer 46；不宣称 120 Hz 实显，滑动流畅度仍未验收。

**iOS 27（24A446）使用 [NativeMetal V2](NativeV2/README.md)；当前插件修订号 2103**（见 `x9/kernel/generated/x9_render_external_manifest.h`）。
下文 r93、r94 的实测记录对应插件修订号 r2083。
2026-12-14 的 r93 已进入桌面。r94 中，SpringBoard 在启动后 21.283 秒拿到 Metal 设备。
末次 2 秒统计有 240 次软件呈现和 203 次显示提交，不能换算成面板实显帧率，也不能排除闪烁或黑屏。

**下列修复仅完成主机验证。** `23fdc37c` 隔离各渲染通道的状态与资源绑定，
`561e3fed` 修正显式解绑缓冲后仍复用旧绘制模板的问题。2026-12-15 的 Mac 回归
通过 258 项，默认跳过 4 项。历史 A/B 对比见[测试方法与数据](NativeV2/README.md#host-coverage-and-performance-comparison)；
它测量模拟提交的 CPU 时间，不是这两次修复后的设备性能。

## 怎样识别渲染后端

两条线共用 `X9GeneralMetal<N>.bundle` 名称格式与工厂类。仅凭名字里的 General
无法识别后端，应核对插件修订号和系统进程的设备发布记录。

| 源码 | 插件修订号 | 渲染路径 |
| --- | --- | --- |
| [NativeV2](NativeV2/) | 2001 起 | ObjC++ 前端 → Rust planner/FFI → 内核 `SweetX9Render`（ABI v2），着色器经 AIR → NIR → Mali v14 编译。 |
| [General](General/) | 旧线，最高 1999 | 传统路径经 metal2vulkan、PanVK（Mesa）与内核 `SweetX9Render`；早期混合构建还可包含 NativeV2。 |

独立的 [NativeV2 工厂](NativeV2/plugin/X9NMV2PluginFactory.mm) 不包含 PanVK，
禁用该工厂不会在同一插件内切回旧渲染器。

## 目录

- `General/`：General 线源码。`bridge/`（`NativeBackendProbe.mm` 是唯一发现入口，transport）、`panvk/`（X9 侧 PanVK 集成）、`X9GeneralMetalFactory.mm`（插件工厂，读 `x9_metal_native` 分流）、渲染/资源/捕获 `*.inc`、`X9GeneralMetal.primelist`。
- `NativeV2/`：`objc/`（前端，`X9NativeMetalV2.mm` 等）、`rust/`（`x9nm-plan`、`x9nm-ffi`、`x9nm-schema`）、`cpp/`（编译器）、`schema/`（四份合同，唯一来源）、`plugin/`、`tools/`（生成器、对账、宿主检查）、`docs/`。
- NativeV2 设计文档：
  - [`NativeV2/docs/emitter.md`](NativeV2/docs/emitter.md)：CSF 发射器
  - [`NativeV2/docs/binding-model.md`](NativeV2/docs/binding-model.md)：着色器绑定约定
  - [`NativeV2/docs/p4-p6-contract.md`](NativeV2/docs/p4-p6-contract.md)：Phase 4–6 合同（frontend ⇄ planner ⇄ compiler ⇄ kernel）
  - [`NativeV2/docs/present.md`](NativeV2/docs/present.md)：呈现（零拷贝 / RESOLVE 拷贝到 scan-out / CPU 拷贝回退）
- [Metal API 对账表](NativeV2/docs/reconciliation/SUMMARY.md)：按接口整理的 28 张 TSV 及汇总。

## 构建入口

都只做交叉编译，不执行产物；需要 Mac 上的 Xcode / iOS SDK。

- `x9/build/scripts/build-general-metal.py --revision N [--line auto|legacy|native] [--archive]`：构建分发入口；`auto` 按修订号选线，`--archive` 构建不含 NativeV2 的归档版本。
- `x9/build/scripts/build-native-metal.py --revision 2001 [--compiler-dir DIR]`：NativeV2 bundle，无 metal2vulkan/PanVK 输入。需先在 Mac 上交叉编译 `NativeV2/cpp`（默认 `NativeV2/cpp/build-ios`）。

## 离线回归与宿主检查

Mac 上复现 258 项回归，见 [NativeV2 的 Cargo 命令](NativeV2/README.md)。

Linux 上的完整检查（无需 iOS SDK）：`x9/metal/NativeV2/tools/run_host_checks.sh`，包括 schema 与 FFI 头校验、`reconcile.py --check`、Rust 测试、内核 v2 宿主夹具（`x9/tools/tests/x9_render_v2_host.cpp`）。

## 对账

`python3 x9/metal/NativeV2/tools/reconcile.py --check`：校验对账表与实现计数。

## 日志的含义

- `X9 RENDER EXTERNAL: active plugin` 表示插件已被选中。`X9 NMV2: device published` 记录具体进程取得设备，两者都不能证明某一帧显示正确。
- `X9 METRICS frames` 记录软件呈现，`X9 DISPLAY cadence` 记录显示侧提交，`X9 METRICS join` 的全局队列水位不是逐帧完成信号。
- `X9 CSF QUEUE`、`X9 RENDER ASYNC` 和 `X9 SCANOUT` 分别用于分析队列、异步提交与显示输出。围栏等待默认 30 秒，范围为 1–120 秒。

## 已下线：legacy compute 线

- 已删除用户态文件：`X9Metal.m`、`X9Metal.h`、`X9MetalABI.h`、`X9MetalPolicy.h`、`x9-metal-probe.m`。
- 内核 `SweetX9ComputeService.inc`（`SweetX9Compute` 服务，`x9_metal_system=1|2` 发布）**保留**：它的状态与 render 共用——`metal_service_lock`（`sweet_x9_render_owner_enter/leave`、display try-enter）、`desktop_frame_lock`（`SweetX9DesktopWorker.inc`）、`metal_startup_verified`（CSF 启动校验，Resident 也读它）、`sweet_x9_metal_discovery_ready`（`SweetFramebuffer.cpp` 的 IOAcceleratorES 属性）。删除需单独的内核改动，且须在能构建内核的环境验证。
