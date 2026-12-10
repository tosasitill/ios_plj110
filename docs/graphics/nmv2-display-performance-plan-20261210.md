# NativeMetal 显示帧率瓶颈与修复计划（2026-12-10）

状态：离线调研。没有修改生产代码，没有构建、CI、mailbox 或设备操作。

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
- 548 启动参数含 `x9g=61`，即 fence poll、GPU 完成呈现、touch、double buffer 和
  UI boost 均开启；`x9gt` 关闭。548 的 `pairs=0`，所以现有 GPU job 日志也没有可用于
  逐帧关联的键。

## 2. 结论

### 2.1 当前呈现等待的是全局 FIFO，不是帧自己的 GPU 完成

**CODE** `swap()` 在替换待显示记录时，把当时的全局异步队列入队水位写进
`fPendSeq`。`x9TryPresentLocked()` 随后要求全局完成水位追上这个值，才允许复制和呈现。
它甚至在注释中明确说明，该快照不能证明哪些 job 属于这一帧。

相关代码：

- [SweetFramebuffer.cpp swap()](/Users/tosasitill/ios_plj110/x9/kernel/src/iokit/Kernel/arm/SweetFramebuffer.cpp:1804)
- [SweetFramebuffer.cpp x9TryPresentLocked()](/Users/tosasitill/ios_plj110/x9/kernel/src/iokit/Kernel/arm/SweetFramebuffer.cpp:1385)
- [SweetX9RenderEngine.inc 异步完成水位](/Users/tosasitill/ios_plj110/x9/kernel/src/iokit/Kernel/arm/SweetX9RenderEngine.inc:1599)

这条依赖有两个问题。全局水位会等待在这个帧以后排入、但与屏幕内容无关的任务。
它也不能在没有 producer token 的情况下证明该 IOSurface 的最后一次 GPU 写已经完成。
因此应先建立逐帧 producer fence，再用它替换 `fPendSeq` 的行为，而不是只优化轮询间隔。

### 2.2 GPU 等待和缓存维护都在关键路径上

**DEVICE** 24.915–316.889 s 的 127 个 `X9 RENDER timing` 窗口共有 8,875 个
job。按 job 数加权的均值为：

| 阶段 | 全段 | 292.9–315.8 s 后段 |
|---|---:|---:|
| `pre_cache_us` | 2,651 µs | 5,117 µs |
| `wait_us` | 1,729 µs | 2,327 µs |

这里 `wait_us` 包含 GPU pickup、执行和完成通知，`pre_cache_us` 是提交前的 CPU
缓存维护。后段前者变小、后者明显变大，说明只盯 GPU 等待会漏掉同样位于关键路径的
缓存工作。548 没有开 `x9gt`，所以不能拆分 `wait_us` 中的 pickup、exec 和 notice。

**CODE** Rust 设备路径还有三个待测串行点：

- `Device::submit()` 在跨子队列或混合流提交前等待此前 timeline 完成。
- `fence_wait()` 持有 `Device::inner` 锁并调用可能阻塞的 `kernel_wait()`。
- CS slot 和资源范围通过同步 `OP_CACHE` 调用维护。

相关代码：

- [device.rs submit()](/Users/tosasitill/ios_plj110/x9/metal/NativeV2/rust/x9nm-ffi/src/device.rs:565)
- [device.rs OP_CACHE](/Users/tosasitill/ios_plj110/x9/metal/NativeV2/rust/x9nm-ffi/src/device.rs:609)
- [device.rs fence_wait()](/Users/tosasitill/ios_plj110/x9/metal/NativeV2/rust/x9nm-ffi/src/device.rs:1131)

**INFERENCE** 如果多个线程在 `fence_wait()` 期间争用 `inner`，短 job 的提交也会被
一个长等待挡住。是否实际发生只能由 P0 的锁等待时间和提交延迟证明，不能从源码直接
判定。

### 2.3 548 的桌面仍在做 CPU 全屏绘制和横向缩放

**CODE** 桌面逻辑画布是 1242×2760。`presentFill()` 在 CPU 上绘制各层，随后
`x9_fill_expand()` 以像素中心规则扩展到 LK 的 1256×2760、5120 B stride slot。

相关代码：

- [SweetFramebuffer.cpp presentFill()](/Users/tosasitill/ios_plj110/x9/kernel/src/iokit/Kernel/arm/SweetFramebuffer.cpp:2693)
- [X9DisplayGeometry.h x9_fill_expand()](/Users/tosasitill/ios_plj110/x9/kernel/src/iokit/Kernel/arm/X9DisplayGeometry.h:71)

**DEVICE** 24.915–316.889 s 内，133 个有呈现的 2 s 窗口共记录 7,097 次呈现。
按次数加权的 `copy_avg_us` 为 3,035 µs。该计数覆盖进入 `present()` 到返回的显示
呈现阶段，日志名容易让人误以为它只是一次 memcpy。同期 `gpu_defer` 合计为 4,651 个
tick。它是 cadence tick 的延后计数，不是帧数，也不是等待时长。

**DEVICE** 41 条抽样 `X9 FILL frame` 全部为 `drawn=1 refused=0`。548 的桌面样本
以单全屏层为主，存在一条来源为 layer 1 且 Alpha 抽样不完整的记录。这个样本不足以
把多层透明合成直接套进首版零拷贝。

### 2.4 现有 NativeMetal scan-out 没有在 548 接管桌面

**DEVICE** 548 只有一条初始化记录
`X9 SCANOUT: native scan-out ON slots=32 ...`。没有 `present queued`，没有
`flip`。因此 `X9 SCANOUT ... ON` 不能当作硬件验收。

**CODE** 当前 drawable 为 1242×2760，scan-out 目标是 1256×2760。present 分类只接受
尺寸完全相同的 `ZERO_COPY` 或同尺寸 `RESOLVE`，所以现有路径无法直接处理这个
横向 14 像素的差异。`presentDrawable:` 是否被 CoreAnimation 实际调用也没有在 548
留下证据。

相关代码：

- [present.rs classify_source()](/Users/tosasitill/ios_plj110/x9/metal/NativeV2/rust/x9nm-ffi/src/device/present.rs:369)
- [X9NMV2Present.mm](/Users/tosasitill/ios_plj110/x9/metal/NativeV2/objc/X9NMV2Present.mm:94)
- [X9DisplayBackend.inc pool_queue()](/Users/tosasitill/ios_plj110/x9/kernel/src/iokit/Kernel/arm/X9DisplayBackend.inc:512)

### 2.5 120 Hz 下每次呈现的显示预算很窄

**DEVICE** 启动时采样为 TE 周期 8,298 µs、DSI 帧推送 BUSY 7,815 µs，余量约
483 µs。这个样本证明传输能纳入一次刷新，不证明持续动画或迟到帧的安全余量。

**CODE** 现有 GUI 两阶段提交先清除旧 TE，再等 fresh TE 启动。scan-out 的第二阶段
由下一次 vsync workloop 推进。当前仅以 DSI BUSY 和 armed 状态判断，不足以证明
一次传输完成，也不能安全复用 panel 正在读取的 slot。

## 3. 最小上机方案

目标是 **2 次刷机**。第一次把观测、逐帧 fence、CPU fallback、GPU 缩放和直出候选
装进同一个诊断候选，用运行时模式在同一个 boot 内做 A/B。第二次以第一轮选出的路径
默认启动，完成冷启动和最终验收。P0–P4 是离线实现工作流，不再是上机轮次。

### 3.1 D1：单次诊断总包

所有模式共用同一个内核、NativeMetal 插件 revision、allowlist、mailbox 和
`boot.img`。启动默认进入 mode 0，实验路径只能由 root 运行时切换，不能自动进入。

| mode | 呈现路径 | 用途 |
|---:|---|---|
| 0 | 现有全局 FIFO 水位加 CPU 全屏复制 | 同 boot 基线 |
| 1 | IOSurface producer fence 加 CPU 全屏复制 | 单独评价逐帧 fence |
| 2 | producer fence 加 GPU 缩放到 1256 slot | 删除 CPU 全屏复制 |
| 3 | producer fence 加 1242 居中直出 | 无缩放零拷贝候选 |
| 4 | producer fence 加 MT6993 RSZ 直出 | 仅静态映射完成时编入，默认禁用 |

增加只读统计和 root 诊断开关 `debug.x9_display_mode`。sysctl handler 只写一个原子
mode 请求并唤醒显示 workloop，真正的切换在现有显示 workloop 内完成，避免从 BSD
sysctl 线程反向持锁。切换状态机按以下顺序执行：

1. 停止接受新 present，保留最后一个完整帧。
2. 等当前 armed 提交和 DSI 传输结束，不再启动新的 START。
3. 释放实验 slot，把 panel 父地址恢复为 canonical slot 0。
4. 等待两个 fresh TE，再启用目标 mode。
5. 任一步失败、三个刷新内没有 START 或没有完成状态时回到 mode 0。

mode 0 必须始终可用。实验模式不会写 GPT、切换 slot 或自动重启。mode 3 放在
mode 0–2 测完之后，mode 4 放在最后。若显示失去响应但 SSH 仍存活，先切回 mode 0
并保存日志。若整机失去响应，停止后续实验，不在同一轮继续重试。

### 3.2 D1 单次运行顺序

启动后等待 60 s，让首帧编译和后台缩略图工作离开窗口。先按
`0 → 1 → 2 → 2 → 1 → 0` 每档 30 s 执行。每档使用相同的
“滑动 10 s、开关 App 10 s、相册 10 s”混合场景，档间等待 10 s，使上一档的队列、
slot 和缓存回落。两轮 A/B 可以减少暖机、热降频和后台任务顺序带来的偏差。

mode 3 在两轮完成后单独测试 30 s。若 mode 3 可用，直接在同一 boot 内再做一次
`3 → 0 → 3` 切换，确认释放和回退。mode 4 只有静态寄存器、SMMU 和像素路径均已完成
离线核对时才加入同样的测试，否则本次不编入。

D1 的结论只来自同一条新日志。至少需要：

- 90% 以上的全屏帧具有 `frame_seq → IOSurface → submission → present` 完整键。
- mode 1 的显示帧只依赖自己的 producer fence，不依赖全局入队水位。
- mode 2/3 没有在 producer fence 完成前改变可见 slot。
- 每个持续模式的 DSI BUSY 都没有超过对应 TE 周期，且没有新增欠载或超时。
- mode 3 的 0、1、7、8、1249、1255 列、Safe Area 和触控位置通过人工检查。

不满足逐帧配对时，本轮仍然保留原始计数器用于定位，但不能把 mode 1–4 的差异归因到
fence 或零拷贝。先在离线下修观测，下一次启动再同时承担最终候选验证。

### 3.3 E1：最终候选的一次冷启动

从 D1 选择满足正确性、稳定性和像素验收的最快 mode，将其设为唯一默认路径，同时保留
现有 CPU fallback 和显式 kill switch。诊断 sysctl 可以在 E1 保留一段时间，但默认值
不再依赖用户操作。

E1 是新的冷启动候选，也是最终验收，不额外安排“预热候选”或“默认开启候选”。启动后
等待 60 s，依次执行桌面滑动、App 开关和相册各 30 s。随后在同一 boot 内切到 mode 0
跑一次 15 s 滑动，再切回默认模式，检查 fallback 和恢复。只要默认路径、冷启动、
fallback 和视觉/触控均通过，不再为同一组参数刷第三次。

### 3.4 上机次数上限

| 轮次 | 必做内容 | 是否刷 mailbox / `boot_b` |
|---|---|---:|
| D1 | 全部模式、逐帧观测、像素和回退检查 | 是，一次 |
| E1 | 选中模式默认冷启动、三场景和 fallback | 是，一次 |

计划内为 2 次。第三次只在以下证据出现时讨论：D1 在完成 mode 0–2 前整机不可用，
没有产生可解析日志；或 E1 证明必须改用另一个独立的显示硬件路径。单纯 GPU scale
像素错误、逐帧配对缺失或 Rust 锁优化都先离线修复，并由 E1 一并验证。

## 4. 离线实施工作流

P0–P4 描述实现依赖和正确性门槛，不代表每项单独上机。P0、P1、P3 以及可安全编入
的 P4 候选在 D1 前一起完成 host 测试。P2 若不能在离线证明安全，就由 D1 的锁和
cache 样本决定是否进入 E1。

D1 前必须通过以下离线门槛，任何一项缺失都不消耗上机次数：

- `gen_schema.py --verify`、`check_ffi_header.py`、NativeMetal host checks 和 ABI
  size/alignment 断言全部通过。
- 用模拟记录覆盖 mode 0–3 的切换、旧帧替换、submission 失败、context 关闭、
  shadow writeback、slot 冲突和连续回退，不允许死锁或丢失 fallback。
- 对 1242→1256 GPU 缩放和 1242 居中直出做黄金像素测试，覆盖左右边缘、行首、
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

D1 开启 `x9gt=1`，mode 0 保留现有 CPU presenter。混合场景和 E1 的三段场景都必须
由人工标出开始和结束时间。暂定配对门槛为至少 90% 的全屏 drawable 能精确关联到
producer 和显示事件。未达到时沿用 D1 日志离线修复，把修复放进 E1。

### P1：用帧生产 fence 替换全局 FIFO 门控

1. 复用 `X9RenderIOSurfaceRoot` 已登记的 backing、owner 和 generation。内核在接受
   `SwapEnd` 时验证 surface ID、plane、字节范围、owner 存活状态和代次。
2. root backing 在产生它的 submission 完成且交接成立后可读。shadow backing 必须
   等完成通知后的 writeback 完成。不得因为 IOSurface 对象仍存在就推定内容已就绪。
3. `x9TryPresentLocked()` 等待该帧的 producer fence，不再比较全局
   `enqueued/completed` 水位。GPU 完成定时器继续负责 fence 通过后的唤醒。
4. 定义失败和替换语义。submission 失败、context 关闭或 backing 代次不符时丢弃该帧
   并保留上一张完整帧。同一 surface 尚未显示就被重写时，必须要求新的 generation，
   不能把旧 swap 记录配到新内容。
5. P1 在 D1 的 mode 1 中保留 CPU presenter，与 mode 0 在同一 boot 内做单变量
   A/B。验收应先看到相关帧的 fence 与 GPU 完成完全对应，再看 present 延迟和
   defer 次数。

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

这一步保留一次 GPU 写入，但删除 `presentFill()` 的 1242×2760 CPU 绘制和
`x9_fill_expand()` 的横向扩展：

1. 从 548 的全屏单层样本开始，GPU 把 1242×2760 源按现有像素中心规则缩放到
   1256×2760 slot。输出 BGRA8 linear，stride 保持 5120。
2. 该 GPU pass 和帧的最终提交使用同一 submission。只有 producer fence 完成后才能
   把它交给面板。不能先显示目标 slot，再等待 scale pass。
3. 统一 slot 所有权。CPU presenter 当前可使用 slot 2，native pool 也可选择 slot 2。
   硬件路径启用时由显示 lease 独占 slot 2/3，slot 0 只作 canonical fallback。
4. 若 CA 不调用 `presentDrawable:`，由显示接入点生成同一个 GPU scale submission。
   D1 的观测必须回答实际接入点，不能把 `presentDrawable:` 当成已经存在的钩子。
5. 首版只接受单层、全屏、BGRA8、线性、单采样、无可疑 Alpha 的帧。其他帧继续走
   CPU fallback。这样可以把显示等待从 CPU 合成中分离，同时不扩展合成覆盖面。

如果 GPU scale 的 p95 加传输仍超过一个刷新周期，应优先减少 scale pass 的提交依赖，
而不是增加更多可显示 slot。当前只有两个可安全轮换的 LK slot，超过两帧在途只会增加
覆盖风险。

### P4：端到端零拷贝

P3 通过后再让显示 DMA 直接读取生产者 backing。按风险从低到高保留两个候选：

1. **居中直出。** 1256 窗口读取 1242 源，左右保留 14 像素，不改变 414×920 pt
   逻辑尺寸和触控归一化。若视觉和几何验收通过，这是最少的显示路径。需要处理取址
   对齐和左侧非对称 padding，不能把一个偏移写进两套坐标系。
2. **MT6993 OVL/RSZ 缩放。** 面板直接读取 1242 源，由显示硬件缩放到 1256 输出。
   原厂 `mt6993-disp-rsz`、OVL 和 DSI 源码已经证明该 SoC 有独立 RSZ、TE 和 frame
   done 路径，但当前 X9 寄存器配置还没有完成静态映射。此候选能保持现有全屏视觉，
   但实现和取证成本更高。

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
| P0 | 逐帧配对率、各段 p50/p95/max、锁等待和 cache 调用 | 大量帧只能靠时间邻近猜测 |
| P1 | 显示帧与其 producer fence、submission、IOSurface generation 一致 | 任一 stale、失败帧或跨帧错配 |
| P2 | 帧 fence 不变，锁等待或 full fallback 有明确下降 | 用降低安全顺序换吞吐 |
| P3 | 全屏单层路径 CPU 呈现计数为 0，`X9 FILL frame` 只出现在 fallback | 显示目标 slot 先于 scale 完成 |
| P4 | `SCANOUT present queued`、`flip`、TE、DSI START 和传输完成同帧可查 | 只有 `SCANOUT ON`，或只有 BUSY 清零而无完成证据 |

显示侧还要单独检查：

- 每次持续传输的 DSI BUSY 不超过对应 TE 周期。启动样本的约 483 µs 余量不能替代
  连续场景数据。
- `timeouts`、TE 超时、欠载和 `superseded` 没有新增异常。
- 0、1、7、8、1249、1255 列和上下边缘的图案一致，状态栏、键盘、Safe Area 没有
  横向错位。
- 触控点与视觉位置一致，414×920 pt 逻辑尺寸和现有归一化坐标没有改变。
- 拔掉 NativeMetal 或启用 `x9_present_cpu_copy=1` 后仍回到现有 CPU 路径。

帧率比较使用加权而不是窗口算术平均。`presented_fps` 只是软件呈现计数，不能写成
panel fps。GPU 优化也不能只报告平均值，必须同时给出 p95 和最大值。D1 的同一 boot
A/B 用于选路，E1 的冷启动新日志用于最终验收，两者不能互相替代。

## 6. 构建与设备边界

D1 同时包含观测和所有可切换模式，因此一开始就按“内核加插件”的完整候选构建。
若改变 `X9RenderIOSurfaceRoot`、submission、present ABI、诊断 sysctl 或 plugin
side 入口，插件 revision 和内核 allowlist 必须一起更新，mailbox 与 `boot.img`
必须来自同一 revision。不能用只有内核更新、插件仍是旧 revision 的组合测任何
NativeMetal 模式。

候选构建使用新的 `--name`，不覆盖 `x9/out/` 中既有镜像：

```sh
python3 -I x9/build/prepare-local.py --check
sh x9/metal/NativeV2/tools/run_host_checks.sh
DEVELOPER_DIR=/Users/tosasitill/Downloads/Xcode.app/Contents/Developer \
  SDKROOT=/Users/tosasitill/Library/Developer/X9-Xcode-15.0.1.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX14.0.sdk \
  python3 -I x9/display/test_cadence.py
```

完整设备候选按 `x9/build/boot-device.json` 生成。若插件二进制有变化，先生成新的
`x9/out/<name>`，再用同一 revision 的 mailbox 和完全 device 配置打包：

```sh
env X9_HOMEBREW=/opt/homebrew /opt/homebrew/bin/python3.15 -I \
  x9/build/scripts/build-usb-prelink.py <candidate> --apfs \
  --root-manifest <manifest> \
  --boot-config x9/build/boot-device.json \
  --boot-arg x9_apfs=1 --boot-arg x9_bt_root=1 --boot-arg x9_usb=3 \
  --boot-arg x9_metal_native=1 --boot-arg x9gt=1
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
        if "X9 DISPLAY cadence: target=" in line and "copies" in values:
            cadence.append((timestamp, values))
        elif "X9 RENDER timing:" in line:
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
- `gpu_defer=4651` 不能换算成毫秒、掉帧或帧率。
- 548 没有 native scan-out 入队、实际 flip 或 DSI 传输完成记录。
- CA 是否调用 `presentDrawable:`，以及它在当前桌面上的调用频率，尚未取证。
- `Device::inner` 争用、跨流等待和同步 `OP_CACHE` 的实际关键路径占比尚未测量。
- 持续交互时 DSI BUSY 与 TE 的真实余量，以及每帧可接受的 GPU scale 时间，尚未测量。
- 1256 物理直出方案和 1242 居中方案的用户可见差异尚未验收。
- MT6993 RSZ 的当前 LK 配置、寄存器顺序、SMMU 映射和可安全复用的寄存器范围仍需
  离线对照原厂源码后才能实施。
