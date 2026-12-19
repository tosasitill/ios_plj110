# D22 显示恢复、CSG 生命周期与点对点布局重新规划（2026-12-11）

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

550 已启动 D2 并验证居中输出和状态栏注入。第 7 节记录实机结果与后续修复，
前六节保留从 549 到 D2 的设计与当时的验收计划。
551 的 GPU 故障边界、全屏清晰度方案与最新上机顺序见
[551 实机后续](551-gpu-native-panel-20261211.md)。

本文接续 [NativeMetal 显示帧率瓶颈与修复计划](nmv2-display-performance-plan-20261210.md)。
549 实机日志改变了优先级。GPU 会话在启动早期被一个从未 START 的 CSG group
关闭动作熔断，后续 GPU 提交与 IOSurface import 全部停摆。此时继续调 GPU wait 或
零拷贝无法得到可归因的样本。下一轮先验证 CSG 生命周期修复，再用同一 boot 的
runtime sysctl 比较点对点与拉伸布局。

## 1. 证据

- **DEVICE** `~/549.txt`，3,711,751 B，SHA-256
  `193ad348ab0d4d61b9e25483937eb3c0b493aec98a3d1b097c2744e7b8f049c7`。
- **DEVICE** 18.606 s，`AegirPoster[252]` 在发布 Metal device 后收到 `SIGABRT`。
- **DEVICE** 19.607 s，slot 3 的空 group 关闭发出 stream STOP。CSDB 为
  `REQ=7 ACK=0`，三条 stream 的 REQ/ACK/FAULT/FATAL 全零，等待 ACK 超时。
- **DEVICE** 同一时刻日志记录
  `group_uncertain=1;retain session`，随后是
  `session not ready ... uncertain=1`、`IOSurface import refused`，以及持续的
  `PLJ110 METRICS join: shown_gpu_seq=33 gpu_enqueued=33 gpu_completed=33`。
- **DEVICE** 19.6 s 以后 CPU 呈现仍以约 60 fps 工作，`copy_avg_us` 约
  2.0–3.2 ms，`tagged` 基本为 0，`global_fallback` 等于层数。画面来源是
  `presentFill()`，所以“似乎不是 GPU 渲染”与日志一致。
- **DEVICE** 168 s 后呈现开始断续。168.403 s、168.916 s 等时刻
  `AegirPoster` 再次启动并因 device open refused 退出。193.381 s 起改为
  `extension check-in timeout`，约每 5 秒复现。208.469 s 后 CPU 呈现长期为 0，
  210.556 s 出现整机任务采样，随后日志结束。
- **DEVICE** 用户观察到打开键盘后卡死。日志没有键盘专用标记，因此这里只把
  168 s 后的呈现中断、`AegirPoster` 重启和扩展超时作为相关现象，不宣称已经证明
  键盘事件本身触发内核死锁。

## 2. 空 group 关闭修复

`PLJ110CSFRenderGroup` 新增 `started`。只有成功 START 或 RESUME 后的 group 才允许
进入完整 STOP/TERMINATE 路径。group 配置后从未 START 时，关闭前先检查：

- resident epoch 一致且 session healthy
- global CSG REQ/ACK 的 fatal 位为零
- CSG group REQ/ACK state 为零
- 三条 stream REQ/ACK state、fault 和 OOM 位为零

全部满足才直接释放私有 slot，不向 firmware 发送没有对应 START 的 STOP。任一条件
不满足就保留 group，并把 context 标成不可用，避免误释放可能仍有硬件状态的 slot。
已经 START 的 group 继续使用原 STOP/TERMINATE 和 fail-closed 逻辑。

主机回归编译同一份 `PLJ110CSFRenderQueue.cpp`，覆盖从未 START 的安静 group、状态不安静
的 group，以及已 START group 的完整 teardown。

## 3. 原生尺寸与点对点布局

20H392 `MobilePhone` 的 `PHUIConfiguration screenSize` 已从真实 binary 反汇编确认：

| 屏幕长边 | `PHUIConfiguration` style |
|---:|---:|
| 2436 | 4 |
| 2688 | 5 |
| 2778 | 14 |
| 2796 | 14/15 |

1256×2760 面板没有对应的原生 iPhone UI 尺寸。1125×2436 是维持 D22 style 4 和
拨号布局的正确逻辑画布，但它与面板尺寸不同。旧输出把 1125 列拉伸到 1256 列，
把 2436 行拉伸到 2760 行，共重复 131 列和 324 行。整数双轴拉伸造成了重复像素、
字体边缘变形和用户看到的模糊。

新实现保留 1125×2436 UIKit 画布和 `MobilePhone` style 4，提供两种输出：

| `debug.plj110_fill_layout` | 行为 | 输出 |
|---:|---|---|
| 0 | 原像素中心拉伸 | 铺满 1256×2760 |
| 1 | 点对点复制到中央 | 左 65、右 66、上 162、下 162 像素黑边，默认 |

`center` 第一次使用一个 slot 时只清四条边框带，约 2.94 MB，之后每帧只覆盖
1125×2436 内容区。内容读写各约 10.96 MB，每帧约 21.9 MB，原拉伸路径约
24.8 MB。这个变化的主要收益是清晰度和稳定几何，单次呈现搬运量只减少约 2.9 MB。
CPU 图层合成仍存在。

HID 使用同一布局状态。黑边触控夹到最近逻辑边缘，内容区按
`(physical - origin + 0.5) / logical_extent` 转换。运行时应先切换显示布局，再比较
触控位置。切换发生在显示 workloop，layout sysctl 只发布 request，旧布局在切换完成前
仍保持有效。

视觉代价是矩形边界和上下黑边。状态栏整体随画布下移 162 像素，状态栏 dylib 的
50 像素内部位移仍会叠加。D2 必须分别记录 `center` 与 `stretch` 的实际观感，再决定
是否保留 50 像素桥接位移。不能仅凭逻辑尺寸推断状态栏已经对齐面板开孔。

## 4. GPU wait 与零拷贝的重新排序

549 无法支持“当前主要瓶颈是 GPU wait”这一归因。占主导的现象是 GPU 会话在
19.6 s 后完全不可用，显示继续走 CPU。健康 GPU 会话下的 wait 分布应在新日志中重新
采样。零拷贝也必须在 producer 与 scan-out 都能看到同一帧后才进入候选。

新的离线顺序如下：

1. **G0，恢复会话。** 验证空 group 关闭不再产生 ACK timeout。门槛是
   `shown_gpu_seq`、`gpu_enqueued`、`gpu_completed` 在 30 秒后继续增长，
   `session not ready` 和 `IOSurface import refused` 不反复出现。
2. **G1，建立健康基线。** 在同一 boot 的 `stretch` 与 `center` 下各采集桌面滚动、
   拨号、键盘和相册。记录 CPU present、GPU wait、cache、fence 覆盖率、TE/DSI
   busy 和 `AegirPoster` 是否重启。此时不改 submission ABI。
3. **G2，精确 producer。** 前端提交携带本批实际引用的 IOSurface producer 表。
   内核只给该表打 fence，`SwapEnd` 采样 surface seed。90% 以上全屏 drawable 必须
   能精确关联，未标记层继续走保守 fallback。
4. **G3，删除 CPU 合成和复制。** `center` 已经有可直接使用的
   `1125×2436` 源和固定 `65,162` 目标位置。先做同尺寸 GPU blit 到 panel-sized
   slot，保留两个 LK slot 和显式 CPU fallback。若 GPU blit 与传输仍超一个刷新，
   再考虑显示硬件直读 source backing。
5. **G4，端到端直出。** 只有 slot 所有、DSI 完成和 surface 复用都闭合后才让
   面板直接读取生产者 backing。该阶段需要 panel window/ROI 或 MT6993 OVL/RSZ
   寄存器映射，当前没有实现。

这个顺序把“等待什么”与“从哪块内存扫描”分开。G2 解决无关 job 拖延，G3 解决 CPU
全屏写，G4 才删除最终合成副本。

## 5. 最少上机方案

下一次上机 D2 只刷一个新的 `boot_b` 候选，内核包含：

- 空 group 静默关闭修复
- `kern.plj110_ui_note` 状态栏串口诊断
- 默认 `center`、同 boot 可切 `stretch` 的 `debug.plj110_fill_layout`

D2 在同一 boot 内完成以下顺序：

1. 启动后等待 30 秒，确认 GPU sequence 已增长，保存
   `PLJ110 DISPLAY LAYOUT`、`PLJ110 UI USER` 和 CSG close 结果。
2. 保持 `center`，检查桌面、状态栏、拨号、设置、键盘弹出和输入。
3. 执行 `sysctl -w debug.plj110_fill_layout=0`，检查清晰度、状态栏、触控和呈现计数。
4. 切回 `center`，再做一次键盘与拨号检查，确认布局切换可逆。
5. 只有整机仍可交互时才继续滚动和相册场景。若键盘再次冻结，保留日志并停止实验。

D2 的通过条件：

- 空 group 关闭路径出现 `release without STOP/TERMINATE`，没有新的 ACK timeout。
- `shown_gpu_seq` 明显超过 33，GPU 会话在 30 秒和键盘操作后仍可提交。
- `AegirPoster` 不再形成每 5–10 秒的 crash/relaunch 循环。
- `PLJ110 UI USER` 同时出现 constructor、hook installed 和 shifted 结果。
- `center` 下存在严格单像素副本，黑边位置为 65/66/162/162，触控点与视觉一致。
- `stretch` 可回退，切回 `center` 后不残留拉伸像素。

E2 是一次最终冷启动，只在上机证据选择出稳定路径后进行。E2 把选中布局设为默认，
验证冷启动、键盘、拨号和 fallback。若 G2 尚未完成离线门槛，E2 不包含 GPU blit
或直出，也不为这些未就绪路径增加单独的设备轮次。

## 6. 尚未证明

- 空 group 关闭修复只消除了 549 中观察到的确定熔断链。18.606 s 的首次
  `AegirPoster` SIGABRT 原因尚未定位，日志没有可用符号化栈。
- 键盘卡死与 GPU session disable 的因果关系仍属推断。D2 必须用新日志确认。
- `center` 的清晰度、黑边接受度、状态栏位置和触控映射尚未在设备上验收。
- 状态栏 dylib 的 constructor、UUID 检查、hook 和实际位移尚未通过串口确认。
- 健康 GPU 会话后的 wait、cache、fence 覆盖率和 DSI 余量尚无新样本。
- GPU blit、精确 producer 表和端到端直出均未实现，不能进入 E2 默认路径。

## 7. 550 实机结果与下一次验收

用户看到界面居中、外围显示日志，交互有卡顿。D2 从 16.273 s 进入 GUI，
按点对点布局轮换使用 slot 0 和 2，状态栏注入报告下移 50 原生像素。LK 日志
记录已清除原厂横幅 layer 的 13,877,248 B backing。XNU GUI 接管会静音屏幕控制台，
当时的可见边框只初始化为全零，缺少对同一提交 slot 的边框采样。

以 `~/550.txt` 的 6,879,909 B 快照为准，记录到 606.430 s：

| 观测 | 结果 |
|---|---|
| GPU 水位 | `shown_gpu_seq` 最高 2664，27–70 s 附近曾停顿。空 CSG 的无 START STOP 超时未再出现 |
| 200–218 s 的活动窗口 | 15.5–51.5 呈现帧/秒，CPU 合成与复制均值 2.10–2.55 ms，每个约 2 s 窗口有 19–62 次 GPU fence 延期、0 次 LK busy 延期 |
| 私有纹理 | 405 次 540 拒绝，其中 CollectionsPoster 365 次、WeatherPoster 40 次。500 有 6 次，来自 backboardd |
| 工作组 | 226 次尺寸不符。CollectionsPoster 182，PridePosterExtension 35，SpringBoard 7，mediaserverd 2 |
| AegirPoster | 47 次 SIGABRT，首次 18.790 s，最后一次 284.491 s。持续区间内约每 5 s 重启。静态符号落在 libc++ terminate、ObjC terminate 和 FrontBoardServices 串行队列，仍缺首个业务异常 |
| 空组回收 | 20.245–60.937 s 五次 quiet 之后 release refused。当时的释放条件仍要求 AS1 空闲，quiet 只检查目标 group 的状态 |

零呈现窗口也会出现在屏幕静止和熄屏区间。GPU 水位包含其他客户端的任务。
由此可确认 GPU 提交与 CPU 呈现共同存在，尚无法给每次卡顿分配 CPU、fence
与扩展重启的耗时份额。CPU 路径每次点对点输出仍搬运约 21.9 MB，额外还会
访问参与合成的图层。550 未单独标记键盘操作。

本轮离线变更：

- 点对点输出使用与控制台一致的 `0xff000000` 像素初始化边框。若淡出写回
  slot 0，下一次呈现重新初始化该 slot。少量边框采样记录
  `PLJ110 DISPLAY BORDER` 的 slot、像素不匹配数和控制台静音状态。采样访问 CPU
  映射，屏上是否仍有文字需实机观察。
- 可变工作组管线使用每次 dispatch 的工作组尺寸计算网格、填充 FAU 和
  Mali CSF `WG_SIZE`。固定尺寸继续校验。整组网格取整沿用现有语义。
- 从未 START 的 group 确认 quiet 后，先通过既有路径退下其他驻留 group，
  再释放 slot。如果 AS1 仍忙，在拆除私有存储前返回 busy。550 的五次
  拒绝与该条件相符，原日志未记录具体失败谓词。
- 500 和 540 在导入 IOSurface 前返回 nil，避免为必定失败的请求创建 root
  映射或 shadow。限频记录 FourCC、plane 数、尺寸、usage 和累计拒绝数。
  调用方可能继续重试。540 的完整纹理语义仍待实现。
- AegirPoster 的 plugin 记录 terminate 时的异常类型，再进入现有处理器。
  若触发路径没有活动 C++ exception，日志会报告空类型。

格式 540 的两个平面是 8 位 Y 和交错 CbCr，采样结果是 Cr、Y、Cb、1。
本机参考实现记录了 4:2:0 的中心采样，四个相邻色度对的权重为 9/3/3/1。
20H392 VideoToolbox 的 `_vtmtsBuildSource` 在 `0x194f6cb54` 把 540
加入源纹理选项，`_vtmtsBuildDestination` 在 `0x194f6e9e8` 把 540 加入
目标纹理选项。两处比较的 FourCC 分支包含 `420f`。选择器
`_selectFunctionConstantForMetalDevice` 查询 `MTLPixelFormatGetInfoForDevice`。
同版 Metal 的 540 格式查询在 `0x181a2573c` 进入 Apple1 capability 路径。
因此本轮保留此前给 MPS 使用的 Apple1/Apple2 声明。若为格式级能力做回退，
需先验证 VideoToolbox 会选择已有的分平面路径。

Mesa v14 的 `pan_sampled_texture_emit` 与线性 YUV planes 提供原始 RGB
identity 的采样参考，`emit_yuv_color_attachment` 提供双平面目标的写回参考。
应结合新日志的 FourCC 与 usage，验证两 plane 的尺寸、跨度、cache 可见性
和各自的 GPU VA。500 还需要 range 与 matrix。片段和计算绑定均需按实际访问
类型验证。静态可复核摘录来自本机 20H392 DSC 中的 VideoToolbox 与 Metal，
由 `xcrun llvm-objdump --macho --disassemble --no-show-raw-insn` 生成。

Mesa 同一提交的 `panvk_image_use_yuv_tex()` 对 v14 及以上返回 false，PanVK
按独立平面描述符绑定并在 shader 里重建颜色。VideoToolbox 的源和目标分支
也各包含压缩 FourCC，例如 `&8v0` 与 `&8f0`。现阶段的实现方案先限定
未压缩 `420v/420f`，按 `R8` 与 `RG8` 平面导入。新增 GPU 转换任务前需
明确同一 command buffer 内平面写入与读取的依赖，目标写回还需单独处理。

只安排一次合并的 iOS 启动验收。先确认 r2057 已发布、边框两 slot 采样及屏上
效果、Aegir 诊断和空组释放。随后依次检查拨号、键盘弹出与输入、桌面滚动和
壁纸。若键盘冻结，保存串口并结束。系统可交互时，在同一 `center` 布局和相同
滚动场景下对比 `debug.plj110_display_mode=0` 与 `=1`，同时取 `gpu_defer`、
`tagged/global_fallback`、交换到输出的延迟、CPU 合成与复制耗时。只有布局
仍需比较时才切 `stretch`。这轮样本用来决定先压缩 fence 范围还是做 GPU
到 panel slot 的同尺寸合成。直出要等生产者完成、slot 复用以及 DSI 完成协议闭合。

### 单张全屏 BGRA 的 CPU 搬运

封存的 550 日志中，22 个有详细记录的帧有 21 个命中单张全屏 BGRA，剩余帧
没有图层。命中时源行跨度为 4608 或 5120 B。居中路径可以一次读源，把同一组
像素同时写入逻辑画布和当前可写的面板 slot。逻辑画布保留，所以下一帧若
只有部分区域更新，仍从完整的上一帧合成。缩放、多图层、色序转换、局部更新
继续走通用路径。按完整画布计算，命中时省掉约 10.96 MB 的中间画布读取。

`center_fused` 报告命中帧数。`debug.plj110_fill_fused=0` 在相同居中布局下
切回两遍复制，`=1` 开启合并复制。先固定 `debug.plj110_display_mode` 比较 CPU
路径，再固定获选的 CPU 路径比较两个 fence 模式。记录同样滚动操作的命中率、
`copy_avg_us`、呈现帧数和延迟。两个对照都可在同一次 iOS 启动内完成。
