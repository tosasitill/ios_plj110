# D22 显示恢复、CSG 生命周期与点对点布局重新规划（2026-12-11）

状态：离线实现、本地内核编译、候选打包与离线校验完成，尚未上机。设备已恢复
Android，本轮没有新的刷机、重启、写 mailbox 或读取 iOS 设备状态。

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
  `X9 METRICS join: shown_gpu_seq=33 gpu_enqueued=33 gpu_completed=33`。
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

`X9CSFRenderGroup` 新增 `started`。只有成功 START 或 RESUME 后的 group 才允许
进入完整 STOP/TERMINATE 路径。group 配置后从未 START 时，关闭前先检查：

- resident epoch 一致且 session healthy
- global CSG REQ/ACK 的 fatal 位为零
- CSG group REQ/ACK state 为零
- 三条 stream REQ/ACK state、fault 和 OOM 位为零

全部满足才直接释放私有 slot，不向 firmware 发送没有对应 START 的 STOP。任一条件
不满足就保留 group，并把 context 标成不可用，避免误释放可能仍有硬件状态的 slot。
已经 START 的 group 继续使用原 STOP/TERMINATE 和 fail-closed 逻辑。

主机回归编译同一份 `X9CSFRenderQueue.cpp`，覆盖从未 START 的安静 group、状态不安静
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

| `debug.x9_fill_layout` | 行为 | 输出 |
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
- `kern.x9_ui_note` 状态栏串口诊断
- 默认 `center`、同 boot 可切 `stretch` 的 `debug.x9_fill_layout`

D2 在同一 boot 内完成以下顺序：

1. 启动后等待 30 秒，确认 GPU sequence 已增长，保存
   `X9 DISPLAY LAYOUT`、`X9 UI USER` 和 CSG close 结果。
2. 保持 `center`，检查桌面、状态栏、拨号、设置、键盘弹出和输入。
3. 执行 `sysctl -w debug.x9_fill_layout=0`，检查清晰度、状态栏、触控和呈现计数。
4. 切回 `center`，再做一次键盘与拨号检查，确认布局切换可逆。
5. 只有整机仍可交互时才继续滚动和相册场景。若键盘再次冻结，保留日志并停止实验。

D2 的通过条件：

- 空 group 关闭路径出现 `release without STOP/TERMINATE`，没有新的 ACK timeout。
- `shown_gpu_seq` 明显超过 33，GPU 会话在 30 秒和键盘操作后仍可提交。
- `AegirPoster` 不再形成每 5–10 秒的 crash/relaunch 循环。
- `X9 UI USER` 同时出现 constructor、hook installed 和 shifted 结果。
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
