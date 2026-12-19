# NativeMetal 显示帧率瓶颈与修复计划（2026-12-10）

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

状态：离线实现、调研与 D1 候选准备（2026-12-10 更新）。已修改显示几何、状态栏
注入链和 mode 0/1 控制面，主机测试、`display-d22-check2` 内核编译、
`apfs-display-d22-d1` 设备候选打包和候选离线验证均通过。没有运行 CI、写 mailbox、
刷机、重启或操作设备。

2026-12-15 注：本文是 D22（iOS 16.7.16，20H392）时期的计划与构建记录，命令里的 `build.py` 与
`plj110/build/boot-device.json` 属于 iOS 16 流程；当前主线 iOS 27（D93，1254×2760 原生画布）
用 `./plj110` 构建，见 `plj110/build/PLJ110.md`。

**本次新增的决定**：UIKit 画布从非原生的 `1242x2760`（414x920 pt）改为原生
`1125x2436`（375x812 pt @3x），由 `plj110_fill` 在最终输出同时做横向和纵向像素中心拉伸，
因此没有上下黑边。548 的 `existing injection chain kept; statusbar bridge skipped`
证明状态栏下移补丁当次根本没有加载；注入器已改为把自制 dylib 合并进已有
`DYLD_INSERT_LIBRARIES` 链。GPU 等待改为按每个 IOSurface 在 `SwapEnd` 时采样的
producer sequence 等待。已标记的 surface 不再使用全局入队水位，未标记层退回
该帧的全局快照并计入 `global_fallback`。当前 producer 表是 context 内保守集合，
不是 drawable 的精确资源清单。

本文回答两个问题。548 的呈现为什么仍可能等待无关 GPU 工作，以及怎样从当前 CPU
全屏复制过渡到可验证的零拷贝。证据分为 **DEVICE**、**CODE**、**INFERENCE** 和
**UNVERIFIED**。548 日志不能单独证明某一帧的完整关键路径，因此本文不把相邻时间戳
拼成逐帧结论。

## 1. 输入与基线

- **DEVICE** `~/548.txt`，6,821,517 B，SHA-256
  `8d8f85ff89a3cfae21751c9907f7eef4c0851a397f89a45f2f17c1cd2dfdb63f`。
- 证据源码为 `fix/mediaserverd-peripherals` 的 `cc5eca5d`。本报告在从
  `main` `ad5fb970` 创建的隔离工作树中完成。两基线的显示和 NativeMetal present
  文件一致。
- 548 启动参数含 `plj110g=61`，即 fence poll、GPU 完成呈现、touch、double buffer 和
  UI boost 均开启；`plj110gt` 关闭。548 的 `pairs=0`，所以现有 GPU job 日志也没有可用于
  逐帧关联的键。

## 2. 结论

### 2.1 当前呈现等待的是全局 FIFO，不是帧自己的 GPU 完成

**CODE** `swap()` 在替换待显示记录时，把当时的全局异步队列入队水位写进
`fPendSeq`。`plj110TryPresentLocked()` 随后要求全局完成水位追上这个值，才允许复制和呈现。
它甚至在注释中明确说明，该快照不能证明哪些 job 属于这一帧。

相关代码：

- [PLJ110Framebuffer.cpp swap()](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110Framebuffer.cpp:1804)
- [PLJ110Framebuffer.cpp plj110TryPresentLocked()](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110Framebuffer.cpp:1385)
- [PLJ110RenderEngine.inc 异步完成水位](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110RenderEngine.inc:1599)

这条依赖有两个问题。全局水位会等待在这个帧以后排入、但与屏幕内容无关的任务。
它也不能在没有 producer token 的情况下证明该 IOSurface 的最后一次 GPU 写已经完成。
因此应先建立逐帧 producer fence，再用它替换 `fPendSeq` 的行为，而不是只优化轮询间隔。

### 2.2 GPU 等待和缓存维护都在关键路径上

**DEVICE** 24.915–316.889 s 的 127 个 `PLJ110 RENDER timing` 窗口共有 8,875 个
job。按 job 数加权的均值为：

| 阶段 | 全段 | 292.9–315.8 s 后段 |
|---|---:|---:|
| `pre_cache_us` | 2,651 µs | 5,117 µs |
| `wait_us` | 1,729 µs | 2,327 µs |

按 job 数加权的窗口值分布为：`wait_us` p50/p95/p99 =
1,570/3,532/4,019 µs，`pre_cache_us` = 1,482/6,409/6,550 µs，
`copy_avg_us` 按呈现次数加权为 3,019/3,791/4,377 µs。这是窗口平均值的分布，
不是逐帧延迟。315.9 s 时 GPU 利用率只有 19%，307.8 s 为 1%，说明 GPU 执行单元
并未饱和，提交、缓存维护、完成通知和 CPU 呈现的串联延迟仍有明显空间。

这里 `wait_us` 包含 GPU pickup、执行和完成通知，`pre_cache_us` 是提交前的 CPU
缓存维护。后段前者变小、后者明显变大，说明只盯 GPU 等待会漏掉同样位于关键路径的
缓存工作。548 没有开 `plj110gt`，所以不能拆分 `wait_us` 中的 pickup、exec 和 notice。

**CODE** Rust 设备路径还有三个待测串行点：

- `Device::submit()` 在跨子队列或混合流提交前等待此前 timeline 完成。
- `fence_wait()` 持有 `Device::inner` 锁并调用可能阻塞的 `kernel_wait()`。
- CS slot 和资源范围通过同步 `OP_CACHE` 调用维护。

相关代码：

- [device.rs submit()](/Users/tosasitill/ios_plj110/plj110/metal/NativeV2/rust/plj110nm-ffi/src/device.rs:565)
- [device.rs OP_CACHE](/Users/tosasitill/ios_plj110/plj110/metal/NativeV2/rust/plj110nm-ffi/src/device.rs:609)
- [device.rs fence_wait()](/Users/tosasitill/ios_plj110/plj110/metal/NativeV2/rust/plj110nm-ffi/src/device.rs:1131)

**INFERENCE** 如果多个线程在 `fence_wait()` 期间争用 `inner`，短 job 的提交也会被
一个长等待挡住。是否实际发生只能由 P0 的锁等待时间和提交延迟证明，不能从源码直接
判定。

### 2.3 548 的桌面仍在做 CPU 全屏绘制和双轴缩放

**CODE（2026-12-10 前）** 548 的桌面逻辑画布是 1242×2760。`presentFill()` 在
CPU 上绘制各层，随后 `plj110_fill_expand()` 以像素中心规则扩展到 LK 的
1256×2760、5120 B stride slot。

**CODE（本次修改）** 逻辑画布改为原生的 1125×2436（375×812 pt）。展开器现在用
同一套像素中心规则同时映射 x 和 y：横向 131 个重复列、纵向 324 个重复行，输出仍是
1256×2760、5120 B stride。HID 继续使用 `(pixel+0.5)/panel_extent` 归一到新的
1125×2436 逻辑画布，因此触控和扫描输出共享同一逆映射。

相关代码：

- [PLJ110Framebuffer.cpp presentFill()](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110Framebuffer.cpp:2693)
- [PLJ110DisplayGeometry.h plj110_fill_expand()](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110DisplayGeometry.h:71)
- [PLJ110DisplayGeometry.h plj110_fill_rows()](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110DisplayGeometry.h:30)

**DEVICE** 24.915–316.889 s 内，133 个有呈现的 2 s 窗口共记录 7,097 次呈现。
按次数加权的 `copy_avg_us` 为 3,035 µs。该计数覆盖进入 `present()` 到返回的显示
呈现阶段，日志名容易让人误以为它只是一次 memcpy。同期 `gpu_defer` 合计为 4,651 个
tick。它是 cadence tick 的延后计数，不是帧数，也不是等待时长。

按 D22 画布计算，一次 present 至少读 10,962,000 B 的逻辑帧并写 13,866,240 B 的
面板 slot，合计约 24.8 MB。3.0 ms 的平均呈现时间对应约 8.3 GB/s 的有效搬运率，
还没算 cache 维护和合成。这个体量说明 P3 删除 CPU 全屏写是必要收益，不是只换一种
写法。

**DEVICE** 41 条抽样 `PLJ110 FILL frame` 全部为 `drawn=1 refused=0`。548 的桌面样本
以单全屏层为主，存在一条来源为 layer 1 且 Alpha 抽样不完整的记录。这个样本不足以
把多层透明合成直接套进首版零拷贝。

**DEVICE** 548 在 16.103 s 的第一条全屏 CA pass 是
`tex=1242x2760 fmt=80 surf=4 shadow=0 layout=0`。这证明该帧的 root IOSurface
由 GPU 原地写，没有走 shadow。它就是 mode 1 的 `tagged` 情形，也说明 P3 首版可以
先只接受 root/linear 帧。其他进程、YCbCr 平面和偶发 shadow 帧仍需 D1 计数，不能
由这一条样本外推。

### 2.4 现有 NativeMetal scan-out 没有在 548 接管桌面

**DEVICE** 548 只有一条初始化记录
`PLJ110 SCANOUT: native scan-out ON slots=32 ...`。没有 `present queued`，没有
`flip`。因此 `PLJ110 SCANOUT ... ON` 不能当作硬件验收。

**CODE** 修改后 drawable 为 1125×2436，scan-out 目标是 1256×2760。present 分类
只接受尺寸完全相同的 `ZERO_COPY` 或同尺寸 `RESOLVE`，所以现有路径既不能直接处理
横向 131 像素差，也不能处理纵向 324 像素差。`presentDrawable:` 是否被
CoreAnimation 实际调用也没有在 548 留下证据。因此 mode 2/3/4 在离线完成尺度变换
和像素验收前不得编入 D1 的可选菜单。

相关代码：

- [present.rs classify_source()](/Users/tosasitill/ios_plj110/plj110/metal/NativeV2/rust/plj110nm-ffi/src/device/present.rs:369)
- [PLJ110NMV2Present.mm](/Users/tosasitill/ios_plj110/plj110/metal/NativeV2/objc/PLJ110NMV2Present.mm:94)
- [PLJ110DisplayBackend.inc pool_queue()](/Users/tosasitill/ios_plj110/plj110/kernel/src/iokit/Kernel/arm/PLJ110DisplayBackend.inc:512)

### 2.5 120 Hz 下每次呈现的显示预算很窄

**DEVICE** 启动时采样为 TE 周期 8,298 µs、DSI 帧推送 BUSY 7,815 µs，余量约
483 µs。这个样本证明传输能纳入一次刷新，不证明持续动画或迟到帧的安全余量。

**CODE** 现有 GUI 两阶段提交先清除旧 TE，再等 fresh TE 启动。scan-out 的第二阶段
由下一次 vsync workloop 推进。当前仅以 DSI BUSY 和 armed 状态判断，不足以证明
一次传输完成，也不能安全复用 panel 正在读取的 slot。

### 2.6 原生显示尺寸与状态栏

**DEVICE** 548 的启动日志在 3.699 s 安装自制 dylib 成功，但在 8.205 s 打印
`PLJ110 UI: existing injection chain kept; statusbar bridge skipped`。同一现象出现在
543、546、547。因此这些启动里状态栏下移补丁没有加载，用户看到的“状态栏靠上”
首先是注入失败，而不是 UIKit 布局常量单独造成。

**CODE** 546–548 的画布是 `1242x2760`，即 `414x920 pt @3x`。920 pt 不对应任何
iPhone 16.7 支持的原生尺寸。历史上 2026-11-08 的 `da043303` 曾用
`1242x2688`（414x896 pt），但因为当时还没有双轴 fill，上下各 36 像素黑边被用户
拒绝，随后 `b1085067` 改成 920 pt 铺满。`1242x2688` 仍不是 D22 的布局尺寸：
20H392 `MobilePhone` 从屏幕长边选择 style，`2436` 走 style 4，`2688` 走 style 5，
两者的拨号器间距、键盘尺寸和 LCD 偏移不同。现在 fill 已能同时缩放两轴，可以同时
保留 D22 的 `375x812 pt` 布局和全屏输出。

候选比较：

| 画布 | 点尺寸 | 与原生的关系 | 物理输出 | 结论 |
|---|---:|---|---|---|
| 1242×2760 | 414×920 | 高度不对应任何 iPhone | 横 14 px、纵 0 | 当前问题来源，放弃 |
| 1242×2688 | 414×896 | XS Max / 11 Pro Max 原生，长边选 style 5 | 横 14 px、纵 72 px | 拨号布局仍不匹配 D22，放弃 |
| 1125×2436 | 375×812 | D22 / iPhone X 原生，长边选 style 4 | 横 131 px、纵 324 px | 采用 |
| 1284×2778 | 428×926 | iPhone 12/13 Pro Max 原生 | 横 28 px 缩小、纵 18 px | 备选，宽度类别改变 |

采用 1125×2436 的理由：用户态身份是 D22，长边 2436 与 `MobilePhone` 的 style 4
一致；物理输出需要横向增加 131 个重复列、纵向增加 324 个重复行，对应约 11.64% 和
13.30% 的像素中心拉伸。旧 414 pt 宽度来自一个独立问题：直接申报 1256 px 时键盘
frame 是 414 pt 而 planes 是 418.67 pt，ABC/123 切换被 UIKit 误判为 resize。现在
逻辑画布、surface 和 HID 都统一为 1125 px，键盘 planes 应回到同一 375 pt，D1 必须
重新检查 ABC/123/emoji 切换。1284×2778 会把 UIKit 宽度类别改成 428 pt，并引入
横向缩小，影响现有键盘/应用布局的面更大。artwork subtype 暂不改：现有证据只把
2436/2556 与 SystemAperture 选择关联，没有证明它决定 Safe Area；把 canvas 和
artwork 同时改会混淆两个变量。

**CODE** `plj110_ui_install.inc` 已改为复用 HEVC 注入器的做法，把
`:/private/var/plj110/display/libplj110-statusbar.dylib` 追加到已有
`DYLD_INSERT_LIBRARIES`，不再因为 AppSync 等已有链而跳过。纯函数
`plj110_ui_env_append_path()` 要求单键、链格式正确、空间足够，失败时不改任何字节或
计数。状态栏常量仍是 50 物理像素（16.667 pt）；本次先恢复“用户上次要求的位移”，
D1 日志新增 wrapper 高度/clips，供视觉验收判断 812 pt 下是否需要单独调整。

## 3. 最小上机方案

目标是 **2 次刷机**完成第一阶段提升。第一次只装已经实现且能证明安全的观测、原生
尺寸、状态栏和 mode 0/1 producer fence，用同一个 boot 做 A/B；未实现的 mode 2–4
不进入候选。D1 后离线完成 P1.5/P2/P3 的门槛，第二次以 D1 选出的路径冷启动；GPU
缩放/零拷贝只有在 E1 构建前通过全部离线门槛才允许进入 E1 默认路径。P0–P4 是离线
实现工作流，不再是逐项上机轮次。

### 3.1 D1：单次诊断总包

所有模式共用同一个内核、NativeMetal 插件 revision、allowlist、mailbox 和
`boot.img`。启动默认进入 mode 0，实验路径只能由 root 运行时切换，不能自动进入。

| mode | 本次实现状态 | 用途 |
|---:|---|---|
| 0 | 已实现：全局 FIFO 水位加 CPU 全屏复制 | 同 boot 基线 |
| 1 | 已实现：context 内保守 IOSurface producer sequence 加 CPU 全屏复制 | 单独评价去掉全局水位后的收益 |
| 2 | 未实现，sysctl 返回 `EOPNOTSUPP` | 以后用 GPU scale 删除 CPU 全屏复制 |
| 3 | 未实现，sysctl 返回 `EOPNOTSUPP` | 以后做 1125 居中直出 |
| 4 | 未实现，sysctl 返回 `EOPNOTSUPP` | 以后做 MT6993 RSZ |

mode 1 的 producer sequence 来自异步提交时分配的全局 FIFO 序号。加锁入口和
`plj110sl=1` 锁自由入口都会在提交入队时把该序号写到提交 context 的 imported
IOSurface 的 `gpuQueuedSeq`。完成回调只有在 surface 的最新 `gpuQueuedSeq` 仍等于
该 job 序号时才推进 `gpuCompletedSeq`，因此 pipeline 的 job 1 不会提前放行已被
job 2 重标记的 surface；失败时则使该序号及其后的 surface 保守失效。`SwapEnd`
为每一层采样当前 `gpuQueuedSeq`，所以之后对同一 surface 的提交不会改写已捕获帧
等待的 fence。present 只有在所有层 `completed >= queued` 且 `failed < queued`
时才显示。异步提交关闭时 mode 1 不可选；没有 producer 的 CPU-only surface 继续走
ready/保守路径。若某一层有 IOSurface ID 但采到序号 0，mode 1 对该层退回
`SwapEnd` 的全局 FIFO 快照，绝不把“未标记”当成“已完成”。D1 新增
`fence_layers/tagged/global_fallback` 计数，用同一窗口量化 producer 覆盖率。

**限制**：后端提交 ABI 只带 command stream，不带本批 drawable/source 表，内核目前
给该 context 的所有 imported IOSurface 打序号。因此同一 context 内后续、但与该帧
无关的 job 仍可能拖延 mode 1。要得到真正“只等本帧”的 fence，必须由前端在
commit/submit 时附带本批 IOSurface producer 表；这一步尚未实现，D1 不能把它写成
已经完成。

`debug.plj110_display_mode` 的 sysctl handler 只写一个原子 mode 请求并唤醒显示
workloop，真正的切换在现有显示 workloop 内完成，避免从 BSD sysctl 线程反向持锁。
切换状态机按以下顺序执行：

1. 停止接受新 present，保留最后一个完整帧。
2. 等当前 armed 提交和 DSI 传输结束，不再启动新的 START。
3. 释放实验 slot，把 panel 父地址恢复为 canonical slot 0。
4. 等待两个 fresh TE，再启用目标 mode。
5. 任一步失败、三个刷新内没有 START 或没有完成状态时回到 mode 0。

mode 0 必须始终可用。实验模式不会写 GPT、切换 slot 或自动重启。本次 D1 只切换
mode 0/1；mode 2–4 在主机侧完成实现、黄金像素和 fallback 测试后再进入后续候选。
若显示失去响应但 SSH 仍存活，先切回 mode 0 并保存日志。若整机失去响应，停止后续
实验，不在同一轮继续重试。

### 3.2 D1 单次运行顺序

启动后等待 60 s，让首帧编译和后台缩略图工作离开窗口。先按
`0 → 1 → 1 → 0` 每档 30 s 执行。每档使用相同的
“滑动 10 s、开关 App 10 s、相册 10 s”混合场景，档间等待 10 s，使上一档的队列、
slot 和缓存回落。两轮 A/B 可以减少暖机、热降频和后台任务顺序带来的偏差。

显示尺寸修复在同一 boot 内验收，不额外增加上机次数。状态栏、拨号、设置、键盘和
Safe Area 必须在 mode 0 和 mode 1 下各看一次。若状态栏仍偏高，先用新的
`PLJ110 UI: ... shifted 50 native px ... wrapper clips=...` 日志确认 hook 已加载，再
决定是否只调 `statusbar_geometry.h` 的常量；这项调整不改变 mode 或 canvas。

D1 的结论只来自同一条新日志。至少需要：

- mode 1 的已标记层不依赖全局入队水位；`global_fallback` 必须为 0 才能说该档没有
  全局门控。同 context 无关 job 的剩余延迟要用日志单独量化，不能宣称已经精确到
  drawable。
- `fence_layers`、`tagged`、`global_fallback` 能说明每层 surface 的 producer 覆盖率。
  任何 `global_fallback` 都表示该层仍使用保守水位，不能计作精确单帧 fence。
- 生产失败的帧被计数为 `fence_down` 并保留上一张完整帧，不显示半成品。
- 1125×2436 逻辑画布在物理输出上无上下/左右黑边，0、1、1124、1255 列和 0、1、
  2435、2759 行图案一致。
- 每个持续模式的 DSI BUSY 都没有超过对应 TE 周期，且没有新增欠载或超时。
- 竖屏状态栏、拨号、设置、键盘和 Safe Area 没有错位，触控点与视觉位置一致。

D1 只能验收 **surface 级** producer fence。没有 P1.5 的前端 producer 表时，本轮
不能把 mode 1 的差异归因到“只等本帧”或零拷贝。精确 drawable 配对移到 E1 前的
离线门槛，不能为它增加第三次上机。

### 3.3 E1：最终候选的一次冷启动

从 D1 选择满足正确性、稳定性和像素验收的最快 mode，将其设为唯一默认路径，同时保留
现有 CPU fallback 和显式 kill switch。若 D1 后只有 mode 0/1 达标，E1 默认 mode 1；
若 GPU scale/直出在两次启动之间完成离线实现并通过主机验收，也可以进入 E1，但必须
作为同一候选里的默认路径一次验证，不能靠增加一次刷机来“顺便试一下”。诊断 sysctl
在 E1 保留，但默认值不再依赖用户操作。

E1 是新的冷启动候选，也是最终验收，不额外安排“预热候选”或“默认开启候选”。启动后
等待 60 s，依次执行桌面滑动、App 开关和相册各 30 s。随后在同一 boot 内切到 mode 0
跑一次 15 s 滑动，再切回默认模式，检查 fallback 和恢复。只要默认路径、冷启动、
fallback 和视觉/触控均通过，不再为同一组参数刷第三次。

### 3.4 上机次数上限

| 轮次 | 必做内容 | 是否刷 mailbox / `boot_b` |
|---|---|---:|
| D1 | 原生尺寸/状态栏、mode 0/1、producer 观测、像素和回退检查 | 是，一次 |
| E1 | 选中模式默认冷启动、三场景和 fallback；P3 达标时一并验证零拷贝 | 是，一次 |

计划内为 2 次。第三次只在以下证据出现时讨论：D1 在完成 mode 0/1 前整机不可用，
没有产生可解析日志；或 E1 证明必须改用另一个独立的显示硬件路径。单纯 GPU scale
像素错误、逐帧配对缺失或 Rust 锁优化都先离线修复，并由 E1 一并验证。

## 4. 离线实施工作流

P0–P4 描述实现依赖和正确性门槛，不代表每项单独上机。P0 观测、P1 的保守 fence
和显示几何在 D1 前完成 host 测试。P1.5 精确 producer 表、P2 锁/缓存路径、P3 GPU
缩放和 P4 零拷贝在 D1 后继续离线实现；它们只有在 E1 构建前全部通过门槛才进入 E1，
否则 E1 只验收 D1 已选的 mode 0/1，零拷贝留到下一阶段，不额外消耗本次两次上机。

D1 前必须通过以下离线门槛，任何一项缺失都不消耗上机次数：

- `gen_schema.py --verify`、`check_ffi_header.py`、NativeMetal host checks 和 ABI
  size/alignment 断言全部通过。
- 用模拟记录覆盖 mode 0–3 的切换、旧帧替换、submission 失败、context 关闭、
  shadow writeback、slot 冲突和连续回退，不允许死锁或丢失 fallback。
- 对 1125→1256 GPU 缩放和 1125 居中直出做黄金像素测试，覆盖左右边缘、行首、
  行尾、上下边缘和 Alpha。
- 用 mock backend 注入 fence 迟到、永不完成和完成早于登记三种次序，验证只显示
  已确认帧。
- 切换状态机做高频重复测试，确认 pending present、armed flip 和 slot lease 都能
  回到 mode 0。
- 对新增 sysctl 做权限、并发写和失败返回值测试。普通 App 不能选择实验 mode。

### P0：先建立逐帧观测，不改变呈现策略

1. 在 `SwapEnd` 分配 `frame_seq`，记录最多四层的 IOSurface ID、IOSurface seed、
   producer owner、render generation、root/shadow 类型和 backing 范围。
2. NativeMetal 在 commit、kernel submission、GPU pickup/exec/notice、完成通知处
   记录同一个 `submission_id`。IOSurface shadow 还要记录 writeback 完成时间。
3. 显示端记录 present 入队、具体 fence 通过、CPU 呈现开始/结束、slot 选择、
   fresh TE 看到、DSI START、DSI BUSY 清零。若 DSI `FRAME_DONE` 只读状态可用，
   以它作为传输完成证据，并单独计欠载和超时。
4. 输出提交到 fence、cache、GPU、present 的准备时间和 TE 到 START 的分布。
   p50、p95、max 与样本数同时输出。不能配对的帧单独计数。
5. P0 同时记录 `Device::inner` 等待、跨流前序等待和 `OP_CACHE` 调用时间，先判断
   Rust 锁和缓存调用是否真的在争用。没有这些样本前不改锁粒度。

D1 开启 `plj110gt=1`，mode 0 保留现有 CPU presenter。混合场景和 E1 的三段场景都必须
由人工标出开始和结束时间。D1 的配对门槛是每层 surface 的 queued/completed/failed
序号自洽，且稳定场景可见层的 `tagged` 覆盖率完整、`global_fallback` 为 0。P1.5
引入前端 producer 表后，E1 前的离线门槛才是至少 90% 的全屏 drawable 能精确关联到
producer 和显示事件。未达到时继续离线修复，不增加设备轮次。

### P1：用帧生产 fence 替换全局 FIFO 门控（已实现，待设备验收）

1. 两条异步提交入队路径都把该 job 的全局 `render_async` 序号写到当前 context 的
   imported IOSurface 的 `gpuQueuedSeq`。成功时只推进仍属于该 job 的 surface；
   失败时保守地推进该序号及其后的 surface 的 `gpuFailedSeq`，三个值都用原子最大值
   维护。
2. `swap()` 对 rec 中每一层 surface 采样当时的 `gpuQueuedSeq`，存入
   `fPendProducerSeq[4]`。之后同一 surface 被再次提交不会改变已捕获帧。
3. `plj110TryPresentLocked()` 在 mode 1 下逐层检查 `queued/completed/failed`。有标记的
   层必须满足 `completed >= queued` 且 `failed < queued`，无标记的层使用该帧的
   `fPendSeq` 全局快照。任一失败则丢弃该 pending 帧、保留上一张 ready/已显示帧，
   并累计 `fence_down`。
4. `fPLJ110WaitSeq` 使用 pending 帧的最大 producer 序号；GPU 完成钩子只负责在全局
   FIFO 达到该序号时唤醒显示 workloop。全局序号仍由单 worker FIFO 保证“到达该
   序号即此前 job 都已完成”。当前取消的是全局水位，不是同 context 的所有无关
   job；精确资源绑定见 P1.5。
5. 异步提交关闭时 mode 1 由 sysctl 返回 `ENODEV`。每 2 s 输出
   `fence_layers/tagged/global_fallback`，任何 fallback 都说明该层仍未获得精确
   surface fence。

**P1.5：前端 producer 表。** 在 commit/submit 时携带本批实际引用的 IOSurface ID
（或 resource handle 集合），内核按该表打 fence。前端已经有两条可用信息：
`PLJ110NmRecorder.resources` 与命令流里的 `USE_RESOURCE`。`note_commit()` 已经遍历它们
检查生命周期和写标记，因此可以直接收集本批 resource id，再通过
`PLJ110NmResourceInfo.bo_handle` 转成 context handle。内核的 `PLJ110RenderResource` 已经保存
`handle` 和 plj110lc 解析出的 `surface_id`，所以不需要扫描全部 context resource。

建议的新 ABI 是一个版本化 v2 selector，输入由现有 `PLJ110RenderSubmission` 和最多 8 项
producer 表组成。每项至少包含 `handle`、`surface_id`、`access` 和保留字段。前端按
`surface_id` 去重，root 与 shadow 都映射到同一个 root surface id。内核必须：

1. 校验 handle 属于当前 context，count 不超过上限，表指针和长度一致。
2. 对每个 surface id 校验调用任务确实映射了该 IOSurface，不能只相信用户态标签。
3. 把校验后的表复制进 `RenderAsyncJob`，让 enqueue 和完成回调只标记该表内的
   surface。空表、未知 handle 或 surface 不明时退回全局 FIFO，并增加
   `global_fallback`，不能静默当成安全帧。
4. shadow 写必须携带 root surface id，并在 CPU writeback 完成后通过独立通知推进
   该帧的 display fence。没有 writeback 完成通知时，shadow 帧只能走保守路径。

`SwapEnd` 还要采样每个 surface 的 seed。复制或翻页前若 seed 已改变，说明生产者已
重写 backing，该帧必须丢弃。这样就补上“后一次提交不会改写前一次 fence”之外的
backing generation 缺口。P1.5 未通过主机夹具前，不进入 E1 默认路径。

P1.5 还需要实现：`PLJ110RenderIOSurfaceRoot` 的 backing 代次/owner 复核、shadow
writeback 完成通知、以及“同一 IOSurface 在同一帧未显示前被重写”的 generation 绑定。
现有实现以每层采样序号防止“后一次提交改写前一次帧的 fence”，但没有把 surface
seed 纳入 ABI。因此 D1 只能证明“不再等待无关全局 job”，不能证明所有 stale-backing
竞态都已闭合。该缺口必须在 P3/P4 前离线补齐。

### P2：移除提交路径中可证明的额外等待

只在 P0 样本显示它们占关键路径时执行：

- 将 `fence_wait()` 的阻塞等待移出 `inner` 锁，等待结束后重新取得锁并复核
  generation/status。
- 评估 `Device::submit()` 的跨流等待能否改为只在真实资源依赖存在时等待。没有依赖
  证明时不能为了并行而删除安全顺序。
- 把缓存维护压缩到真实写范围。IOSurface 使用按 plane、按代次的 dirty 范围，避免
  对整个 import 做 full fallback。548 后段的 full fallback 仍达到每次提交约
  138–171 MB 的窗口均值，这一项需要继续拆解到逐帧范围。

P2 不改变画面来源。若逐帧 fence 已通过而提交仍被无关线程阻塞，再做锁和数据依赖的
结构化修改。

### P3：先消除 CPU 全屏复制

这一步保留一次 GPU 写入，但删除 `presentFill()` 的 1125×2436 CPU 绘制和
`plj110_fill_expand()` 的双轴扩展：

1. 从 548 的全屏单层样本开始，GPU 把 1125×2436 源按现有像素中心规则缩放到
   1256×2760 slot。输出 BGRA8 linear，stride 保持 5120。
   现有 `META_COPY_IMAGE` 是等尺寸复制，不能缩放。最小实现是新增
   `META_SCALE_IMAGE`，参数携带源/目标尺寸，用整数
   `floor((dst + 0.5) * src / dst_extent)` 或等价的归一化坐标取源像素，再写入
   目标 image。复用现有 `meta_dispatch()`、线性 image descriptor 和
   shadow/root 资源表，比引入完整 3D 全屏 pass 小。
2. 该 GPU pass 和帧的最终提交使用同一 submission。只有 producer fence 完成后才能
   把它交给面板。不能先显示目标 slot，再等待 scale pass。
3. 统一 slot 所有权。CPU presenter 当前可使用 slot 2，native pool 也可选择 slot 2。
   硬件路径启用时由显示 lease 独占 slot 2/3，slot 0 只作 canonical fallback。
4. 若 CA 不调用 `presentDrawable:`，由显示接入点生成同一个 GPU scale submission。
   D1 的观测必须回答实际接入点，不能把 `presentDrawable:` 当成已经存在的钩子。
5. 首版只接受单层、全屏、BGRA8、线性、单采样、无可疑 Alpha 的帧。其他帧继续走
   CPU fallback。这样可以把显示等待从 CPU 合成中分离，同时不扩展合成覆盖面。
   548 的第一条全屏 CA pass 已经是 `surf=4 shadow=0 layout=0`，符合这个首版集合。

如果 GPU scale 的 p95 加传输仍超过一个刷新周期，应优先减少 scale pass 的提交依赖，
而不是增加更多可显示 slot。当前只有两个可安全轮换的 LK slot，超过两帧在途只会增加
覆盖风险。

### P4：端到端零拷贝

P3 通过后再让显示 DMA 直接读取生产者 backing。按风险从低到高保留两个候选：

1. **居中直出。** 1256×2760 窗口读取 1125×2436 源，左右共多 131 像素（65/66），
   上下共多 324 像素（162/162），不改变 375×812 pt 逻辑尺寸和触控归一化。若视觉和几何验收通过，这是
   最少的显示路径。需要处理取址对齐和上下/左右 padding，不能把一个偏移写进两套
   坐标系。
2. **MT6993 OVL/RSZ 缩放。** 面板直接读取 1125×2436 源，由显示硬件缩放到 1256×2760
   输出。
   原厂 `mt6993-disp-rsz`、OVL 和 DSI 源码已经证明该 SoC 有独立 RSZ、TE 和 frame
   done 路径，但当前 PLJ110 寄存器配置还没有完成静态映射。此候选能保持现有全屏视觉，
   但实现和取证成本更高。

   仓库现有静态材料足以开始映射但不能直接上机：`plj110/shim/display.c` 当前主动断开
   `MDP_RSZ0` 输出，`plj110/tools/ovl_signals_mt6993.json` 已记录 OVL→RSZ 的 crossbar
   信号，`plj110/tools/ddp_components.json` 有 RSZ 组件编号，`plj110/re/notes-mutex.md`
   记录 `MDP_RSZ0` 的 mutex 位。还缺源/目标尺寸、系数、输入/输出格式和 relay
   shadow 的完整寄存器序列。没有这些映射和主机黄金向量，P4 不进入 E1。

候选 1 若被视觉或触控验收拒绝，再进入候选 2。两条路径都要求：

- panel 只读取已经通过 producer fence 的 backing。
- slot 在 DSI 完成前不回收、不重写。现有 display timeline 在 flip 启动时推进，
  端到端零拷贝还必须提供传输完成状态。CA 若在完成前复用同一 IOSurface，内核应
  延迟该帧或丢弃新帧，不能只推进 display fence 后立即允许重写。
- fresh-TE 启动由短周期 timer 推进，不再依赖下一次 vsync 才发现 TE。
- 同一时间只有一个 owner 能改变 slot 2/3 的父地址和分配状态。
- CPU `presentFill()` 保留为显式 fallback，不删除其几何和合成语义。

原厂静态参考：`oppo-modules-dt-mt6993` `4d505a42` 的
`mediatek_v2/mtk_drm_gem.c`、`mtk_drm_crtc.c`、`mtk_dsi.c` 和
`mtk_disp_rsz.c`。Apple SharedEvent 的现状和未决项继续以
[SharedEvent 合同](/Users/tosasitill/ios_plj110/docs/graphics/shared-event-contract-20261126.md)
为准。

## 5. 验收

### 5.1 场景

D1 使用 30 s 混合场景逐 mode 比较。E1 在选中模式的冷启动上分别执行完整场景：

| 场景 | 时长 | 操作 |
|---|---:|---|
| 暖机后桌面滑动 | 30 s | 连续左右切换主屏，不停止触控 |
| App 开关 | 30 s | 同一 App 打开、滚动、关闭，重复 |
| 相册 | 30 s | 打开缩略图、进入单图、返回 |

每次切换和每个阶段至少记录开始和结束的设备时间。保留原始 USB 日志，评价只使用该
轮新日志。D1 的混合场景用于选路，E1 的三段场景用于最终验收。

### 5.2 硬门槛

| 阶段 | 必须看到 | 失败条件 |
|---|---|---|
| P0 | surface 级序号、各段 p50/p95/max、锁等待和 cache 调用 | 大量帧只能靠时间邻近猜测 |
| P1 | D1 显示帧与每层 surface 的 producer fence 一致 | 任一 stale、失败帧或跨帧错配 |
| P1.5 | 前端 producer 表让至少 90% 全屏 drawable 精确配对 | 仍只能按 context 全体 surface 等待 |
| P2 | 帧 fence 不变，锁等待或 full fallback 有明确下降 | 用降低安全顺序换吞吐 |
| P3 | 全屏单层路径 CPU 呈现计数为 0，`PLJ110 FILL frame` 只出现在 fallback | 显示目标 slot 先于 scale 完成 |
| P4 | `SCANOUT present queued`、`flip`、TE、DSI START 和传输完成同帧可查 | 只有 `SCANOUT ON`，或只有 BUSY 清零而无完成证据 |

显示侧还要单独检查：

- 每次持续传输的 DSI BUSY 不超过对应 TE 周期。启动样本的约 483 µs 余量不能替代
  连续场景数据。
- `timeouts`、TE 超时、欠载和 `superseded` 没有新增异常。
- 0、1、7、8、1124、1255 列和 0、1、2435、2759 行的图案一致，状态栏、键盘、
  Safe Area 没有横向或纵向错位。
- 触控点与视觉位置一致，375×812 pt 逻辑尺寸和现有归一化坐标没有改变。
- 拔掉 NativeMetal 或启用 `plj110_present_cpu_copy=1` 后仍回到现有 CPU 路径。

帧率比较使用加权而不是窗口算术平均。`presented_fps` 只是软件呈现计数，不能写成
panel fps。GPU 优化也不能只报告平均值，必须同时给出 p95 和最大值。D1 的同一 boot
A/B 用于选路，E1 的冷启动新日志用于最终验收，两者不能互相替代。

## 6. 构建与设备边界

D1 只包含已经实现的 mode 0/1、显示几何和观测，不需要改变 NativeMetal 插件 ABI，
因此优先构建内核候选即可，不写 mailbox。只有 P1.5 的 producer 表或 P3/P4 改变
submission/present ABI 时才升级为“内核加插件”候选；届时插件 revision 和内核
allowlist 必须一起更新，mailbox 与 `boot.img` 必须来自同一 revision，不能用旧
插件搭配新内核测 NativeMetal 模式。

本轮纯内核产物是 `plj110/out/display-d22-check2/kernel.development.plj110`，
32,548,232 B，SHA-256
`721a837e177ad0998da38bed9b3d2876b4afea4c02f184ccd67c73f990cf0d0f`。
该产物只证明编译成功，不能写成已启动或已验证布局。

设备候选是 `plj110/out/apfs-display-d22-d1/boot.img`，15,765,504 B，SHA-256
`8ad15898b574f2f54b46cf38f71f935524addbcc5aefd02f414899f704f961de`。它使用
上述内核、`plj110/build/boot-device.json`、`plj110gt=1` 和默认 `plj110_ui=1`，没有改变
NativeMetal 插件 revision 或 allowlist。`verify_fill.py --fill 1 --island 1`
已经验证 boot/Image/payload/ADT hash 链、`1125x2436` canvas、2556 artwork
subtype 和 587 B boot args。它仍未写入设备，不能写成已启动、布局已正确或状态栏
已验收。

本轮 NativeMetal `run_host_checks.sh` exit 0：schema 355 layout rows、C ABI
79 函数/31 records、Rust 65+163+1+3 tests、kernel v2 fixture 和 record header
fixture 全部通过。脚本因本机没有 Mesa source/build 跳过了 `mali_v14.rs` 再生
和 compiler 测试，这两项不能记为已运行。

候选构建使用新的 `--name`，不覆盖 `plj110/out/` 中既有镜像：

```sh
python3 -I plj110/build/prepare-local.py --check
sh plj110/metal/NativeV2/tools/run_host_checks.sh
export DEVELOPER_DIR=/Users/tosasitill/Downloads/Xcode.app/Contents/Developer
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
export CXX="$(xcrun -f clang++)"
export CC="$(xcrun -f clang)"
python3 -I plj110/display/test_cadence.py
python3 -I plj110/display/test_display_mode.py
python3 -I plj110/display/test_fill.py
python3 -I plj110/display/test_display.py
python3 -I plj110/display/test_ui_env.py
python3 -I plj110/build/prepare-local.py --check
python3 -I plj110/display/verify_fill.py plj110/out/apfs-display-d22-d1 \
  --kernel plj110/out/display-d22-check2/kernel.development.plj110 --fill 1 --island 1
```

完整设备候选按 `plj110/build/boot-device.json` 生成。若插件二进制有变化，先生成新的
`plj110/out/<name>`，再用同一 revision 的 mailbox 和完全 device 配置打包：

```sh
env PLJ110_HOMEBREW=/opt/homebrew /opt/homebrew/bin/python3.15 -I \
  plj110/build/scripts/build-usb-prelink.py <candidate> --apfs \
  --root-manifest <manifest> \
  --boot-config plj110/build/boot-device.json \
  --boot-arg plj110_apfs=1 --boot-arg plj110_bt_root=1 --boot-arg plj110_usb=3 \
  --boot-arg plj110_metal_native=1 --boot-arg plj110gt=1
```

以上只是构建模板。D1 和 E1 分别使用新的 `--name`，不得覆盖已有候选。真正刷写
mailbox、`boot_b`、重启和采集新日志仍需按该次操作的设备授权执行。不得把 P3/P4
的代码存在、D1 中短暂可运行或构建成功写成显示已经稳定零拷贝。

## 7. 548 聚合复现

原始日志在 Git 外。下面的脚本按 2 s 窗口的 `copies/jobs` 权重聚合，避免把窗口均值
再做算术平均：

```sh
python3 - /path/to/548.txt <<'PY'
import re
import sys

cadence = []
render = []

with open(sys.argv[1], errors="replace") as capture:
    for line in capture:
        match = re.match(r"\[\s*(\d+\.\d+)\]", line)
        if not match:
            continue
        timestamp = float(match[1])
        values = {
            name: int(value)
            for name, value in re.findall(r"(\w+)=(\d+)", line)
        }
        if "PLJ110 DISPLAY cadence: target=" in line and "copies" in values:
            cadence.append((timestamp, values))
        elif "PLJ110 RENDER timing:" in line:
            render.append((timestamp, values))

start, end = 24.915, 316.889
active = [
    (timestamp, values)
    for timestamp, values in cadence
    if start <= timestamp <= end and values["copies"]
]
jobs = [
    (timestamp, values)
    for timestamp, values in render
    if start <= timestamp <= end
]

def weighted(rows, weight, field):
    total = sum(row[weight] for _, row in rows)
    return sum(row[weight] * row[field] for _, row in rows) / total

print("present windows", len(active))
print("presentations", sum(row["copies"] for _, row in active))
print("present avg us", weighted(active, "copies", "copy_avg_us"))
print("gpu_defer ticks", sum(row["gpu_defer"] for _, row in active))
print("gpu jobs", sum(row["jobs"] for _, row in jobs))
print("pre_cache avg us", weighted(jobs, "jobs", "pre_cache_us"))
print("wait avg us", weighted(jobs, "jobs", "wait_us"))
PY
```

期望输出：

```text
present windows 133
presentations 7097
present avg us 3034.9325066929687
gpu_defer ticks 4651
gpu jobs 8875
pre_cache avg us 2651.182535211268
wait avg us 1728.8914929574466
```

## 8. 仍未证明

- 548 没有逐帧 producer 或 present 关联，不能把全局 `wait_us` 直接分配给可见帧。
  本次代码建立了每层 producer sequence，但尚未上机证明配对率和正确性。
- `gpu_defer=4651` 不能换算成毫秒、掉帧或帧率。
- 548 没有 native scan-out 入队、实际 flip 或 DSI 传输完成记录。
- CA 是否调用 `presentDrawable:`，以及它在当前桌面上的调用频率，尚未取证。
- `Device::inner` 争用、跨流等待和同步 `OP_CACHE` 的实际关键路径占比尚未测量。
- 持续交互时 DSI BUSY 与 TE 的真实余量，以及每帧可接受的 GPU scale 时间，尚未测量。
- 1125×2436→1256×2760 双轴拉伸的字符清晰度、边缘和触控误差尚未上机验收。
- 375×812 pt 是否让 20H392 的 Safe Area、拨号和状态栏完全回到原生值尚未验收；
  目前只能确认画布尺寸与 D22 / iPhone X 原生相同。
- 状态栏 50 px 位移在 812 pt 画布下是否仍合适尚未验收；先恢复 hook，再按 D1
  日志和视觉结果决定是否只改常量。
- MT6993 RSZ 的当前 LK 配置、寄存器顺序、SMMU 映射和可安全复用的寄存器范围仍需
  离线对照原厂源码后才能实施。
