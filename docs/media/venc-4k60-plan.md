# MT6993 VENC 硬件编码：最小可行方案与依赖（2026-12-21）

状态：调研落档，未实现，未接默认路径。VENC 树内零实现，VDEC ready=0。
在 QUERY_CAP 实测与逐 profile 码流验收前，不声明任何硬件编码能力，
不把 IsHardwareAccelerated 改为 true。

## 根因/事实

- DT `venc@38000000`（mt6993.dts:13162）无 reg/interrupts/power-domains/iommus，
  与 VDEC 同构：AP 不碰寄存器、无 AP IRQ，硬件全归 VCP 固件。
  venc-core-count=2、venc-power-in-vcp=1、venc-mmdvfs-in-vcp=1、support-acp=1。
- AP 唯一直接持有 4 个 HWV clock gate（VEN0/VEN1 P0/P1，父 mm_venc_ck）；
  OPP 250–917 MHz，DVFS 由 VCP 自适应，AP 只发 hint。
- SMMU 与 VDEC/JPG 共用 mm_smmu_codec SID176（dma-mask 35 bit），无独立 SID；
  177 protected、223 ACP、163/179 vencsentrymode 不碰。
  端口 core0=larb7+larb47、core1=larb8+larb24、larb41 SLB 不走 SMMU。
- 固件 venc_srv 跑 VCP core0（与 VDEC 同核），AP 经 IPI_OUT_VENC_0=16 发
  ENC_INIT/SET_PARAM/ENCODE/DEINIT、ENC_QUERY_CAP 等；回调含
  ENC_POWER_ON/OFF、MEM_ALLOC/FREE、PUT/GET_BS_BUFFER、WAIT_ISR。
  能力由固件 QUERY_CAP 回报，驱动不硬编码；参考树无 media_codecs XML，
  无官方 4K60 声明证据。

## 最小可行方案（不直驱寄存器）

1. 内核 VENC IPI 客户端：复用 VCP 总线 epoch/票据、VENC_MEM_ID 共享区；
   回调 POWER_ON/OFF 时开 clock gate + SMI larb7/47（先单核 core0）+ SLB。
2. SID176 域内分配输入 NV12/参考/重构/码流缓冲并 cache 同步；
   与 VDEC/JPG 共域仲裁，同一 STE 不能各装页表。
3. 先做 QUERY_CAP 只读单次探针（类比 vdecctl prove-codec，失败隔离），
   拿到固件真实能力表再谈注册。
4. 用户态 VT 工厂注册真硬件 hvc1，替换现软件 VCPHEVC 工厂；
   CMCapture 只声明实测通过的模式。

## 依赖清单（阻塞序）

1. VCP 接管：固件加载/保留、总线 epoch、父票据、MMUP/VCP READY（与 VDEC 同墙）。
2. MM SMMU owner SID176：常驻表/队列/授权、共域仲裁、DMA 排空、cache 同步。
3. 电源/时钟：VEN0/VEN1 SMI PD、larb common、clock gate、MMDVFS OPP、SLB、thermal。
4. 带宽：MMQoS/EMI 投票、SMI port-def 全表。
5. 缓冲契约：420f IOSurface IOVA 生命周期、ref/rec/BS、hvcC/SPS/PPS、PTS/丢帧。
6. 验收：QUERY_CAP、逐分辨率码流回读、长时热稳定。

## 4K60 与软件编码现状

- 编码器硬件双核+917MHz 大概率可 4K60（497.7 Mpix/s），但无 cap 实证不宣称。
- 系统当前不可行：源端后摄 4K60 未 qualify，VIDEO60 是 4096x2304 读出，
  ISP/缓存/热/功耗未实测。VENC 通了也先卡源端。
- 软件编码无能力拒绝证据：D421 保留库存预设、avc1 已改写 hvc1 指向软件 HEVC；
  风险是源帧率与软编码背压丢帧，吞吐未经真机实测。1080p60 枚举已由
  Video-FES-60 格式行解锁（VIDEO60 背书），录制保存待真机验收。
