# ios_plj110 当前交接（2026-12-17）

OPPO Find X9（PLJ110，MT6993，16 KiB 页）上的 iOS 27（24A446，保留 D93 身份）。长期规则见
[AGENTS.md](AGENTS.md)。本页只放当前状态、固定输入和下一步；逐轮历史见第 6 节。

## 1. 当前状态

- **当前待测候选** `x9/out/ios27-x9-fileset-sweet-plj-20261217-143322-69ca3364-r2116-boot-r1/boot.img`
  （18,751,488 B）。沿用 r2116，未刷机。上轮 142014 实测见
  `.local/x9/logs/plj-20261217-142528-42199b2d-usb.txt`，自动回退又进入 iOS，用户手动回 fastboot 后已核验。
  后摄卡在 live-evtq +100ac reads=2 超过 25 秒。新候选复用锁内游标快照，避免重复读 CONS，
  排空后复查 PROD，主机模拟 5 项通过。需验收后摄首帧。Safari PID 382 四轮主线程停在
  SafariServices → libdispatch。新候选仅补 tid 和 block_hint，等待拥有者未知，未修复 Safari。

- **r2116 用户反馈与排查方向**（下文 TSV 行号对应 decoded-r2116.tsv，均未修复）
  - Boot 2 蜂窝已见 WDS Start、DNS 成功及系统进程双向流量（UFS 10610、TSV 552087、565643）。
    wifid 收到 21 个扫描结果（TSV 761619），joins=0（UFS 18916）。需单独验证手动关联及 Safari 网页加载。
  - Safari PID 370 的 Create Active 0xFC4A 未见完成（TSV 630772），五次 t0 可见栈一致。
    本轮 IPS 与 Persist 47–49 确认缓存 D199BC05，库级调用为 SafariCore → SafariServices →
    libdispatch → libsystem_kernel。需匹配该 UUID 的符号，不能使用 FF84480F 或据此认定死锁。
  - 扬声器保护缺失拒绝路由（TSV 394337），保留保护。AVHapticServer 报 -10868（395212），
    两次 audiomxd 栈均见 SSSHighPriorityQueue 经 CoreHaptics 等待同进程响应。需定位拒绝格式的 Audio Unit。
  - Boot 1 后摄进入 graph 后源节点超时 10 秒（TSV 257654、363175），预览零帧。
    USB 17355 起停在 smmu:live-check 至少 23.8 秒，旧 mmio=-+a0 是前次快照。
    x9_camera_smmu.inc 已细分冷启动 STALL 阶段，初版主机模拟 102 组通过。
    另补 live-record、live-latch、live-timeout 标记。下轮合测查看 STALL 的 step、mmio 与 reads。
  - Safari 采样长行截断已在 0004 改为逐帧短行，sample_symbolicate.py 支持续行和旧记录粘连，
    旧 UFS 识别出 26 条线程记录。补丁已编译，未实测。音频 test_hal_frames 和
    test_actuator_queue 通过 ASan/UBSan，未证明设备格式协商成功。

- **12-17 12:35 硬盘日志提取（r2116，`plj-20261217-123541-0e097238`）**：设备在 Android
  （`PLJ110`、`_b`、`completed=1`）。对应 `x9/out/plj-20261217-123541-0e097238`（切回 fastboot/Android）
  及其前一次实测 `plj-20261217-123124-8e5cba5d-usb.txt`（r2116，Boot 1 `04:32:02Z`–`04:33:38Z`，
  Boot 2 `04:34:03Z`–`04:35:45Z`，USB 日志在 Boot 2 的 `25.223 s` 中断）的硬盘日志已只读提取至
  `.local/x9/logs/ios27-disk-20261217-123541-0e097238-r2116/`：
  - UFS 内核盘日志 `ufs-console.log`（`X9UFSLOG` `sequence=57`、`header_crc_valid=true`、2,038,988 B），
    完整覆盖 Boot 2 `0.000`–`102.085 s` 至 `123541` 触发的 `X9 BOOTLOADER ... PSCI SYSTEM_RESET`，
    含 5 轮 `X9 SAMPLE: MobileSafari[370]`（60.2/70.2/80.2/90.2/100.2 s）。
  - APFS Data 卷（`container xid=12841`）只读提取 `db/diagnostics` 15 个文件 + `CrashReporter` 2 个 `audiomxd`
    栈文件（共 17 文件、41,543,224 B，覆盖 Boot 1 与 Boot 2）。
  - 离线解码 `decoded-r2116.tsv`（UTC `04:32:05Z`–`04:35:35Z`，总计 3,787,103 行，过滤 `rapportd`
    2,932,910 条重复清理行后剩 854,193 行，缺格式串 68,444 行）。解码二进制与 24A446 格式串基座已持久化到 `.local/`（见 §3.1）。
- **12-17 10:26 实机**：已回 Android（PLJ110、_b、completed=1）。本次 USB 见
  `.local/x9/logs/ios27-20261217-1026-usb.txt`，Data 统一日志见同目录 `ios27-disk-20261217-1026/db/diagnostics`。
  CSF MCU boot+PING 成功，SweetX9Render 21 次拒绝均为 not local user，包括 backboardd、SpringBoard。
  Render 打开及 Compute 打开、调用已恢复前台权限检查。候选 plj-20261217-103324-f2a81c10（r2115）已配对上机，日志
  `.local/x9/logs/plj-20261217-104603-fdc0c1f2-usb.txt`。backboardd、SpringBoard、MercuryPosterExtension
  均创建真实 GPU 上下文，94.5 s 时 GPU 提交和完成计数均为 4510，显示统计有已呈现图层。
  新增壁纸交互待验收。设备已回 Android（PLJ110、_b、completed=1），本轮 Data 统一日志已只读提取至
  `.local/x9/logs/ios27-disk-20261217-104603-r2115/db/diagnostics`（11 个文件）。同目录树的
  `ios27-disk-20261217-104603-r2115/decoded-r2115.tsv` 为本轮离线解码，时间为 UTC。用 24A446
  的 DSC 和对应 UUID 的本地格式串，排除 rapportd 的 2,003,914 条重复清理消息后剩 723,982 行。
  仍有 84,164 行缺少格式串，另有隐私遮蔽。下列行号指此 TSV，USB 行号另注。

- **r2115 故障定位及当前工作树**（未构建新整机候选，未上机）
  - Safari PID 451 启动成功，USB 18137 有 NECP 路由。主线程最后可见偏好更新（591181），
    scene-create 超过 5 秒（627008），随后用户从切换器退出。watchdogd 654436–654438 正文被遮蔽。
    Create Active 0xA182 未见完成回执，同轮 Photos 0x9A1 已完成。两份本地 24A446 镜像的 WebKit
    离线预检通过。下轮合测可用 `x9_sample_procs=MobileSafari x9sd=60 x9si=1 x9sn=20 x9_prefcheck=0`
    覆盖约 69 秒打开 Safari 的窗口，核对主线程调用栈。r2115 的 SMP 最后一轮仅到 44.954 秒。
  - 壁纸 Mercury 两次快照均已完成（140746、140772），SpringBoard 对应 BSAction 约 60 秒后
    均超时（652818、655965）。下一步查快照结果回传。Photos PID 428 从 USB 16894 起有 398 次
    render TLS/WLS 合并拒绝。NativeMetal 已补按批分配 TLS、共享描述符与 CORE_MAX_ID，
    主机 Rust 回归 276 通过、5 忽略，x9nm-ffi 已独立交叉编译 arm64e。渲染阶段 WLS 仍拒绝，
    双平面 420f 的私有格式 500/540 仍未支持。插件变化须重新配对 mailbox 后才能实测。
  - VirtualAudio 两次明确因扬声器保护缺失拒绝路由（15218、378025）。保持保护要求。
    触感服务两次初始化报 -10868（18250、377830）。系统已创建 48 kHz 双声道到单声道转换器，
    需定位拒绝格式的 Audio Unit，未改 HAL 声道数。D93 原厂输入预检仍缺 OS 成员
    `043-70165-666.dmg.aea`，USB 中 ProductIDOverride=195，VirtualAudio 实际报告 ProductID 42。
  - 相机工厂已发布，CMCapture 建立 4 个内建 backing（8767），仅预留及归还流，未看到 graph Start。
    D421 的前置 Video-30 只供 UHD30，超出实际前摄上限。保留 30 Hz FullSensor 和输出上限的
    主机回归，需在实机打开 Camera 时核对会话、格式选择和首帧。
