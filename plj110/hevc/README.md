# PLJ110 · HEVC 视频与 HEIF 图像

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

## MT6993 硬解接入条件（ready=0）

- 启动后诊断 `plj110_vdec_proof=1` 配合 root 的 `vdecctl prove-codec` 只验证 SID176。
  TCU 若无可读 bank、队列不空或缺少授权，停止并保留错误。该窗口的 power token 不能用于 HFRP。
- Android 6.12 的 `arch/arm64/boot/dts/mediatek/mt6993.dts` 中，vdec@36000000
  引用 mm_smmu_codec（176），HFRP 为 160，177 是 mm_smmu_codec_protected。
  只支持普通流。禁止向 177 安装普通流页表。当前冷窗口只持有 VDEC 父票据。
- 内核入口 `plj110_vdec_smmu_start` 接受已保留 VCP 总线同一 epoch、父票据下的
  真实常驻控制器表、队列、独占授权与寄存器快照。调用 adopt 后按 160、176 租用，
  创建共享区和六个 VP，安装、发布，再启动 MMUP 和 VCP。12/21 起平台输入由
  `plj110_vdec_integrate.inc` 的独立 integrator 内核线程提供：late-init 避 early 楔点、
  boot_create 保留 epoch/token、halt 双核、双域 grant（VCP 票据、SID160/176+camera
  0x80、模板 STE 160/176/177 abort cfg=8、display 0x90 保留 bypass）后调用该入口；
  与 codec proof 同 boot 互斥，`plj110_vdec_dual=0` 可关。camera 改走 shared attach。
  已接管的 singleton 保留到本次启动结束，不能重试或与单域探针共用一次启动。
- 已尝试释放核心时，启动失败调用 bus_stop，记录释放位、READY 位、SMC 和停机结果。
  仅在未绑定且重新确认停核、票据和 epoch 时允许逆序撤销。已绑定一律隔离，
  包括停核成功的超时路径。仍缺 VDE DMA 排空证明、缓存同步和运行后安全退还。
- 成功 poll 必须持有固件显示生产端互斥直至 finish_poll。接收端以 START 时间戳
  找回 host token，核对 a005、格式、平面和实时 DISPLAY_FB 头，按 Android 的
  read_idx、count 顺序消费一次。显示不代表释放 DPB，不能据此回收 FREE_BS。
  12/21 已提供该互斥与 CPU 帧 poll：DISPLAY_FB ring 顺序消费、timestamp 对 token、
  cache 同步、finish 才推进 read_idx；hardware.clock 走 3602f000/3600f000 bit0 lease，
  WAITISR 有界轮询 e000/ring 不伪造 IRQ，layout 非线性拒绝注册。
- 主机故障注入脚本为 test_codec_proof.py、test_hfrp.py、test_provider_completion.py、
  test_dual_dma.py、test_smmu_start.py，均以模拟硬件编译实际 C 片段。后两项覆盖双核
  超时、停机失败、双域回滚、隔离、显示环回绕及头字段变化。Mac 图像和渲染见 SYSTEM_DECODE.md。

ready 仍为 0 的原因（12/21 晚更新）：cap1 格式已静态定死并落码——
GET_PARAM_VDEC_CAP_FRAME_SIZES，mtk_codec_framesizes[128] 40B/条，表在 SHM
auxiliary[1] 0x34550/0x1400，integrator 全表双采样解析 HEVC 条目派生
profiles（V4L2 掩码 Main bit0/Main10 bit2）与 max（钳 4096），日志
`PLJ110 VDEC CAP1 PARSED`。layout 无枚举：qualify 只放行 NV12/P010S fourcc，
HYFBC/MM21/未知 fourcc fail-closed。prerequisites 已给 REQUIRED，但 register
仍被逐 profile 像素 qualify（memcmp）门控，verified 子集不齐 ready=0，
videocodecd 仍走软解。真不能静态定的只剩运行时值：cap1 回复地址/profile
原始值、固件实际输出 fourcc/layout_mode、像素 memcmp 结果——均为一轮真机
日志可钉死，不再是格式未知。qualify fixture 调用方仍缺。

### 单次双域探针的接线边界

`plj110_vdec_probe_once` 仅供内核线程调用，每次启动最多一次；双域正式调用方是
integrator（见上），probe_once 仍无调用方，仅作诊断保留。
`test_probe_irq.py` 用模拟平台编译事务代码，覆盖 13 种场景，包括缺 guard、旧 epoch、
错 tag、重复和迟到通知、注销失败、单边未排空、缺计数和超时。未模拟真实 cache 指令。

- grant 必须交付常驻表、队列、寄存器、VCP 票据与真实 enter/guard/leave。只请求 160/176。
- subscribe 负责清旧事件并注册真实来源。硬件适配器应先确认来源并 ACK，再传回实际 epoch/tag，
  不得把当前 pending 值填作硬件返回。unsubscribe 必须屏蔽、注销并等在途 handler 离开。
- submit 在敲门铃前逐片调用 dma_slice_publish，WB 整页 flush 后 dsb sy。完成等待上限 1 秒。
  fence 必须阻止新提交、等待生产者退出、确认同 tag 最后写入并读取两条路径的未完成数。
  回调自身须有界。排空另限 1 秒，缺计数按 UINT32_MAX 处理。两者为零才对 codec WB
  DEVICE 页做 flush 和屏障，前提是交付后 CPU 从未写入。NC 共享区不参与。
- 查 USB 的 PLJ110 VDEC probe，要求 errno=0、off=0、outstanding=0/0、retained=1。
  ignored 需逐条核对来源。失败停止本轮，不复用。成功也不释放、不交付 CPU 帧。
  尚缺真实 IRQ 或固件消息适配器、AXI 计数器依据和失败后硬件停机接线。

### 探针与验收顺序

0. 先运行 `vdecctl status` 记录 ready、prerequisites、profiles。当前预期 ready=0。
   仅在启动参数含 plj110_vdec_proof=1 时做第 1 步。普通候选到此停止。
   第 3–4 步需另行接线构建，完成后再查 status，比对所需位、profile 与实际像素结果。

1. 经授权后单独启动上述 SID176 诊断，记录 IDR、CR0/ACK、GBPA、ASID、SYNC、
   retire 和 close。拒绝、队列异常或隔离即停。该命令不测试双域。
2. 新一轮先核对实际启动 DT 的 VDEC 中断、寄存器和 VCP 固件配对。上述 DTS 的
   VDEC 节点未列 AP interrupts，vdec-power-in-vcp=1，support-acp=1。
   `drivers/media/platform/mtk-vcodec/mtk_vcodec_intr.c` 在首个 IRQ 缺失时也可返回 0。
   需确认实际 AP 或固件通知来源、非 ACP 路由与时钟归属。不得猜 SPI 或写通用清中断寄存器。
3. 以下需先补平台接线。确认 VCP 保留、两核 halt、真实 bank 授权、两域安装和共享区后，
   核对 MMUP READY 再 VCP READY，released/ready 均为 3。超时检查 stop 与隔离，
   不重用映射。INIT 响应 type8 后发 cap0，核对 b100 和两次稳定 SHM。
4. 逐 profile 用独立 hvcC、IDR 和可见 Y/UV 参考图走 provider_qualify。
   关联硬件完成、a005、显示时间戳、缓存同步和逐行像素，另测 HEIF、长流回绕、
   停止及故障排空。证据不齐保持 ready=0，不注册 provider。

这里的 iOS 27 接口供应用显式调用。**Mac 能编码、封装并读回测试文件，不表示
PLJ110 已有系统级编解码。** 真机 r94 的[相机流](../camera/README.md)在启动前释放，
这一轮没有来自手机镜头的媒体样本，也未验证系统相册或壁纸使用这些接口。

| 需要做什么 | 从哪里开始 | 已验证的范围 |
| --- | --- | --- |
| 编码 420f 样本 | [encode27](encode27/README.md) | Mac 合成图案，1080p、4K 各回读 120 帧 HEVC 和 11 张 HEIC。 |
| 输出 HEIC 或无声 MOV | [export27](export27/README.md) | Mac 合成 RAW10，1080p 色条最大通道误差 2/255，MOV 的 12 帧均通过校验；未写入相册。 |
| 在自有应用读取、显示媒体 | [系统解码与渲染接口](SYSTEM_DECODE.md) | HEVC 依赖 VideoToolbox，HEIF 主图依赖 ImageIO；调用方可将解码结果送到自己的 Metal 纹理。接口本身不提供全局解码器。 |

前两行是 2026-12-15 的两项独立回归。在仓库根目录用 macOS Command Line Tools
和 macOS 14.4 或更新的 SDK 运行，不需要连接手机或提供个人照片：

```sh
plj110/hevc/encode27/run.sh
plj110/hevc/export27/run.sh
```
