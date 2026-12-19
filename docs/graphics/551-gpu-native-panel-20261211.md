# 551 实机：GPU 掉线、全屏清晰度与 fastboot 收尾

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

551 运行 r2057，桌面居中且边框无可见日志。用户报告打开键盘后卡顿至几乎冻结。
两份 USB 原始记录留在仓库外；当时的文件校验与设备操作记录在整理前的 NOTES.md 交接里（NOTES.md 已于 2026-12-15 改写为短交接，旧内容用 `git log -S'<关键字>' -- NOTES.md` 追溯）。本文是 iOS 16.7.16（20H392，D22）时期的实机记录；当前主线是 iOS 27，见 [NOTES.md](../../NOTES.md)。

## 1. GPU fault 落在索引缓冲区边界

126.533 s，`backboardd` 提交 3301 时在 AS1 报
`AS1status=01d002c3 AS1addr=49c30000`。顶点／tiler 与片段两路均未越过各自
的命令流返回标记。驱动保留 DMA 和电源引用并将会话标为 `uncertain`。故障转储在
128.512 s 完成，随后 Metal 报 `device lost`、`backboardd` SIGABRT、GPU 水位停在
3533，CPU 呈现恢复。用户没有单独标记键盘时刻，无法确定键盘和 fault 的触发顺序。

按 `FT DUMP sub=… stream` 的起始地址和声明的 word 数核对 3300、3301 的命令流，
用 `FT CS` 的 MOVE48、MOVE32 更新寄存器状态，在 IDVS 绘制指令处查看 r48、r50、
r33、r35、r56。寄存器定义在
[mali_v14.rs](../../plj110/metal/NativeV2/rust/plj110nm-plan/src/mali_v14.rs)。

| 命令流 | 解码结果 |
| --- | --- |
| 3300 顶点／tiler | 未发现与 fault 地址重合的索引缓冲区末尾 |
| 3301 顶点／tiler | 13,039 个 word 连续，108 个 IDVS draw 引用同一索引缓冲区 |
| r48、r50、r56 | 基址 `0x49bf0000`，长度 `0x40000` B，UINT16 |
| r35、r33 | 名义读取末端 `(indexOffset + indexCount) × 2` 落在 `0x684c–0x3fea0` |
| 与 fault 的关系 | `0x49bf0000 + 0x40000 = 0x49c30000`，是缓冲区后第一个地址。名义读取最远还差 352 B |

NativeMetal 的直接 indexed draw 在编码前校验 Metal 的 offset、count 和资源长度。
本地 Mesa PanVK 的 `prepare_index_buffer` 同样把字节长度写入
`INDEX_BUFFER_SIZE`，`launch_draw` 单独写 `INDEX_OFFSET`。现有记录支持优先
追查这块索引缓冲区的硬件访问与映射寿命。还需区分映射或可见性不一致、描述符指到
意外资源和索引器读过尾部。此时加一页可读填充会失去区分这些情况的证据。

551 的 Rust 转储头里 `fault_addr=0x0`，与内核已看到的 AS1 地址脱节。
r2058 源码 `5c5860e5` 补通了这条观测链。内核用 `RenderFaultSnapshot` 一次读取
IRQ、MMU、MCU、GPU 以及 AS0/AS1 的 status/address，`render_submit_uncertain()`
把选中的 fault status/address 写入 `PLJ110RenderCompletion`，Rust 的
`kernel_wait()` 再把真实地址交给 `dump_failure()`，因此历史记录、立即失败的
completion 和 FT 的 `FADDR` 共用同一地址。记录首个故障时还输出
`PLJ110 RENDER FAULT`，并在 context 锁内扫描全部 live mapping，打印 fault 地址
所在区间或前后最近区间，以及 resource handle、GPU 区间、surface、imported 和
write-combined 属性。`0x49c30000` 若正是
`0x49bf0000 + 0x40000` 的尾部，下一份日志会直接给出该映射的 handle 和资源类别。

这次改动只补观测和 completion 回传。遇到硬件不确定仍设置 `c->disabled=true`
与 `resident->uncertain=true`，保留 AS/MCU/DMA/电源引用，不 reset、不 retry。
索引缓冲仍未增加填充或改变访问范围，因为现有证据还不能区分映射寿命、可见性、
描述符指向和索引器越界读取。

r2058 主机验证为 Rust 65/65、NativeMetal 355 schema rows 与
`plj110_render_v2_host`/record header 全部通过；Mesa compiler 套件因本地没有对应
build 目录按脚本跳过。候选
`plj110/out/gpu-fault-map-r2058-r1/boot.img` 为 16,240,640 B，SHA-256
`660fbd86f26edef641e78ac0c5d3c818731063f0fc541b188cd4438935fdbc7f`；
内核为 34,025,416 B，SHA-256
`056c871cba3f13b9866ae0d2dd58d6256f3ebd4d00fd1419992e7df5478304ed`。
配套 r2058 邮箱 identity 为
`872dd709897638c68c3e161e8a618d93daf0edf1725df330d48666e6a0232afb`。
这些只是主机候选结果，尚未上机。

另有 `chronod` 反复 SIGABRT，邻近 `sampler lodAverage` 拒绝，以及 SpringBoard 的
VideoToolbox `malformed batch: compute resource`。前者可继续核对 sampler 的 LOD
计算语义，后者目前合并了多个错误来源，应用具体绑定失败信息定位。这两条在 GPU
掉线前已经存在，现有日志无法把它们归到同一次 MMU fault。

主日志 207.040 s 前，71 个复制至少 15 帧的窗口共完成 6,608 次 CPU 呈现复制，
6,605 次命中合并复制，窗口 `copy_avg_us` 中位数 1,442 µs。该统计跨 GPU 故障前后。
故障所在的约 2 s 窗口有 97 次呈现、42 次 GPU fence 延期、0 次 LK busy 延期，
`copy_avg_us=1932`。GPU 失效后的零 fence 延期不代表瓶颈消失。健康运行的同场景
对照仍需分别记录 GPU 完成、CPU 复制和面板提交耗时。一次复现中若 GPU 再次失效，
先封存故障，不用其后窗口比较图形性能。

## 2. 全屏清晰度需要面板分辨率的最终渲染

现在按 1125×2436 像素点对点输出，面板 1256×2760，可见内容离左右边缘 65/66 px、
离上下边缘 162 px。549 的全屏路径在两轴使用最近邻，增加 131 列、324 行，
字形笔画会在不固定的位置变宽。双线性会平滑这种变化，但会软化原本锐利的笔画。
GPU 或显示控制器执行同样的缩放时也会产生同样的采样结果。

长期方案是让 CoreAnimation 的最终 drawable 以 **1256×2760** 重新栅格化，
用 5120 B 面板行跨度作一对一输出。字体、矢量图标和线条在最终网格生成。
面板 scanout、IOMFB 模式、ADT、CA drawable 和 HID 使用同一覆盖范围。先沿用
现有 CPU slot 呈现验证画质，GPU 合成或直接扫描可在同一几何上继续做。

拨号、键盘和状态栏应各自处理原生机型依赖：

- **拨号**：追到 20H392 的 `PHUIConfiguration` 按屏幕长边选择样式。应在电话
  的布局选择上保留 D22 style 4，让控件按实际可用区域布局。已知 2436/2688 分别
  走 style 4/5，2760 的默认分支与各控件的布局入口应先用签名二进制核对。
  全局伪报 2436 会连同合成输出尺寸退回小画布。
- **键盘**：历史 1256 px 配置在 @3x 下产生约 418.67 pt，旧键盘 frame 是
  414 pt，planes 是 418.67 pt，ABC/123 切换被当作 resize。先查输入视图
  样式选择、frame、planes 的尺寸来源，统一量化规则，复用适合的键盘样式，
  让最终 frame 和 planes 使用同一可用宽度。若系统要求整点宽度，可评估
  1254×2760（418×920 pt @3x）按原像素输出，左右各留下 1 px。它能覆盖
  99.84% 的面板宽度，但仍须验证 418 pt 是否被键盘接受。
- **状态栏与触控**：551 的 50 px 位移叠在居中画布的 162 px 起点上。原生模式
  需按开孔、圆角以及系统 safe area 重测，避免复用组合位移。验收时用整屏
  像素坐标对照状态栏、键盘边缘、横竖屏和四角触控。

进入全屏候选前，主机先验证 CA 合成尺寸与输出 stride 的一致性、HUD 或
叠层的源/目标矩形，以及 HID 正逆映射。实机用一像素线、设置小字和键盘字符，
同时核对原始 drawable 和面板边缘。如果两者尺寸一致但字体仍软，需要分别排查
栅格化比例和面板光学表现。几何、D22 拨号与键盘尚未同时通过实机验收。

## 3. fastboot 收尾的实际阻塞

213.577 s USB 请求被接受，重启线程进入 `reboot_kernel(RB_AUTOBOOT)`，随后
launchd 和非系统卷完成关机阶段。213.905 s 开始卸载系统卷，213.907 s 打印
`unmount(0) /`。到 387.149 s 内核与 USB 仍输出，未出现系统卷卸载结束、
`reboot_halt_restart` 或 PSCI reset 的日志。说明自动流程的阻塞在关机阶段，
现场栈还不足以定位具体等待条件。两次 `plj110-mdlog.bin` 的 vnode 写回出现在
卸载开始后，原 capture 已于 63.512 s 报告保存成功，可作为仍有写回的线索。
需要在现有关机路径记录根卷卸载前后的 VFS/存储等待，查明并收敛活跃写入，
验证正常同步及卸载完成后才进入 PSCI。551 helper 超时后由用户手动进
fastboot，主机确认唯一 bootloader、b 槽、64 MiB `boot_b`。

## 4. 合并下一次实机验收

下一次只做一次 iOS 启动，同时安装 r2058 邮箱包和刷入
`gpu-fault-map-r2058-r1/boot.img`。两者 revision 与 allowlist 已绑定，不能复用
r2057。开机后先保留健康窗口，查看 `shown_gpu_seq`、GPU fence、
`copy_avg_us` 和 `center_fused`；随后测桌面、拨号，再只打开一次键盘。若键盘
再次冻结，停在现场并保存日志，不重复触发。

故障后的第一验收点是：

1. `PLJ110 RENDER FAULT` 的 group、slot、submission、phase、status、address；
2. `PLJ110 RENDER FAULT RANGE` 是否命中 `0x49bf0000+0x40000` 的尾部；
3. 对应 `FAULT MAP` 的 handle、surface、imported 和 write-combined；
4. FT `DUMP failed_sub` 的 `fault_addr` 与 `FADDR` 是否等于内核地址。

只有这些证据把索引缓冲、资源寿命和 fault 绑定后，才决定是修映射、修资源可见性、
限制描述符，还是采用有依据的读填充。显示几何在这轮保持当前的居中
1125×2436，避免把全屏 drawable 或键盘尺寸变化混进 GPU fault 的变量。测试结束
按项目约定保存唯一日志并确认设备进入 fastboot。
