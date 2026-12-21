# ios_plj110 当前交接（2026-12-21）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

PLJ110（MT6993，16 KiB 页）上的 iOS 27（24A446，保留 D93 身份）。长期规则见
[AGENTS.md](AGENTS.md)。本页只放当前状态、固定输入和下一步；逐轮历史见第 6 节。

## 1. 当前状态

- **12/21 APNs 身份链审计（落码+构建 r2215，未上机）**。观察：r2200 apsd(mobile/501) 在跑、Courier 指向 push.apple.com，但 PCConnectionManager 07:40:49 被 client stop，无 token 行；p12 staging created=0 errno=0 是已存在哈希一致。根因：p12 以 0600 root:root staging，apsd uid501 读不了，loader 失败全静默（verbose 默认关、swizzle 结果丢弃）；且 build_staging 只在产物缺失时重编，compat 改动进不了镜像。落码：bbfw uid 变体、p12 双路径 owner501、apsd 无条件日志（hooks mask/loaded/unreadable/import status）、staging mtime 重编。构建 r2215 18,853,888B，产物 dylib 新串命中，secret-bearing 不提交。验收：stage 两路径 errno=0、PLJ110 APNS hooks mask=0x3f、loaded P12、Courier 连接 push.apple.com、deviceToken 注册、实际推送到达；网络（WiFi 关联/WWAN）仍是前置，未通则 token 不成立，不伪造 attestation。

- **12/21 HEVC/HEIF 硬解统一冷 owner 接线（落码+主机测试，未上机，ready 仍真实为 0）**。观察：VT 注册链完整但内核 provider attach/qualify/register 无调用方；双域 `plj110_vdec_smmu_start` 下游已落码，grant/probe_once/boot_create 无调用方，VCP 父票据默认不取、epoch/token 恒 0 必 ESTALE；`boot_init` 被 early 门控默认 return（early 撞 HWCCF 楔 MM_2）；cap1 无任何解析、profiles/max_w/h 无来源；硬解注册时软 H264 不注册。推断：统一冷 owner 是唯一不与 camera 冷路径抢 bank 的路线，camera 必须改走 shared attach；cap1 格式与 layout_mode 线性枚举无证据前不能断言 LINEAR/HW_COMPLETION，qualify 像素证据不齐保持 ready=0，不 stub。落码：独立 integrator 内核线程（不阻塞 root publication，失败 quarantine 不重试，`plj110_vdec_dual=0` opt-out、与 codec proof 同 boot 互斥）late-init→boot_create 保留 epoch/token→halt 双核→双域 grant（VCP 票据、SID160/176+camera 0x80、模板 STE 160/176/177 abort cfg=8、display 0x90 保留 bypass）→smmu_start→cap0/cap1 QUERY（cap1 原始字逐个打 `PLJ110 VDEC CAP1[i..]`）→provider attach（prerequisites 只给 FIRMWARE|IPI|SMMU、profiles/max=0）→register 尝试预期被拒并打日志；hardware.clock 走 3602f000/3600f000 bit0 lease、WAITISR 有界轮询 e000/ring 不伪造 IRQ、completion DISPLAY_FB ring 顺序消费且 finish 才推进 read_idx（FREE_BS 与 DPB 分离）、layout 线性 NV12/P010 非线性拒绝；camera 改走 owner_camera_host+shared attach、模板 bypass 排除 160/176/177；vt_decoder 拆软注册，硬解模式也注册软 H264、只跳软 HEVC。主机验证：test_smmu_start/test_hfrp/test_codec_proof/test_probe_irq/test_dual_dma/test_provider_completion 全过。验收判据（真机）：`VCP BOOT: deferred`→`bus reserved epoch=`→`halt errno=0`→`SMMU DUAL GRANT`→`VDEC SMMU: installed a0/b0`→MMUP/VCP READY→`QUERY_CAP cap0/cap1`+CAP1 原始字→`provider attach errno=0 ready=0 hw_ready=0`，相机 `CAMERA SHARED ATTACH errno=0`；抖音硬解出画面须 cap1 解析出 profiles/max、layout 线性确认、像素 qualify 后 hw_ready=1 且 videocodecd 在其后 exec/重启，本轮预期仍软解。风险：双域默认开会停核重 boot VCP，boot_start 失败则 MMUP 不可用、相机受影响，首验盯 MM_2/camera 日志；probe session 烧一个 instance slot；camera 二次会话 reopen 未验。

- **12/21 UB/NRF 融合补齐（主机，未上机）**。观察：VideoProcessors 四 bundle 出厂只有 Info.plist/binaryArchive.g12p(Apple GPU)/default.metallib，无磁盘可执行文件，代码在 DSC；安卓 MFNR/HDR 编排在闭源 HAL，内核只执行描述符。落码 camera_isp.c/h `isp_fuse_raw10`：线性 RAW10 域 N 帧（≤8）整 Bayer cell 位移、曝光归一、运动离群拒绝、重打包 RAW10 供现有 still renderer，失败回退单帧，scheme->0 保底不变。主机合成测试 4 帧噪声 RMS 23->11.5、全白运动帧被拒绝，nm 产物符号命中。未接线：still 多帧采集状态机（连拍/settling/对齐估计）与 scheme 恢复待 integrator 在单帧 still 真机验收后接，验收夜景拍照融合帧数日志+照片保存+噪点对照。

- **12/21 相机 still 处理线（主机，未上机）**。观察：r2200 cameracaptured 07:42:14.490 UB Pipeline（bd0 soc1 sr1 imf2.0），07:42:16.737 BWUBNode 因 NRFV1.bundle 无可执行文件失败，拍照 -16808/-12782；D421 plist stillImageNoiseReductionAndFusionScheme=4 两处；cfISPMotionData 缺失 115 次预览仍工作。推断 scheme4 选 UB/NRF 融合致命，cfISP 在 scheme0 是否仍要求待真机，不伪造。落码 media_profile.m scheme 非0->0 单帧 ISP，不被 HEVC 门控，codec 仍门控，日志 D421 still scheme->0。主机：clang syntax 通过；全量 build 被 metal reconcile stale 挡住，产物 grep 待 integrator 核 libx9-camera.dylib。验收拍照存相册无 BWUB 失败预览不受影响。

- **12/21 r2202 候选（主机，未上机；依据 r2200 统一日志 `.local/plj110/logs/unified-20261221-1540-r2200/decoded.tsv`，USB 时间 ≈ UTC 07:40:38 + t）**。在 r2201 之上：
  - **通话声音（L3 SpeechOn）**：从 `audio.primary.mt6993.so` 钉死 ccci_aud 线上格式（`SpeechMessengerNormal::speechMessageToCcciMessage` 0x1b7290、`ccciMessageToSpeechMessage` 0x1b7410，配合 6.12 `eccci/port/port_proxy.c` user-header 写路径）：payload 消息 = 头 `{0, 16+6+len, ch5, (msg<<16)|(len+6)}` + `u16 0xA2A2, u16 type, u16 len` + 内联数据（<0xd6b，**不走共享内存**）；mailbox = `{0xffffffff, (msg<<16)|param16, ch5, param32}`。SpeechOn = 2f20/type25/128B sph_info，SpeechOff（`SpeechOffByApplication` 0x1ad420）= mailbox 2f21/0/0，MD 回 af20/af21 mailbox（消息号在 d1 高 16 位；旧 RX 判 `h[0]==af20` 是错的）。r2202 接通（iOS state 3）发 SpeechOn、挂断（9）发 SpeechOff，默认开（`plj110_speech_on=0` 关），ch4 打印 `PLJ110 SPC: mailbox`。旧 variant 1/2 删除。**仍无声**：AFE Hostless_Speech（L6）与 iOS Baseband Voice provider 未实现，SpeechOn ACK 只证明 MD 侧 speech 打开。验收：`SpeechOn TX ... rc=0` 后 ch4 出现 `SpeechOn-ACK(af20)`，挂断后 `af21`，MD 不 assert。
  - **相机视频模式**：07:42:24.698 `BWFigVideoCaptureDevice ... apsMode does not match between HW/FW = 0 & plist value = 8` → config 7 -12780，graph start 失败 3 次。D421 `AVCaptureSession.plist` 后广角 `autoFocusPositionSensorMode=8`。r2202 流声明 `AutoFocusPositionSensorMode`（后摄 8，其余 0）、`HasAutoFocusPositionSensor`（后摄 true）。拍照 07:42:19.99 `failed to copy TimeMachinePTSRange (-12787)` → 声明并返回最新已交付帧的 1/30 s 区间（无帧环）。另见未修：`BWUBNode _setupProcessorCoordinator` 失败（VideoProcessors NRFV1 等 bundle 无可执行文件，所有 still 处理失败）、缺 720p60/1080p60/UHD60 等格式、逐帧 `cfISPMotionData` 缺失、NMV2 tile shading 不支持（VCPRender/relightFullsizeInput）。
  - **麦克风 HAL 路由**：07:42:10.548 audiomxd 按 plist `firi`（VP mic 校准，本机 `Hardware unknown! default config!`）给图设 `firp`/`firx`，随后 `AudioUnitInitialize -10875 in 'AUFIRFilter'` → Routing is not supported，内核无 MIC START。r2199（06:40:51）删 FIR box 时 austrip 正常应用、只在 `firp` 失败。r2202 `tunings27.py`：用这四个图的配置删 `firi`，DSPG 去掉 AUFIRFilter 与 firi/firp/firx 声明（其余盒、austrip/propstrip 原样）。验收：无 -10875/firp 错误，出现内核 MIC START 与非零 PCM。
  - **距离传感器**：r2200 通话 12–115 s 只有一次 far 边沿。Android HAL `sensors.mt6993.so` 开机读 `/mnt/vendor/nvcfg/sensor/oplus_ps_cali.json`（6×int32）经 `configCalibration(8,…,24)` 以 SCP CONFIG(4) 发出；我们从未发。r2202 `plj110_als_scp.inc` 在首次 enable 前发一次 CONFIG。校准值由 `plj110/tools/prox_cali.py`（Android adb 只读）生成私有头 `kernel/generated/plj110_prox_cali.inc`（gitignored，快照在 `.local/plj110/ios27/generated/`），缺头时打印 `no factory calibration header`。验收：`PLJ110 PROX: factory calibration CONFIG ... -> 0`，通话贴脸 near、离开 far。
  - **抖音**：r2200 统一日志无 AwemeLite/videocodecd 进程记录（未在该窗口播放或未落盘），本轮无新证据。

- **12/21 r2200 真机结论（USB `.local/plj110/logs/plj110-20261221-154014-ce375aa5-usb.txt`）与 r2201 候选（主机，未上机）**。
  - **通话**：适配 dylib 生效（8.5 s 虚表项改写、18.1 s BlockCallsOverCS 读为 false）。28.44 s VOICE 0x20 → MIPC 0901 CNF 0；ECPI 2（31.7 s，振铃）→ 132/6（32.0 s，CallList state 3 = 接通）。用户感觉「无法接通」是因为没有通话音频：`speech_on=not-sent(plj110_speech_on gate off)`、`bbdev=no-provider`（MD SpeechOn/Hostless/PCM 数据面仍未实现，见 docs/telephony/call-voice-audio-chain.md）。挂断不生效：24A446 用 VOICE 0x31 sups 9（Release Specific，TLV 0x10 call id，len 15），`plj110c_end_begin` 只认 sups 8 → UNSUPPORTED。r2201 接受 sups 9（id 必须是唯一在线通话），转成 END。
  - **相机**：拍照时 CMCapture 带 `UnifiedBracketedCaptureParams`，被 `still_options_copy` 拒绝 → photographs=0（无法保存）。r2201 接受该键、单帧交付，首次打印其值。视频模式：106.03 s 预留流 + format 2 后从未 Start，USB 无原因，需统一日志。
  - **麦克风**：App 路径无内核 MIC START（HAL 未起 IO，需统一日志看 r2200 DSPG）。硬件侧对照 11/14 log 294（audio33，唯一录到真实 PCM 的一次）：audio40–43 改了 MISO 时隙 mux（0x08）、MUX_CFG_M、ADDA6 UL SRC、PGA AIN2+增益、UL0 FIFO_SOFT_RST=1，此后再未有信号。r2201 这五处恢复 audio33 写法，其余稳定性修复保留。
  - **零拷贝**：拒绝原因 `queue d=3`（LK 目标拒绝）。iOS 27 的 `pe_serial.c` 来自 0004 补丁，`plj110_lk_gui_target_surface(s)` 仍限 4 GiB，而扫描缓冲分配在 0x2_0000_0000 以上（36 位 EXDMA，0xf4c 高 4 位已写）。新增 `0094-plj110-zero-copy-36bit.patch`。注意 `kernel/src/pexpert/arm/pe_serial.c` 不在 iOS 27 overlay 列表，改它无效。
- **12/21 r2199 真机结论（统一日志 `.local/plj110/logs/unified-20261221-1440-r2199/decoded.tsv`，USB 切片 `.local/plj110/logs/plj110-20261221-143934-1733ebc6-live.txt`）与 r2200 候选（主机，未上机）**。
  - **拨号**：SIM1 拨 10086 在任何 QMI 请求前被 CommCenter 结束：`BlockCSCall true: Operator BlocksCallsOverCS is true` → `### CallDeny: Ending CS call ... due to BlockCSCall`。来源是 CBN 46015 运营商包 `IMSConfig.Voice.BlockCallsOverCS=true`（CMCC 46000 无此键，SIM2 不受影响），读取点 libSystemDetermination `sd::IMSSubscriberConfig::carrierBlocksCallsOverCS(bool)`（24A446 DSC 0x247eb6b34，只经虚表调用）。CommCenter 认为 IMS 在 AP（IPTelephony），自身 `IMS Reg` 恒 false，所以每通都算 CS；而 MTK 基带自己跑 IMS，r2199 两卡 MIPC 0a05 注册快照均为 2（28.6/31.9 s）。运营商包有签名校验（`Verification done for signature file`），不能改文件；ccgate 只认 20H392 CommCenter，改 24A446 页哈希会改变 CDHash，未采用。
  - **r2200 通话改动**：新增自有 dylib `plj110/baseband/cc_compat.c`（`build_cc_compat.py` 生成 `plj110_cc_compat.inc`），PID1 装到 `/private/var/plj110/telephony/PLJ110CCCompat-<sha16>.dylib`，exec 时只合并进 CommCenter 的 `DYLD_INSERT_LIBRARIES`（`plj110_cc_compat.inc`，默认开，`plj110_cc_compat=0` 关）。dylib 在进程内找到该函数的虚表项，按原值反推 PAC 判别子后改指到只返回 false 的函数；不报 IMS 注册、不改格数/服务掩码/运营商包。结果写内核日志 `PLJ110 CC USER:`（`kern.plj110_cc_note`）。验收：拨号后出现 `PLJ110 CALL`/VOICE 0x20 请求和 MIPC 0901，再看 ECPI 2/132/6 与对端是否真振铃；`redirected` 为 0 或 vm_protect 失败则策略未改。
  - **相机**：Codex 的单流 sync group 让 `BWFigVideoCaptureSynchronizedStreamsGroup` 初始化报 -12787，拍照图也起不来。24A446 组初始化在任一流缺 `CameraViewMatrix` 时去读组的 `Extrinsics`（我们未声明）。r2200 给流声明并返回 3x4 行主序单位阵 `CameraViewMatrix`，组补 `SynchronizationPrimaryStream`，其余未答键记日志。
  - **麦克风**：路由失败于 `[d42_bottom_mic_general] failed to set DSP graph property 'firp'`（graph_configurations 的 `firi` 属性要求 AUFIRFilter）。r2200 的四个 VAD DSPG 改回原厂完整链（ChannelSelector→FIRFilter→ToneMeister→LoudnessNormalizer→AGCV2→MeisterStueck→ControlFreak），48 kHz，`firi/firp/firx` 接 AUFIRFilter 4501/4504/4505。硬件侧仍未解：开机自检 `MIC SIGNAL sdata_in_high=0/3 UL raw c0000000/60000000 changes=0/0 peak=5`，codec ADC 数据全零，App 路径未产生内核 MIC START。
  - **零拷贝**：本次启动 `zero_copy=0`、copy 9832、global_fallback 9921，未生效。scanout 合格缓冲已能分配（EXDMA 高地址），拒绝原因未知。r2200 在 `plj110TryZeroCopyPresent` 每个拒绝点加 `PLJ110 ZERO-COPY refused #n` 日志（前 24 次，之后每 2048 次）。
  - **抖音**：`NMV2 shader FAILED pro_texture_vertex ... no AIR bitcode payload`。processor.metallib 是旧格式 MTLB（VERS 1.0.6，函数无 MDSZ），解析器已按下一模块偏移推算大小，5 个抖音 metallib 离线验证 HASH 全部一致（plugins-sil-2199 含此修复，需写 mailbox 才生效）。另有 videocodecd YCBCR 输出黑帧（`Y=0 copied=0`，2160x1920），未处理。
  - **扬声器**：6 个会话 PCM 非零（峰值 20–351），可用。

- **12/21 r2198 四项修复候选**。相机在 sensor OFF 前关闭新 credit 并等待已发 credit 的真实 DONE 与 worker 退出，READY 未发槽仍走 OFF 后取消证明。Sileo 2.5.1 静态链接加 `-ObjC`，包严格验签并确认 `UIViewController(LNPopupSupport)` 包含 `popupItem` 实现，更新同包 caller pin，PID1 只迁移已核验的 r2198 旧 helper。APFS System 精确路径只读核对旧 X9 麦克风/扬声器 Info.plist 的大小及摘要均匹配。新 HAL 安装并校验后，旧 HAL 用独占 rename 移出扫描目录。扬声器 USB 证实 WriteMix 曾收到非零样本、增益为 1 且大量迟到，稳态静音补充从启动预填充深度降至 3 个 period，保留启动预填充和原时间戳。主机通过 PCM、扬声器 admission、扬声器/麦克风时间轴检查。用户已授权本轮迁移并上机。

- **12/21 r2198 真机日志已取，设备在 Android**。核验 PLJ110、`_b`、`sys.boot_completed=1`。USB 为 `.local/plj110/logs/r2198-20261221-1358-usb.txt`，统一日志为 `.local/plj110/logs/unified-20261221-1408-r2198/decoded.tsv`（1,450,018 行，启动 RTC 06:00:04 UTC）。四条当前故障路径：
  - **相机** 后摄已出 RAW，桥接交付 15 帧。模式切换停流时 sensor OFF ACK，随后 `cam_repeat_stopped_irqs_locked` 所在阶段等待约 10 s，IRQ close/drain 返回 60，保留映射并锁存故障，后续发现返回 ENODEV。统一日志 06:04:13 UTC 证实 BWGraph 停后摄节点超时。下一步核对最后一笔 repeat 请求的 SOF/DONE、FBC credit 和 worker 退出状态。
  - **Sileo** 2.5.1 已启动两次，均因 `-[UINavigationController popupItem]` 未识别抛出 NSInvalidArgumentException。主机产物有 selector 引用，缺官方本体带的 ObjC 方法实现。下一步核对 LNPopupController 分类对象及静态链接保留方式。
  - **麦克风** 内核开机抓到 48,112 帧、drop=0、peak=20。audiomxd 实际装载旧 `X9Microphone.driver`，新 `PLJ110Microphone.driver` 因同 factory UUID 未加载，VoiceMemos 报 -12986。下一候选需让当前 HAL 唯一可见并复测录音。
  - **扬声器** audiomxd 加载 PLJ110Audio，旧 X9Audio 同 UUID 被拒。DMA 队列有推进，但 13 次输出会话提交峰值全 0。下一步对照 CoreAudio 路由和 HAL 写入端 PCM，定位非零样本消失的位置。
- **Stackshot 队列修复主机已验，未刷机**。用户报告 runningboardd 触发 stackshot 时 data abort、x0=0x13。这轮归档未保留该 panic 寄存器，尚未确认其直接来源。补丁 `0090-plj110-stackshot-workqueue.patch` 增加消费端 acquire 配对 producer release，改为先观察生产完成再判队列空，防止队列分配失败后继续发布。补丁顺序已核对，`./plj110.py boot` 成功生成 `plj110-20261221-141141-5d44163c` / r2198 的 18,591,744 B boot.img。待真机验证重复 stackshot 并核对原 panic PC/FAR。

- **12/21 显示，主机已验，未刷机**。r2194-20261221-0930-usb.txt 的 TE 周期 8298 µs、单次推送 7813 µs，100 窗口有 808 次 START 前轮询间隔超过 480 µs（非撕裂计数）。LK 已改为从实际清零或读到无 TE 时计时，上界超 480 µs 则保留帧等下一次 TE。待真机看滚动黑条、超时和掉帧。地图 173.147–173.207 s 拒绝 5 次 stitched library，未证实关联玻璃，锁屏缺同源证据。下一步对照同帧合成前后像素和目标 draw 的索引、顶点、RT/resolve 与 shader 回退，核验地图和锁屏。未改 Metal。

- **12/21 主机候选，未上机** `plj110-20261221-003610-1fad518a` / plugins-sil-2193，`./plj110.py boot` 成功，18,026,496 B。未刷写、未操作设备、未更新 mailbox。主树包含其他窗口既有改动。
  - **Sileo** 204603 USB 74.553 s 缺 libzstd.1，旧包另缺编译后的 UI。新编译 2.5.1 本体，复用同版官方 UI，整包严格验签通过。294 个 app 文件，Main/LaunchScreen、16 NIB、37 本地化目录、storm 三库、helper 和 caller pin 已核对。SHA-256 `73d51b6612c9a7c21e5e6050a988c67303876023deeb7d10e97447a51fc78288`。只迁移精确匹配的旧 helper。输入与方法见 plj110/sileo/README.md，旧包保存在 plj110/out/ui251/original-app。待验 PID1 三项 errno、LS、冷启动、标签页和受控调用。
  - **VDEC** ready=0，未上机。单次内核探针串接 160/176 授权回调、同票据 adopt、双核启动、epoch/tag 去重、注销、双计数栅栏和 codec WB 同步，177 不动。成功和超时均保留已绑定映射。6 个主机脚本通过，含模拟平台 13 场景。缺真实平台调用方、常驻表授权、IRQ/固件通知与 ACK、非 ACP 布局、生产端互斥、AXI 排空与停机证明。普通候选只查 vdecctl status。单域另用 plj110_vdec_proof=1 + root vdecctl prove-codec。双域接线后再验 b100/SHM、Main/Main10 和 HEIF 像素，见 plj110/hevc/README.md。
  - **UFS** MCQ 仍默认关。提交时发布 tag，修扫描时间倒挂、跨队列误完成、同步 tag 发布及提交/完成错误竞争。legacy 只用 bounce。前轮 105/105 主机通过，含旧名 GPT/FDT、非对齐和超时隔离；真超时仍会拒绝后续 I/O。本轮 MCQ 专项 2/2，含缺省及非 1 参数在 MMIO 前返回。默认开启前需留存各队列提交/完成计数、超时隔离和对照读回结果，待长时混合读写、队列回绕、相机并发及数据回读，确认无 stray、超时、I/O error 和复位；直接 DMA 超时尚无安全撤销证据。
  - **MIC** PlayAndRecord 复查 D421 四路 DSPG 与 HAL 4 通道单源；修 dequeue 后 NOWAIT 锁忙导致同周期重试二次消费。PCM、时间戳/重试、生命周期及 HAL ASan/UBSan 通过。待重复录音并与扬声器并发，核验非零有效 PCM、无丢帧、无 -10875 和停止后可重开。

- **最新 boot 已实测** `plj110-20261220-210119-04d9d881` / `plugins-sil-2193`：boot `plj110/out/ios27-plj110-fileset-plj110-plj110-20261220-210119-04d9d881-r2193-boot-r1/boot.img`（16,982,016 B，SHA-256 `4a1abd5de2d3eb5dda533a530bd188579595bc66fda5fd96cc41502c8304fc85`），配对 identity 仍为 `91ce589f5cb1...`，与已写 mailbox 一致。包含当前树全部改动：Apple ID hook 补齐、最新 GPU tiler OOM 分组终止、音频 peak/gain 诊断、相机 60 fps、UFS MCQ 默认关闭等。认证 dylib 已重编为 139,088 B，SHA-256 `67d91761e3bbfcdb7838aa21f3260fdd914b001215015c493fa6f138ffd302d0`，与 `plj110_apple_auth.inc` 一致。USB 日志 `.local/plj110/logs/plj110-20261220-210319-a4ff2217-usb.txt`，`test ✓ 124.9s`、0 panic；插件 allowlist 命中 2193，GPU 出帧计数一致。设备已回 Android，统一日志已只读提取并解码至 `.local/plj110/logs/ios27-disk-20261220-210319-a4ff2217-r2193/decoded.tsv`。
  - **Apple ID 仍未通**：新补 AKNative/AKProvisioningService/AKProvisioningController selector 并不足以改变登录入口。统一日志显示 `unixnu-anisetted` 已启动（13:04:02Z），但 `akd` 登录前仍在原生 ADI provisioning：13:04:56Z 连续出现 `Start provisioning response code: 200/503`、`ADIProvisioningEnd -43004`、`ADIGetIDMSRouting -45059`；最终登录失败链为 `Start provisioning response code: 503` → `No response body for start provisioning request!` → `AKAnisetteError -8007` → `Failed to generate authentication parameters -8001` → `AKAuthenticationError -7018`，Preferences 同步报同一错误。计数：106 次 routing 失败、24 次 provisioning end 失败、94 次 -8004、118 次 -8007、5 次 -7018。下一步按上游补上 iOS 27 实际走到的请求/provisioning 入口，优先对照 `AMSAnisette` / `AMSAnisetteProvisionTask` 与 GSA `GsService2` 请求头链，并在 hook 命中处加一次性计数，避免继续无证据重刷。
  - **AMS hook 候选实测仍未通（用户要求追加，仅本轮）**：额外编译并刷入 `plj110-20261220-211356-5bf619b0`（boot SHA-256 `c9280fb74e5e3ad1fa3ed01663095ad55cb6bfb49eb609d9fd05e94e8cb1a6f1`，认证 dylib 157,136 B / `9c41d4a01ff8044dafd0fb56e11ed4b6a3e76a0ff06874943d2441eb39ce29ed`），新增上游 AMSAnisette/ProvisionTask hook 与 `amsaccountsd`/`mediaserverd` 注入目标。USB 日志 `.local/plj110/logs/plj110-20261220-211808-f71d093a-usb.txt`：`test ✓ 124.8s`、0 panic，dylib 已替换 staged，`akd` 与 `Preferences` 仍获 DYLD insert；没有新增 hook 命中标记。统一日志 `.local/plj110/logs/ios27-disk-20261220-211808-f71d093a-r2193/decoded.tsv`（UTC 13:20–13:24）中 `unixnu_ios_auth`/`AMSAnisetteProvisionTask` 命中 **0**，最终登录失败链为 `-43004 → AKAnisetteError -8001 → AKAuthenticationError -7018`；计数 159 次 routing 失败、26 次 provisioning end 失败、50 次 503、110 次 -8004、196 次 -8007、5 次 -7018。结论：新增 AMS hook 未装载或未命中，Apple ID 仍走原生 ADI provisioning；下一步先查 dylib constructor 是否在 `akd` 中执行，再决定 hook 安装方式，不再无证据重刷。
- **12/20 r2194 真机（boot `plj110-20261220-203119-c0472152`，plugins 仍为 2193，未写 mailbox）**。日志 `.local/plj110/logs/plj110-20261220-203119-c0472152-usb.txt`，回 fastboot 停住。
  - **UFS MCQ 真机成立**（eea3b6b0 + 451018c4）：`stage=12 active=1`，8 队列，`device_qdepth=4`（`qd_max=3`），三项自检通过；约 90 s 共 9 万条命令 `err=0 stray=0`，中断完成（`irq_empty`/`polled` 各约 0.5%）。启动峰值 rd≈279 MB/s（受需求限制，未做顺序带宽测量）。上一镜像 `202317` 卡在 `disk1 I/O error`：块设备是 512 B 块，异步路径对非 4 KiB 对齐请求返回 EINVAL，被 IOKit 报成 IOError；现改为 EAGAIN 走同步路径，并即时打印前 8 次拒绝/失败（tag、LBA、OCS、sense）。
  - **扬声器**（daa63ad1）：WriteMix 不再全拒，`written=247808`（r2193 为 0）；但 `late_frames=94400`、`silence_periods=517`、`peak=0`。第一周期整段落后被正确拒绝。下一步：确认 `peak=0` 是播放源静音还是 `gStreamActive`/gain 为 0，并查 HAL 周期为何持续落后内核游标（lead 3840）。
  - **相机 60 fps**（08d0c72a，后置 hs_video 4096x2304 / 3772 行，D421 `Video-60` 行）：本轮未开相机，无 `CAMERA: start ... mode=60` 证据，仍为落码未验。
  - **GPU tiler OOM 单组隔离**（1138c5d8）：本轮无 `RENDER OOM`（未开地图），未验。
  - 仍在：gpsd sig6 循环；Sileo 已装出（`files=115`）但 75.9 s sig6 崩溃；NFC `CORE_INIT rsp errno=22`（NCI 2.0 响应 13 B 被拒）。
  - 注意：`plj110.py test` 前须确认无旧 `usb_log.py` 进程，否则日志会被旧进程抢走（本轮 `202317` 只收到 LK 输出）。
- **12/20 r2193 统一日志分析（Android 只读提取，`.local/plj110/logs/unified-r2193-1915/decoded.csv`，2.3M 行，UTC 10:47–11:12 共三次启动）**。r2193 run2 USB：`plj110-20261220-190232-9d679ad2-r2193-run2-usb.txt`。
  - **地图仍使 GPU 停摆**：run2 30.752 `CSF TILER OOM`（插件已是 2193，32 MiB 堆仍不够）→ backboardd 崩溃。需要真正的 tiler 扩堆处理或单组隔离，加大堆不是解。
  - **Sileo 未安装（已修，9b774fc7，未上机）**：内核嵌入包是 CRC32 XZ，内核从未调用 `xz_crc32_init()` → 全部 `XZ_DATA_ERROR` → `SILEO APP files=115 created=0 errno=22`（Installer/rootexec 同）。`xz_dec_init` 内建表；`test_xz_kernel_crc.py` 去掉修复即失败。候选 `plj110-20261220-192423-a735ed50`（17,002,496 B，built=staged=`91ce589f5cb1`，mailbox 不变），未刷机。
  - **Apple ID 报错**：akd anisette 预配失败，`ADIProvisioningEnd -43004`、`ADIGetIDMSRouting -45059`、`AKAnisetteError -8025`；另有 gsa 包无网络路由。未修。
  - **IMS 未注册**：CommCenter `IMS Voice registered: false`、`IMS Feature: OFF`、`tech_mask=[None]`，与旧结论一致（24A446 CommCenter 不开 IMSA 0x21）。
  - **麦克风/音频**：audiomxd `kVirtualAudioObjectRoutingNotSupportedError`（ActivePortsForRouteConfiguration）×128；`Unable to start IO` / `error starting the io engine`（11:10:36）；graph collection 缺 `*_mic_measurement` 等键（Default 级）；内核侧 ADC 数据全 0。
  - **状态栏**：SpringBoard 状态栏在 27 上是 SystemStatusUI `STUIStatusBar`，20 px 下移钩子挂在 UIKit `UIStatusBar_Modern`，在 SpringBoard 从未触发（无 shifted 日志）；provider 被强制为 DynamicSplitMedium（屏幕 418x920）。"太高"的具体量需截图确认。
  - **蓝牙**：bluetoothd 上电、扫描正常，无错误。**AirDrop**：AWDL 有 PSF/MIF 发送与 ROC，`no peer sync yet`；sharingd 无错误。**NFC**：内核初始化并收到包，统一日志无 nfcd，iOS NFC 栈未起。**相机**：内核桥有出帧；cameracaptured 报 `failed to resolve format 'Video-Binned-...'`（超广角）、找不到端口类型对应流、FigMetalContext 错误。
  - **UFS 慢**：驱动 `slots=1` 单命令串行 + 持锁轮询；峰值约 390 MB/s 读（61 KiB 平均、158 µs/次），写经 2 MiB 回弹约 290 MB/s；链路已 G5。需多槽排队。
  - 工具：`apfs_pull.py` 改为读顶层根镜像（apfs_policy 自 12/12 是 cryptex），pinfile 用 `provisioned_pinfile`。
- **12/20 r2193 桌面崩溃修复（4582297d，已真机启动）**。r2192 桌面日志 `.local/plj110/logs/plj110-20261220-184241-02178ec8-r2192-vdecoff-usb.txt` 的根因与处理：
  - **退到 CPU 渲染**：136.655 Maps `CSF TILER OOM ... no grow handler`（NativeV2 每设备持久 tiler 堆只预链 4×2 MiB）→ 提交 uncertain → 内核把整块 GPU 标 `resident->uncertain`（设计上不复位）→ 137.695 backboardd fence `0xe00002ca`，此后一律 `device lost`，backboardd 崩溃。处理：`HEAP_CHUNKS` 4→16（32 MiB，plan 212 项测试通过）。**r2193 未复现地图场景，待验**；真正的 tiler 扩堆处理和单组故障隔离仍缺。
  - **PosterBoard sig6**：`RENDER CLIENT: refuse why=not foreground`（`kIOClientPrivilegeForeground` 即 RunningBoard 的 gpu-denied）→ Metal 设备为 nil → 未捕获 NSException。处理：允许打开，只记 `open while gpu-denied allowed`。r2193 前 100 s PosterBoard 无崩溃。
  - **自动亮度**：shim 写死 `/reserved-memory/mblock-45-reserve-memory-scp_share`，r2192 的 LK 编为 43 → SCP 交接未写入 → `ALS SCP: exit stage=1 errno=35`。处理：shim 新增 `fdt_reserved_mblock()` 按名字后缀查（SCP 两处、GPUEB 一处），`test_fdt_reserved_mblock.py` 5 项通过。**r2193 已实测**：stage 1→11，`ALS: sample valid`、`lux=153`。GPS 的 consys 52/53 仍写死编号（本次未变）。
  - **gpsd sig6 循环**：`GPS: shim qualify failed reason=9`（legacy `gps@40c00000 emi-addr` 校验），且 3e6da843 写明即使通过也"no provider yet"；GPS 数据通路未完成，本轮未修。
  - **麦克风**：内核 DMA 有帧（48112/s），但 `rms=1`、`sdata_in_high=0/1`、影子读全 0：codec 录音 ADC 无数据，需结合统一日志继续查；**音频/主卡**本轮未定位，USB 内核日志不足以判断。
  - **r2193 上机**：用户授权本轮自行回 Android、更新 mailbox、刷机测试。`plugins-sil-2193` 已写入（`update.py` committed），boot `plj110-20261220-190232-9d679ad2`（17,002,496 B，built=staged=`91ce589f5cb1`）。日志 `.local/plj110/logs/plj110-20261220-190232-9d679ad2-r2193-usb.txt`：0 panic，SpringBoard 1 次，崩溃为 gpsd×5、语音合成 AUSP sig9 若干、三个小组件 sig5。**发热**：99 s 时 temp=76 °C、GPU 1.48 GHz util 27%，因发热已回 fastboot（验证 slot b、is-userspace no），手机停在 fastboot。
  - 卡顿：NativeV2 有磁盘着色器缓存，但缓存键含编译器版本，插件换版后首次开机全部现编；日志无命中统计，未证实。
- **12/20 r2192 根盘不挂载根因（已真机启动验证）**。按段 XZ 的 17,002,496 B 候选（xz1，`plj110-20261220-182705-02638cd8`）已进 XNU，8 核在线，但 USB 控制台 `.local/plj110/logs/r2192-182705-tail1-usb.txt` 在 60 s 仍是 `rootvnode is not set`：无 `IOMEDIA: published`、无 `BSD root`、无 launchd。对照 r2175，UFS `initialize()` 在 `VDEC: mode=2` 之后停住。新的 `plj110_vdec_bringup()`（5302b89a，默认开启）在根盘线程上 0.335 s 拉起 MMUP（stage=4 errno=0），0.336 s 打印 `SMMU: probe ... epoch=1` 后不再返回，于是 VCP probe/MIC/HAPTIC/NFC 和 IOMedia 发布都没跑。修复 `50117f72`（分支 `fix/vdec-proof-root-hang`）：SID176 验证改为 `plj110_vdec_proof=1` 显式开启。候选 `plj110-20261220-184241-02178ec8`（boot.img 17,002,496 B，`./plj110 boot` 成功），built=staged=`20660f0778f4`，与已回读的 `plugins-sil-2192` 配对，无需 mailbox；未刷机。复测看 `VDEC INTEGRATE: SID176 proof off`、`IOMEDIA: published`、`BSD root: disk1s1`、launchd/SpringBoard。
  - **18:46 真机**：已授权只刷 `boot_b` 后 `fastboot reboot`（单设备、slot b、is-userspace no、分区 64 MiB 核验）。日志 `.local/plj110/logs/plj110-20261220-184241-02178ec8-r2192-vdecoff-usb.txt`（约 76 s 时 1.9 MB）：0.300 `SID176 proof off`，0.379/0.534 两个 IOMEDIA 发布，0.535 `BSD root: disk1s1`，0.652 mountroot 成功，0.731 加载 launchd，5.821 SpringBoard pid 30 启动（全程只启动 1 次，无 SpringBoard/backboardd CRASH），0 panic，GPU 到 75 s 完成 2276 帧。CRASH：gpsd sig6 循环、PosterBoard sig6、Calculator/WorldClock/BarcodeScanner 小组件 sig5（同一个 sub 0x183d2af54）。屏幕是否显示桌面由用户目视确认。手机停在 iOS，logger 仍在运行，未回 fastboot。
  - 大小：未压缩大版 20,824,064 B 从头全黑，无启动标记；`--compress-fileset`（shim 按段 XZ，587c8ec2）后 17 MB 可进 XNU。
- **12/20 r2192 启动排查**。大版 `170816-1e503eb7`（b6aa9d46，20,824,064 B）用户报黑。小版 `162334-44351fcb`（edc020f7，18,993,152 B）在完整 Android 后配对重测，先有 XNU 画面再黑。USB 30 s 零帧，UFS `console.bin` 仍是 r2175。仅此轮 `.local/plj110/logs/r2192-180551-pstore-console.raw` 确认 shim 进入 XNU，0.155 s IOKit 开始匹配，0.196 s 输出截断。pmsg 末尾为 5 份 CRC 通过的 79（machine_lockdown），无 80（bsd_init）。最后一条 Wi-Fi DT 打印无法定位故障线程。
  - **已更新并回读验证** `plugins-sil-2192`（identity 前缀 `20660f0778f4`，49,143,808 B）。修复改名后包头增长 4 B、设备既有 pinfile / mailbox 路径错配。磁盘 console 解码支持当前 8 字节 `PLJ110UF` 和旧格式，pmsg 兼容内核实际写出的 `x9m`。
  - **主机修复，待实测**。MT6993 的 PSCI CPU_ON 与 CPU_SUSPEND 在改名后误选 legacy 入口，现共用 `plj110_secondary_entry_paddr`，保留 0015 的 arm64e 指针处理。增加两条提前写入 pstore 的 CPU 检查点，交接屏幕后仍记录首次 panic。现为 Android PLJ110 _b，下一步用同一包验证修正版启动。

- **CoreFP JIT 拒绝映射修复已进主机候选，未刷机**：r2175 尾日志 `[12.724] CODE SIGNING: 57[unixnu-corefp-he] vm_map_enter(3): JIT requires RWX: failing.` 对应 `vm_map_enter()` 对非 macOS 的非 RWX `MAP_JIT` 硬拒。新增 [0085-corefp-jit-rwx.patch](plj110/xnu/ios27/0085-corefp-jit-rwx.patch)，只对进程名前 16 字节精确为 `unixnu-corefp-he` 的 helper 放行原有 non-RWX JIT 兼容路径，其他 iOS 进程仍拒绝；helper 用户态和签名未改。0085 已追加到 `plj110-boot.sh` 的补丁链，patch dry-run 干净，最终编译树含该判断。
- **12/19 主机候选** `plj110-20261219-163818-2cdbc1ad` / `plugins-sil-2176`（boot.img `19,333,120 B`）；`./plj110 boot` 成功，未更新 mailbox、未刷机，设备状态未因此改变。`./plj110 boot` 首次暴露并行 IMS 改动引用的 `PLJ110IMS.inc` 缺失；已补最小兼容实现并把 include 接回 `PLJ110QMIAT.inc`，`test_ims_pref_info.py` 3 项通过。该兼容实现不是设备验证过的 VoLTE 方案，信号/IMS 仍需按日志另查。
- **r2176 候选已构建**（plugins-sil-2176，boot.img 19,324,928 B） `plj110-20261219-155102-2bfde2d5`，未写 mailbox、未刷机。设备在 Android，只有无线 ADB。上机需配套 r2176 包和有线 USB 日志/fastboot。
- **r2175 实测证据**：用户授权无线只读提取 Data 统一日志，7 个文件，`.local/plj110/logs/unified-r2175-0416/decoded.tsv`，934912 行，69800 条缺格式。以下优先于旧推断。
  - GPU：q0 的 127 次 r48=4f130000、r50=40000 是索引缓冲区，按 16 位索引算最大结束偏移 0x3fe50，尚余 432 字节。r2176 为恰好 256 KiB 的独立 buffer 映射 272 KiB，逻辑长度不变，新增 FT BO。只缓解潜在越界，未证实是哪次访问。复测看 AS1、GPU 完成与回退。
  - 音视频：Preferences 音钟 85.28 ms 对主机 2.04672 ms。已纠正 24 MHz 倒数位型并加编译期断言，复核 inv、first_off 与时钟比。04:21 的 HEVC 两会话解出 12/109 帧均零丢帧，早于 04:24:59 AwemeLite 启动，不能代表抖音。
  - 状态栏：照片为左侧运营商和 Wi-Fi、无时间。UIKit 默认改选 STUI DynamicSplitMedium，延迟加载时回主队列再取类。核对应用冷启动、横竖屏及上下黑边。源和面板高度均 2760，暂未缩放。
  - 信号：两卡实测 NR，CommCenter 先算出 4/5 格，Data-only 清零分别 25/5 次。MIPC 真实注册快照均到 2，CommCenter 仍 kNotRegistered，SimFiles/Connectivity 为 0。NAS73 已识别 Voice+Sms、kNR。04:20:22 两卡 NAS33 TLV33=02 (IMS) 与 NAS010b TLV01/4 (VoNR) 均拒绝 94。新增 010b 策略字日志，下一步核对真实设置和 IMSA 订阅路径，不能据此伪造语音注册或格数。
  - 主机测试：ffi 80、plan 212、IMS/显示 10 通过，Rust 5 ignored。

- **r2175 上次设备启动（用户已切回 Android）** `plj110-20261219-121607-2e317171` / `plugins-sil-2175`（mailbox 已更新校验通过）/ `boot.img` `19,324,928 B`；95 s 被动 USB `.local/plj110/logs/plj110-20261219-121607-2e317171-r2175-usb.txt`（1,910,040 B，**`panic=0`、`AS1 FAULT=0`**）：
  - **重大突破**：`PLJ110 LAUNCHCACHE27: updated 2474924 -> 2481711 B created=1 errno=0`；**`launchd` 已于 `6.439 s` 成功拉起 `unixnu-corefp-helper[57]` 与 `unixnu-anisetted[66]`**（全程零崩溃、零重启）！
  - `PLJ110 RENDER EXTERNAL: active plugin=PLJ110GeneralMetal2175`；`PLJ110 BRIDGE:` 命中 15 个进程；`PLJ110 BT: scan wire=2041/2042` 全部 32 条 `status=00`；`NAS SysInfo NR SA` 8 条正常上报（`TLV 0x21=1` 与 `0x29=1`）；`CRASH=80` 仅来自 `SiriAUSP`/`MauiAUSP`/`MacinTalkAUSP`/`KonaSynthesizer`/`spotlightknowled`（extension check-in timeout）。
  - **实测结果与两个新铁证（来自 8 s 尾日志 `.local/plj110/logs/plj110-r2175-tail-usb.txt`，28,288 行）**：
    1. **Apple ID 一直转圈（`unixnu-corefp-helper[57]` 被 XNU 拦下 RWX）**：
       `[12.724] CODE SIGNING: 57[unixnu-corefp-he] vm_map_enter(3): JIT requires RWX: failing.`
       需为 `unixnu-corefp-helper` 放行 RWX/JIT 映射以加载 `libCoreFP.so`。
    2. **GPU 仍复现 `AS1 FAULT`（且证明不是 `Slab` `SLAB_TAIL_GUARD` 能挡住的！）**：
       `[254.890] PLJ110 RENDER FAULT: group=1 slot=0 id=14438 phase=completion-wait addr=4f170000 status=041002c3`；`handle=461 gpu=4f130000+40000`，`FT FS sub=14438 n=5201 u1.lo=4f16f8b0`（距 `4f170000` 仅 `0x750`，**落在了 16 KiB tail guard 之内**），且 `FT CS 411471d0 013000004f130000 0232000000040000`、`FT CS 4114dbe0 022300000001fef8 013000004f130000`。说明该 256 KiB WC buffer 并非仅受 `slab_alloc` 限制，或 `u1.lo` 由其他路径分配/未生效。
       - **离线复核**：尾日志内核报 14438，用户态却是 `FT DUMP failed_sub=14439 fault_addr=0x0`。按现有解码器回放留存 q0，182 条 draw 中 127 条 r48/r50 为 4f130000/40000，最后一条为 49eb0000/40000。不能把最后的 u1.lo 直接归给同一 draw 的 r48。大于 8 KiB 的独立 buffer 也可能由池按 2 的幂取整至 256 KiB。
       - **源码已改，主机 cargo check 通过，未打包上机**：故障转储增加按提交去重的 `FT BO`。下次合并候选复现时按 r48 和内核 handle 交叉核对 slab/own/heap；快照只反映转储时状态，unknown 不能排除已释放或复用。
    3. **信号不行**、**抖音无法播放视频**（`PLJ110 AUDIO CLOCK` 仍 `inv=0`，`p125=27 p3=2` 命中）。
  - **Data 卷只读实证**：`unixnu-anisetted`（`809,648 B`, `0755`）、`unixnu-corefp-helper`（`146,672 B`, `0755`）、6 个 CoreFP `.so`（含 `libCoreFP.so` `7,963,136 B`）与 `apns_identity.p12`（`1,701 B`, `0600`）均已在 Data 卷就绪；但 `/private/var/log/unixnu-anisetted.log` 与 `unixnu-corefp-helper.log` **均不存在**，证实 `launchd` 从未拉起任一守护进程。
  - **根因**：`24A446` 原厂 `/System/Library/xpc/launchd.plist` 全部 729 项 `LaunchDaemons` 键前缀均为 `/System/Library`，而 `r2173` `launch_cache27.py` 误用了 `/Library/LaunchDaemons/`。另在 `r2173` 统一日志确认 `akd` 已能连上 Apple（`Start provisioning response code: 200`），随后因 `anisetted` 未运行在 `ADIProvisioningEnd` 报 `-43004`。
  - **修复**：[launch_cache27.py](plj110/apple-auth/launch_cache27.py) 改为 `/System/Library/LaunchDaemons/org.unixnu.{anisetted,corefp-helper}.plist` 并重生成 `plj110_launchcache27.inc`（`2,474,924 → 2,481,711 B`, `new_sha256=d121ace0ec8ceac3`）；[plj110_apple_auth_install.inc](plj110/kernel/src/bsd/kern/plj110_apple_auth_install.inc) 支持从 `r2173` 的 `2,481,697 B` 就地升级（原偏移表在 `2139997`）。

- **r2174 主机构建完成（`plj110-20261219-121205-2d87e42d` / `plugins-sil-2174` / `boot.img` 19,324,928 B，92.4 s，待授权更新 mailbox 并刷测）**：基于 `r2173` 实测尾日志（`.local/plj110/logs/plj110-r2173-tail-usb.txt` 3,017,352 B）与统一日志（`.local/plj110/logs/.local/plj110/logs/unified-20261219-r2173/decoded.tsv` 1,712,104 行 / 417.5 MB），合入 3 项已实证根因修复：
  - **抖音 / `backboardd` `AS1 FAULT`（`0x52c00000`）**：[resources.rs](plj110/metal/NativeV2/rust/plj110nm-ffi/src/device/resources.rs) 为 256 KiB `SLAB_BYTES` 增加 `SLAB_TAIL_GUARD = 16 KiB` 零填充尾保护（`RangeAllocator::new(SLAB_BYTES - SLAB_TAIL_GUARD, CACHE_ATOM)`）；`plj110nm-ffi` 单测 **79 passed, 0 failed**。
  - **视频预览 `AudioSessionClock` 41.67×**：[PLJ110Audio.cpp](plj110/kernel/src/iokit/Kernel/arm/PLJ110Audio.cpp) 将 `kAppleInv`（`1/24e6`）常量页扫描窗口从 `±0x4000` 扩至 `±0x40000`（`±256 KiB`）并打印首命中偏移 `first_off`。
  - **VoLTE / 信号格（`Data-only attached, reporting zero bars`）**：[PLJ110QMIAT.inc](plj110/kernel/src/iokit/Kernel/arm/PLJ110QMIAT.inc) 改为在 `plj110q_registered(j.reg[1]) || nr_registered`（NR SA 下 `j.reg[1]` 为假）时同时上报 TLV `0x21=1` 与 `0x29=1`。

- **r2173 已刷机实测完毕，手机已回 Android（`3B15A200HFQ00000`, `PLJ110 _b completed=1`）！** `plj110-20261219-114342-86755aed` / `plugins-sil-2173` / `boot.img` 19,324,928 B；95 s 被动 USB `.local/plj110/logs/plj110-20261219-114342-86755aed-r2173-usb.txt`（1,831,150 B，**`panic=0`、`CRASH=0`**）+ 尾日志 `.local/plj110/logs/plj110-r2173-tail-usb.txt`（3,017,352 B，`uptime 273–709 s`）+ 统一日志 `.local/plj110/logs/.local/plj110/logs/unified-20261219-r2173/decoded.tsv`（1,712,104 行，UTC `03:49–04:03:58`）：
  - **实测已修复**：**蓝牙能搜到设备了！**（`BT_718 (total=0)`，全部 32 条 `scan wire=2041/2042 status=00`，全程停留在 `gen=1`）；`PLJ110 LAUNCHCACHE27: updated 2474924 -> 2481697 B`、`unixnu-anisetted` `0755`；`PLJ110 BRIDGE:` 命中 14 个进程；`format=503` 拒收 **0**、`argument buffer:` 拒收 **0**；`mic_dspg=0/0/0/0`、`PLJ110 MIC HAL updated=1 errno=0`。
  - **剩余根因（观察自 `r2173` 尾日志 + 统一日志）**：
    1. **抖音（`AwemeLite[1162]`）卡死切回 CPU**：`708.001 s` `backboardd[66]` 在 `handle=3958`（`gpu=52bc0000+40000`，`SLAB_BYTES=256 KiB`）末尾触发 **`AS1 FAULTSTATUS=055002c3 FAULTADDRESS=0x0000000052c00000`**（紧邻 `FT FS sub=43515 n=6866 ... u1.lo=52bff840`，距页界仅 `0x7c0`），触发 `PLJ110 RENDER CLIENT: disabled operation=12`；另 `AwemeLite` 报 **192×** `shader FAILED name=texture_vertex status=-5 (invalid AIR bitcode)`。
    2. **麦克风**：已越过 `AUFIRFilter (-10875)`！新卡点为 `[d42_bottom_mic_general] failed to set DSP graph '*.propstrip' at index 0 - Code=1702388592 "box AUChannelSelector not found"` → `DSPChain.mm:1066` 异常；另有 `[ssrc/inpt/0] !dat on id 47`。
    3. **视频预览**：`PLJ110 AUDIO CLOCK` `±0x4000` 仍报 `inv=0`（`p125=27 p3=2` 命中），`AudioSessionClock` 仍跳变 `58–260 ms`、`FigFilePlayer err=-12864`。
    4. **Apple ID / FairPlay**：`decoded.tsv` 中 `unixnu`/`anisetted`/`corefp` **0** 行；`com.apple.fairplayd(.versioned)` 报 `error = 3: No such process`（`lockdownd`/`amsaccountsd`/`itunesstored` 等）；`appstored` 报 `ams.fairplay Code:655`；`identityservicesd` 报 `SecKeyCreateRandomKey -26275`。
    5. **VoLTE / 信号格**：`CommCenter` 已算出 **`Computed base bars of 5 from model NewRadioSignalStrengthModel`**，但因 `NR SA` 下 `plj110q_registered(j.reg[1])` 为假未发 `TLV 0x21`，仍报 `Ims Voice Support on LTE kNotSupported` 与 `Data-only attached, reporting zero bars`；`SIM1/SIM2 AT+CIREG?` 回 `+CIREG: 2,0,0|OK`。
    6. **酷安**：`cool_xrgb=1179`（`Unsupported image function XRGB`）；`Failed to allocate MTLTexture` 仍有 10 行（`from IOSurface` 完整串 0 行）。

- **r2173 主机构建完成（`plj110-20261219-114342-86755aed` / `plugins-sil-2173` / `boot.img` 19,324,928 B，91.6 s）**：
  - 包含 `r2172`（VoLTE VoPS TLV `0x21/0x29` + PLMN 缓存 + `AT+CIREG?`、Wi-Fi AWDL 限流、蓝牙 `BT_PENDING_MAX=32`、触感软件限幅 `96->127`）及以下全部根因修复（主机单测 `test_scan27`、`plj110nm-ffi objects_tests` 7/7、`launch_cache27.py` 回环校验均通过）：
    - **麦克风**：[tunings27.py](plj110/audio/tunings27.py) + [0067-d93-peripherals-setup.patch](plj110/xnu/ios27/0067-d93-peripherals-setup.patch) 补齐 4 个无 `AUFIRFilter` 的 `4→1` 直通 mic `.dspg`（`bottom_mic`/`back_mic`/`front_mic`/`bottom_mic2`）；[microphone_plugin.c](plj110/audio/microphone_plugin.c) 支持 `'ssrc'`/`'ssra'`。
    - **视频预览 41.67× 时钟**：[PLJ110Audio.cpp](plj110/kernel/src/iokit/Kernel/arm/PLJ110Audio.cpp) `setHostClock` 改为扫描常量页及相邻页（`-0x4000..+0x4000`）精确匹配 `kAppleInv`（`1/24e6`）→ `1e-9`。
    - **NativeMetal V2**：[PLJ110NMV2Resources.mm](plj110/metal/NativeV2/objc/PLJ110NMV2Resources.mm) + [PLJ110NMV2States.mm](plj110/metal/NativeV2/objc/PLJ110NMV2States.mm) 补齐 `format=503`（`'444f'`/`'444v'` 2-plane 4:4:4 YCbCr → RGBA8）与视图映射，并修复 `PLJ110NMV2Texture -gpuResourceID` 返回 `plj110nmv2_texture_gpu_resource_id(self)`；[objects.rs](plj110/metal/NativeV2/rust/plj110nm-ffi/src/device/objects.rs) 保留描述符堆 0 号槽作 null sentinel。
    - **蓝牙 `0x2042 status=12`**：[plj110_bt_scan.h](plj110/kernel/src/bsd/dev/plj110_bt_scan.h) + [plj110_bluetooth.c](plj110/kernel/src/bsd/dev/plj110_bluetooth.c) 追踪 `0x2005`，未设置随机地址时 `0x2041` 自动将 `own 1/3` 回退为 `0/2` 并夹紧 `dup≤1`，同时打印 `rand/t/own/pol/en/dup`。
    - **Apple ID / FairPlay / `launchcache`**：[plj110_appsync_exec.inc](plj110/kernel/src/bsd/kern/plj110_appsync_exec.inc) 为 `0076` 全部 23 个 Apple-auth 目标清除 `CS_RESTRICT|CS_REQUIRE_LV|CS_FORCED_LV`；[plj110_apple_auth_install.inc](plj110/kernel/src/bsd/kern/plj110_apple_auth_install.inc) 将 `unixnu-anisetted` 权限改为 `0755`，并接入 [launch_cache27.py](plj110/apple-auth/launch_cache27.py) 生成的纯增量 `plj110_launchcache27.inc`（`2,474,924 → 2,481,697 B`，`new_sha256=b0329ba94f4aaf1e`，注册 `org.unixnu.anisetted` 与 `org.unixnu.corefp-helper`，零 Apple 字节入库）。
  - 注意：`plugins-sil-2173` 改了插件，实测前需先 `./plj110 update` 更新 mailbox 再 `./plj110 test`（手机当前在 Android `3B15A200HFQ00000`）。

- **r2172 主机构建完成（`plj110-20261219-105504-b1c154ee` / `plugins-sil-2172` / `boot.img` 19,316,736 B，95.1 s，尚未刷写实测）**：
  - 在 `r2170`（Wi-Fi `cid 0x0027` 限流、蓝牙 `BT_PENDING_MAX=32`、触感软件限幅 `96->127`、确认 `0076` 已由 `UniXNU` 合入）基础上，新增 VoLTE 修复：
  - **PLJ110 Android 实测验证**：`gsm.network.type=[NR_SA,NR_SA]`、`gsm.ims.type0/1=[volte]`、`gsm.operator.numeric=[46015,46000]`、`persist.vendor.ims_support=1`、`persist.vendor.volte_support=1`、`LteVopsSupportInfo mVopsSupport=1 mEmcBearerSupport=1`、`NrVopsSupportInfo mVopsSupport=1`。
  - **已合入内核**：[plj110_mipc_bridge.inc](plj110/kernel/src/bsd/dev/plj110_mipc_bridge.inc) 放行只读 `AT+CIREG?`；[PLJ110QMIAT.inc](plj110/kernel/src/iokit/Kernel/arm/PLJ110QMIAT.inc) ① 仅在已注册时缓存最近一次真实 `COPS?` PLMN（防 `SIM2` 瞬态 `65535-2` 重置 VoLTE 动态支持），② 加入 `AT+CIREG?` 启动探测，③ 按 `libqmi` `0x004D/0x004E` 仅在 LTE/NR SA 已注册时上报 TLV `0x21=1`（LTE Voice Support）与 TLV `0x29=1`（IMS Voice Support）。
  - **r2166 统一日志 + USB 日志根因补充定位（2026-12-19，均为源码+日志交叉实证，待合入修复）**：
    - **麦克风不可用**：`PLJ110Microphone.driver` 已加载，但 `audiomxd` 激活 `PlayAndRecord` 加载 `d42_bottom_mic_general.dspg`（`4->1`）时，`AUFIRFilter` 在 `AudioUnitInitialize` 报 `-10875`（`kAudioUnitErr_FailedInitialization`）→ `DSPChain.mm:1066` 异常 → `RoutingManager.cpp:3665 Routing is not supported`，根本走不到 `StartIO`。原因：[tunings27.py](plj110/audio/tunings27.py) / [0067-d93-peripherals-setup.patch](plj110/xnu/ios27/0067-d93-peripherals-setup.patch) 只覆盖了 `actuator`/`speaker` 的 `.dspg`，未替换 4 个引用原厂 `aufx-firf-appl` 校准的 mic `.dspg`；另 [microphone_plugin.c](plj110/audio/microphone_plugin.c) 缺 `'ssrc'`（`!dat` 警告）。
    - **无法预览视频（两处根因）**：① `mediaplaybackd[435]` `AudioSessionClock`（`[AVAudioTimeObserver currentPresentationTime]`）在 uptime `78.11 s` 时报 `3254.68 s`（精确 **41.6667× = 1 GHz / 24 MHz**，`relative jump ratio 40.67`）致 `FigFilePlayer` `err=-12864`——对应 USB 日志 `[9.981]` `PLJ110 AUDIO CLOCK ... inv=0`（[PLJ110Audio.cpp](plj110/kernel/src/iokit/Kernel/arm/PLJ110Audio.cpp#L553) 硬编码 `address + 0x1a8` 未命中 24A446 的 `1/24e6` 常量，且未扫描 `AudioSession`/邻页）；② [PLJ110NMV2Resources.mm](plj110/metal/NativeV2/objc/PLJ110NMV2Resources.mm#L1079) 拒绝 `format=503`（`'444f'` 2-plane 4:4:4 YCbCr `96x96`，`backboardd` 88× `Failed to allocate MTLTexture from IOSurface 0xC6`），并伴随 `backboardd` `Unsupported image function XRGB`（1,898×）与 `CoolMarket` `VTPixelTransferSession -536870201` / `ImageIO decodeImageImp failed`。
    - **蓝牙 `STATUS 718` 每 10 s 重启**：USB 日志 `gen=1` 全序列证实 `0x2005`（`LE Set Random Address`）从未下发（因 `PLJ110Vendor27` 下 `bluetoothd` 仍报 `enableBTSpecAdvertisingSets=0 enableExtendedScanning=0 maxAdvHandles=0` 与 `LE_InitMultipleAdvertising STATUS 3601`）；随后 `bluetoothd` 发传统扫描 `0x200b/0x200c`，[plj110_bt_scan.h](plj110/kernel/src/bsd/dev/plj110_bt_scan.h) 转为 `0x2041`（`status=00`）与 `0x2042`（`Duration=Period=0`）时 MT6653 回 **`status=0x12`**（即 `bluetoothd` 的 `STATUS 718 = 700 + 18`），触发 `Reset scan in LE_Scan` 循环重启。
    - **Apple ID 登录失败 + FairPlay Code 655（四处根因）**：① [plj110_appsync_exec.inc](plj110/kernel/src/bsd/kern/plj110_appsync_exec.inc#L53-L72) 仅对 `bluetoothd`/`MobileSafari` 清除 `CS_RESTRICT|CS_REQUIRE_LV|CS_FORCED_LV`，未覆盖 [0076-owner-compat-inject.patch](plj110/xnu/ios27/0076-owner-compat-inject.patch) 的 23 个 Apple-auth 目标进程（实证 `identityservicesd` 仍触发未拦截的 `SecKeyCreateRandomKey -26275`，`akd` 仍走原生 `ADIGetIDMSRouting -45059`）；② [plj110_apple_auth_install.inc](plj110/kernel/src/bsd/kern/plj110_apple_auth_install.inc#L36) 以 **`0644`**（无执行位）暂存 `unixnu-anisetted`；③ `org.unixnu.anisetted.plist` 与 `org.unixnu.corefp-helper.plist` 仅放在 `/Library/LaunchDaemons/`，被 iOS 27 `launchd`（走 `/System/Library/xpc/launchd.plist` 缓存）完全忽略，两进程均零启动；④ `fairplayd.H2` 被 `plj110_fairplay` 默认禁用。
    - **NativeMetal V2 额外实证缺陷**：① `format=503`（`'444f'` 2-plane `96x96`）被拒；② [objects.rs](plj110/metal/NativeV2/rust/plj110nm-ffi/src/device/objects.rs#L40) 描述符堆 slot 从 **`0`** 分配，但 [PLJ110NMV2ArgumentEncoder.mm](plj110/metal/NativeV2/objc/PLJ110NMV2ArgumentEncoder.mm#L340) 用 `!rid._impl` / `!s->_resourceID` 拒绝 0 号槽（直接命中 `tccd` `[63.592] argument buffer: texture has no descriptor-heap entry`）；③ [PLJ110NMV2Resources.mm](plj110/metal/NativeV2/objc/PLJ110NMV2Resources.mm#L610) `PLJ110NMV2Texture -gpuResourceID` 返回 `_gpuVA` 而非 `plj110nmv2_texture_gpu_resource_id(self)`。另证实 `r2166` `PLJ110 RENDER cache-dirty` `skipped_res_avg=0`（WC BO 本身不走 CIVAC 跳过）。
    - **相机启动慢 & 致命 `-12780` 循环**：首开 `ConfigID 5`（`PresetHigh`）正常出帧，但 `02:28:32.245 -> 34.226` 耗时 **1.98 s**（期间 `CLIoHidInterface {65280, 3}` 每 250 ms 轮询）；切到 `ConfigID 9`（`PresetInputPriority`、`1920x1080` + `Microphone -> Iris 4032x2268`）时 `BWFigCaptureDevice copySynchronizedStreamsGroupForStreams` 找不到 sync group，随即 `BWMultiStreamCameraSourceNode.m:5182` 报 `-12780` 触发 702× 恢复死循环；另有 `VCPRender`/`relightFullsizeInput` `imageblock` 编译失败。
  - 待刷测 `r2172` 或合并以上已定位修复再统一构建测试（手机当前在 Android）；酷安重复头像与锁屏三角形在 `format=503` / `gpuResourceID` / `XRGB` 修复后继续验证。

- **r2166 整轮 `./plj110 cycle` 实测通过，设备停在 fastboot（b 槽 64 MiB）！** 候选 `plj110-20261219-102108-7e4d8274` / `plugins-sil-2166`（mailbox 已更新并校验通过，`scope=1/2 errno=0`，含 `corefp-root`）/ `boot.img` 19,316,736 B（含 `apns_identity.p12` 私钥，勿外传/入库）；USB 日志 `.local/plj110/logs/plj110-20261219-102108-7e4d8274-usb.txt`（20,043 行，96 s，**`panic 0`、CRASH 24、`shown_gpu_seq=6001/6001`**）。
  - **实测已验证生效（对比 r2162）**：
    - `PLJ110 APPLE AUTH`：全部 5/5 项暂存 `errno=0`（含 `libunixnu_ios_auth_compat.dylib created=1`、`apns_identity.p12 errno=0`、`launchdaemon plist errno=0`）。
    - **`tccd` / `newArgumentEncoderWithBufferIndex:`**：**15 次 + 连崩 → 0**。
    - **`newTexture allocation failed`**：**39 → 0**（`backboardd` 自动堆溢出回退正常触发 8 次）。
    - **`upload ring full`**：**33（丢帧闪屏）→ 0**。
    - **温度 / 热限频 / 频率**：`temp` **76–81°C → 63–68°C**；GPU `limits` **7/56 → 0/56**（按需 `390–1586 MHz`）；CPU `request` **1.0–1.2 GHz → 1.6–1.8 / 1.8–2.2 / 2.15–2.45 GHz**（约 2×）；`PLJ110 SCHED` `scene=light` 驻留 528 tick，`up=264/321/290`（此前 28,620 空转）。
    - **`PLJ110 RENDER DIRTY (plj110dc)`**：**`ON`**（`entries_avg=3..24`）；`storage_us` **29–30 µs → 19–20 µs**。
    - **`format=503` 限流并定位**：1,132 行 → **8 行**，实测为 `fourcc=34343466 ('444f') planes=2 size=96x96 mips=1 samples=1 usage=0x1`（`backboardd`）。
  - **已拉取并解码 r2166 盘日志 + 统一日志**（`.local/plj110/logs/r2166-manual-disk.log` 8.38 MiB / 60,980 行；`.local/plj110/logs/unified-20261219-r2166/decoded.tsv` 21 文件 / 2,228,674 行 / 528 MB，UTC 02:23–02:37）：
    - **Wi-Fi 92% 日志刷屏（已修复待编译）**：`r2166-manual-disk.log` 中 56,116/60,980 行由 AWDL CNM 16 ms 超时触发 `plj110_wifi_rc_diag("no event")` 每次转储 ~45 行 PCIe/RC/ATR 寄存器导致。已在 [PLJ110WifiNet.inc](plj110/kernel/src/iokit/Kernel/PLJ110WifiNet.inc) 限流（`ms <= 50` 不再转储寄存器，短超时/未命中仅首 4/8 条及每 256 条打印）。
    - **信号空心不显示真实强度 & VoLTE（根因定位）**：① `CommCenter` 已收到真实 5G NR 信号并算出 **`base bars of 4` / `5`**，但双卡 `CS: false, PS: true`（5G NR SA 无 CS 域且未注册 IMS 语音），触发 **`Data-only attached, reporting zero bars`**；② `24A446` `CommCenter` **根本不打开 `IMSA(0x21)`**（仅打开 `CTL/WDS/DMS/NAS/WMS/VS/UIM/WDA/DSD/BSP/ELQM/SFT`），而是走 `libIPTelephony.dylib` 经 `ims` PDN 注册；③ `SIM1` 已拿到 `NAS73` `bb_mask=[Voice+Sms]`、`kDataContextBB`，但 `NAS GetSysInfo(0x4d/0x4e)`（[PLJ110QMIAT.inc](plj110/kernel/src/iokit/Kernel/arm/PLJ110QMIAT.inc#L458-L518)）未上报真实的 **LTE/NR VoPS（`ims_voice_support`）TLV**，导致 `1.1/2.2 Ims Voice Support on LTE changed to kNotSupported`、`ConnectionAvailable(BB: false)`、`qualifiedToBringupPDN[0]`；④ `SIM2` 因 `PLMN: 65535-2` 重置了 VoLTE 动态支持并把 `IMS pref(3)` 报成 `bb mask 0`。需从调制解调器读取真实 VoPS（如 `AT+CIREG?` / `C5GREG`）并在 `GetSysInfo` 上报，同时排查 `SIM2` `mnc_digits==0` 时缺 PLMN TLV 的问题。
    - **蓝牙不行（两处根因定位）**：① 手动运行期 `BlueTool[162] script=boot` 每 5 s 返回 **`errno=55`（`ENOBUFS`）**，源于 [plj110_bluetooth.c](plj110/kernel/src/bsd/dev/plj110_bluetooth.c#L453)（及 532/834/850 行）`pending_count==8` 队列打满；② 统一日志仍见 `bluetoothd` 报 `Invalid chipset 65535` 与 `LE_Scan STATUS 718 (status=65535)` → 触发重启。
    - **Apple ID 登录失败（根因定位）**：`akd` 报 `ADIGetIDMSRouting failed! Error: -45059` → `Start provisioning response code: 503` → `No response body for start provisioning request!` → `AKAnisetteError Code=-8007`；`identityservicesd` 仍报 `SecKeyCreateRandomKey failed: -26275`（`<sepk:* kid=0000000000000000>` / `AKSError=-536870201`）；`appstored` 报 `ams.fairplay Code:655`。`decoded.tsv` 中未见 `unixnu`/`ios_auth_compat`/`corefp-helper` 输出行（需核对注入是否实际生效及 `apsd` 缺失 UUIDText `E8974C2B615E38B18DC16F058B313476`）。
    - **振动太弱（已观察到数值原因）**：实测 `in_peak=16085 -> peak=52/127`（仅 41%）。[plj110_haptic_convert.h](plj110/kernel/src/bsd/dev/plj110_haptic_convert.h#L49) 非 `RETUNE` 路径限幅 `96/127` 且线性缩放；[plj110_haptic_aw8693xs.inc](plj110/kernel/src/bsd/dev/plj110_haptic_aw8693xs.inc#L361) 配置 `gain=0x80`（reg `0x07`）与 reg `0x54=0x5a`（`VBAT protect + half gain`）。
    - **显示/灵动岛确认**：实机运行 `plj110_fill_layout=1`（`logical=1254x2760` / `418x920 pt`，`physical=1256x2760`）；`24A446` DSC 无“18 Pro 小灵动岛”，[0004-plj110.patch](plj110/xnu/ios27/0004-plj110.patch#L5546-L5554) 已清空 override 走原生选择。
    - **相机启动慢（待继续）**：`cameracaptured` 日志见大量 `failed to resolve format 'Video-Binned-FES-240' / 'Video-FES-60' / 'Video-4by3-Low-Resolution' / 'Photo'` 与 `WhiteBalanceGain (err=-12787)`。
    - **待继续排查**：酷安“最近更新”5 个头像显示为同一张图片（`IMG_1841`）、应用内滑动卡顿、锁屏液态玻璃时钟放射三角形（`IMG_1837`/`IMG_1842`，已排除 `DirectDrawTemplate` 复用 `VERTEX_LIMIT` 与 `plj110nmv2_surface_root` 释放后别名）。

- **r2162 第九轮（`0084-sample-sched.patch`）已实测，重大里程碑：爱思助手成功安装并启动酷安（`CoolMarket.app` 16.7.3）！** 候选 `plj110-20261219-021840-146b937c`（`boot.img` 19,312,640 B，沿用 `plugins-sil-2162` mailbox），被动 USB 日志 `.local/plj110/logs/plj110-20261219-021840-146b937c-usb.txt`（未自动重启）。
  - **`installd` 调度与速度验证（20× 提速）**：空闲时 `pri=4 base=4 bg=1 qos=2`，安装期间自动升至 `pri=20 base=20 bg=0 qos=3`（`usr=0.73→3.86→6.80 s`），**~22 s 装完**（`110 s → 132.974 s`；对比第 8 轮 438 s）。`144.100 s` `CoolMarket` 启动，`156.334 s` 挂载 NativeMetal V2 GPU。
  - **新问题（待排查）**：用户反馈**“权限管理有问题，无法正常申请权限”**。待确认具体权限项并拉取本轮 `CoolMarket` + `tccd` 统一日志（旧日志已见 `tccd` 报 `Failed to issue generic sandbox extension for class: com.apple.tcc.kTCCServiceAddressBook` 及 `IDENTITY_ATTRIBUTION`）。
  - **待核对**：`boot-ios27.json` 已恢复 `plj110_sample_procs=MobileSafari`。

- **r2162 第八轮（`0083-storm-daemons-off.patch`）已测完并回 Android `PLJ110 _b completed=1`，拉取统一日志重大突破**。候选 `plj110-20261219-015005-20449327`（`boot.img` 19,312,640 B，沿用 `plugins-sil-2162` mailbox）；统一日志 `.local/plj110/logs/unified-20261219-0205-r2162/decoded.tsv`（22 文件，2,920,597 保留行，`skipped_rapportd_prune=0`，UTC 17:53–18:05）。
  - **全部日志风暴源已彻底清零**：`rapportd` **4.08M → 0**、`BackgroundShortcutRunner` **1.70M → 0**、`searchpartyd` **59.6% → 0%**、`BlueTool` **96k → 0**、`bluetoothd` **398k → 54k**（总滚动日志 **69.7 MB → 8.86 MB**，降近 8×）。另见 `Preferences` 开着时刷 `Continuation already resumed by waitForScanFinish()` 1,055,168 条。
  - **CoolApk（`com.coolapk.app` 16.7.3）已完整安装成功！**：
    - `18:05:24.296` `Success (End) : Install (New)`
    - `Install successful for (Customer:com.coolapk.app); Staging: 3.20s; Waiting: 0.03s; Preflight/Patch: 342.36s, Verifying: 81.77s; Overall: 438.39s`
    - `AppSync` `ldid` 签名与所有嵌套 Framework 校验均已通过（`18:05:20` `INTERNAL-ONLY BEHAVIOR: allowing bundle ... despite its ad-hoc signature`）。
    - **唯一待优化**：为什么 `Staging` 仅 `3.20 s`，而 `Preflight/Patch`（`installd` 内部扫描/拷贝）耗时 **342.36 s**、`Verifying` 耗时 **81.77 s**（合计 438 s）。若定位到 `Preflight/Patch` 慢因，即可把安装从 7 分钟压到数秒。

- **r2162 第七轮（`PLJ110BlueTool27Daemon.c` 退避）已完成并拉取统一日志，已回 Android `PLJ110`**。候选 `plj110-20261219-011735-03e2bda3`（`boot.img` 19,312,640 B，沿用 `plugins-sil-2162` mailbox）；统一日志 `.local/plj110/logs/unified-20261219-0136-r2162/decoded.tsv`（17 文件，3,134,535 保留行，另过滤 `rapportd` 2,263,355 行，UTC 17:21–17:36）。
  - **`BlueTool27` 退避验证生效**：`bluetoothd` 日志占比从 **40.4% → 4.2%**（398k → 153k），`BlueTool`（11.5%）跌出前 20；仍烫的主因是 `BackgroundShortcutRunner`（1,700,565 条）、`rapportd`（2,263,355 条）及 `searchpartyd`（17:36:06 Memory Rollover 占 **59.6%**）。
  - **`installd` 关键突破（证实是 168× 饥饿/卡顿，非死锁）**：对比完全相同的 `/System/Library/` 扫描（`OSAnalytics.framework` → `Accessibility.framework`）：
    - `17:00:53.220` → `17:00:55.396`（Placeholder）：仅 **2.17 s**；
    - `17:25:40.421` → `17:31:46.500`（Customer）：拉长到 **366.08 s（168× 慢！）**，每个子区间全部慢 **96×–500×**（例如 `OSAnalytics→CoreALD` 0.10 s → 50.96 s，`USDKit→PencilPairingUI` 0.19 s → 47.27 s）。
    - `17:32:00.609` 终于走到 `estimatedMemoryUsageToValidate`（`CodeResources` 不存在），`17:32:01.020–.791` `trustd` 仅用 **0.77 s** 完成评估并返回；之后至 `17:36:08` 无后续日志（疑仍受饥饿拖慢）。
    - 主因高度指向 `BackgroundShortcutRunner`（1,700,565 条，`17:23:01–17:28:31`）、`rapportd`（2,263,355 条）、`searchpartyd`（59.6%）打满 CPU/`logd` 导致低优先级 `installd` 被饿死。
  - **磁盘清理已完成**：删除旧 `plj110-*`(324)、`ios27-*-fileset-*`(260)、`nmv2-plugins-r*`(102)、`plugins-sil-*`(61，保留 `plugins-sil-2162`)、旧 `unified-*`(22)，`/` 可用空间 **2.8 GiB → 146 GiB**，`prepare-local.py --check --ios27` 校验通过。

- **r2162 第六轮（`PLJ110Storage.cpp` 1 MiB 常驻 bounce + `PLJ110 MEDIA IO(5s)` 遥测）及长时手动复测已完成，已回 Android 并提取统一日志**。候选 `plj110-20261219-004713-ec20b560`（`boot.img` 19,312,640 B，沿用 `plugins-sil-2162` mailbox）；200 s USB `.local/plj110/logs/plj110-20261219-005251-49a15978-usb.txt`（3,042,543 B，panic 0，CRASH 10 仅 `spotlightknowled`/`gpsd`）；统一日志 `.local/plj110/logs/unified-20261219-0100-r2162/decoded.tsv`（21 文件，2,362,302 保留行，另过滤 `rapportd` 4,079,979 行，UTC 16:53–17:04）。
  - **UFS/APFS 传输本身极快，排除底层 I/O 吞吐瓶颈**：`rd=plj110apfs` 走 `PLJ110Storage.cpp` → `plj110_media_read/write/sync`。200 s 实测读 390–483 MiB/s，写最高 `97,048 KiB / 0.142 s`（**683 MiB/s**），`SYNCHRONIZE CACHE` 约 **360 µs/次**，`plj110ufs_lock` 等待稳态仅 **0.05–2.4 ms / 5 s**；`126–183 s`、`193–199 s` 磁盘 99% 空闲。
  - **安装卡点精确时间线**：`17:00:51.596` `pid 320` 提交**已解压目录** `/private/var/mobile/Media//PublicStaging/CCFCFA5F/Payload/CoolMarket.app`；`17:00:52.942`–`17:00:55.790` `com.coolapk.app` **Placeholder 安装成功**（2.84 s，`Made container live`）；`17:01:02.152` `installcoordinationd` 提交真实包 `CCFCFA5F`（Customer），`17:01:09–17:01:13.919` 完成 `container_query` 后，`installd[268] tid 7012` 再次**静默卡死**直到 `17:04:05`（连已解压目录也卡，与第五轮 `Bom.framework` `run=1` 递归拷贝循环吻合）。
  - **发热主因（日志风暴根因已定位）**：6 分钟内产生 **> 5.3M 条统一日志**：
    - `rapportd` **4,079,979** 条（`After pruning 0 records...`）；
    - `BackgroundShortcutRunner` **748,658** 条（`[ToolDatabaseWriter] heartbeat`，**每 ~4.6 µs 一条**，200 kHz 死循环）；
    - `bluetoothd` **398,024** 条 + `BlueTool` **96,434** 条：`bluetoothd` 先因 **`Unknown chipset 0`（`reason=718`）**每 ~10 s 重启，停读 UART 后触发 [plj110_bluetooth.c](plj110/kernel/src/bsd/dev/plj110_bluetooth.c) `rx.error=EOVERFLOW (84)` 锁死 `UART_INTID`，随后 [PLJ110BlueTool27.c](plj110/bluetooth/PLJ110BlueTool27.c) 不断返回 `errno=84` 触发 **~90 Hz 死循环重试**。
  - **用户已确认**：振动正常、Finder 配对正常、**短信正常**；扬声器待人工听感确认；PLJ110Installer/安装与发热待继续处理。

- **r2162 第五轮（`plj110_sample_procs=installd` 采样）已测完，设备停在 fastboot（b 槽 64 MiB）**。候选 `plj110-20261219-003926-34b6785f`（`boot.img` 19,312,640 B）；USB `.local/plj110/logs/plj110-20261219-004225-543598fe-usb.txt`（2,402,033 B，panic 0，CRASH 16）。
  - **PLJ110Installer `ExtractingPackage` 根因定性（非死锁）**：四轮采样（60.174 / 70.175 / 81.640 / 91.641 s）均命中 `installd[301] t1` **`run=1`**：依次位于 `libsystem_platform`（`memcpy`）、`libsystem_kernel` syscall `0x5c`（`fcntl`）、`3`（`read`）、`4`（`write`），上层全为 `Bom.framework` -> `MobileInstallation+0x2138` 正在逐文件解压 70 MB IPA。说明并非死锁，而是 **Bom 单线程解压/读写在当前 PLJ110 UFS/APFS 路径上耗时超过 90 s 测试窗口**。下一步排查 `plj110_ufs.c` 读写吞吐或用小 IPA 验证完整安装闭环；`boot-ios27.json` 已恢复 `plj110_sample_procs=MobileSafari`。

- **r2162 第四轮（复测 PLJ110Installer）已测完，已恢复 Android `PLJ110 _b completed=1` 并提取统一日志**。USB `.local/plj110/logs/plj110-20261219-003259-35c4ae15-usb.txt`（2,122,647 B，panic 0，CRASH 9，零 BlastDoor 崩溃）；统一日志 `.local/plj110/logs/unified-20261219-0033-r2162/decoded.tsv`（11 文件，667,906 行，UTC 16:33–16:34）。
  - **PLJ110Installer 卡死根因签名**：`16:33:48.558` `installd[286]` `tid 2719` 已收到并开始执行 `-[MIClientConnection _doInstallationForURL:...] Install of "/var/mobile/tmp/.../install.ipa" type Customer (LSInstallType = 0, Domain: MIInstallationDomainDefault) requested by PLJ110Installer (pid 320 (501/501))`；随后 **`tid 2719` 永久阻塞在 `ExtractingPackage`**（无后续日志，`MobileInstallationHelperService[266]` 零日志）。`16:34:21.987` 划掉 `pid 320` 后，`16:34:27.276` `PLJ110Installer[408]` 重连，但串行队列 `tid 2719` 仍未释放。下一步用 `plj110_sample_procs=installd` 抓取 `tid 2719` 精确调用栈。

- **r2162 第三轮（ACM `VerifyPolicy` 改 `satisfied=1, state=2`）已测完，设备停在 fastboot（b 槽 64 MiB）**。候选 `plj110-20261219-002737-9f48d635`（`boot.img` 19,312,640 B，沿用 `plugins-sil-2162` mailbox）；USB `.local/plj110/logs/plj110-20261219-003032-b850ca96-usb.txt`（2,192,758 B，panic 0，CRASH 17，零 BlastDoor 崩溃）。
  - **Finder 配对**：**用户确认可以配对**。70.587 s `cmd=0x03 rc=0` 后**完全跳过 `LocalAuthenticationUIService` 密码框**，随后 70.587/74.550/74.620 s 见三次 `cmd=0x33 rc=-5`（不影响配对成功）。
  - **PLJ110Installer**：第二轮用户确认卡在 `ExtractingPackage`（70 MB IPA 持续卡死），待采样/排查 `installd` 与 `MobileInstallationHelperService`。
  - **音频 / 短信**：`gen=4..6` `peak=133`，`MessagesBlastDoo[368]` 3 次 `reported sandboxed`、零崩溃。

- **r2162 第二轮（含 AKS `sel 42` 与 PLJ110Installer 进度）已测完，设备停在 fastboot（b 槽 64 MiB）**。候选 `plj110-20261219-002117-2f93827c`（`boot.img` 19,312,640 B，沿用 `plugins-sil-2162` mailbox）；USB `.local/plj110/logs/plj110-20261219-002414-fc2de954-usb.txt`（2,105,020 B，panic 0，CRASH 20，零 BlastDoor 崩溃）。
  - **Finder 配对**：`PLJ110KeyStore sel 42`（`_aks_verify_password`）72.383 s / 79.470 s 均返回 `0x0`，随后 72.384 s 见 `cmd=0x03 rc=0`、`cmd=0x09 rc=0`，79.472 s 见 `cmd=0x33 rc=-5`。屏幕与 Mac 端结果待用户反馈。
  - **PLJ110Installer**：已接通 `MIInstallerClient` 进度回调实时刷新弹窗，待用户反馈卡住时弹窗上的阶段文本。
  - **音频 / 短信**：`gen=1..5` 全部非零 `written > queued`（`peak=61/16`），`MessagesBlastDoo[380]` 3 次 `reported sandboxed`、零崩溃；实机听感/短信落库待用户反馈。

- **r2162 首轮合测完成，已恢复 Android `PLJ110 _b completed=1` 并提取统一日志**。mailbox 已更新至 `plugins-sil-2162`；候选 `plj110-20261219-000742-39188b61`（`boot.img` 19,308,544 B）；USB `.local/plj110/logs/plj110-20261219-001031-cd3b2013-usb.txt`（2,182,115 B，panic 0，CRASH 11，零 BlastDoor 崩溃）；统一日志 `.local/plj110/logs/unified-20261219-0010-r2162/decoded.tsv`（11 文件，697,062 行，UTC 16:11–16:12）。
  - **音频 & 触感（CoreAudio 1 GHz 校正生效）**：`PLJ110Audio.cpp` `setHostClock` 除改 `24000000.0 -> 1000000000.0` 外，已同步改写 `CoreAudio` 全部 27 处内联 `125/3` 及 2 处 `3/125`（USB：`p125=27 p3=2`，`inv=0` 待核对偏移）。
    - **扬声器**：`gen=1 written=252544 queued=251520 played=245680 silence_periods=13 peak=61`、`gen=2 peak=13`、`gen=3 peak=16`（此前 `silence_periods=2643, peak=0`），HAL 写入首次稳定领先内核队列且非零峰值入队，实机出声待用户确认。
    - **触感**：**用户确认振动正常**。`gen=7`（55.186 s）与 `gen=14`（56.493 s）均触发硬件：`submitted=113 in_peak=8306/4704 peak=42 go=1 state_or=08 sysst=00 underruns=0`（此前 `writes=0, go=0, expired=406`）。
  - **Finder 配对（越过 ACM `-16`，卡在 AKS `sel 42`）**：`MinimalACM` `VerifyPolicy` 修正为 24 字节后，16:12:29 `cmd=0x03 rc=0` 并实际弹出密码验证框；16:12:35.411 用户输入密码后，`LocalAuthenticationUIService` 调用 `PLJ110KeyStore` `sel 42`（`24A446 AppleKeyStore _aks_verify_password`）返回 `0xe00002c7`（`kIOReturnUnsupported`），触发 `MKB password verification for keybag 0 returned -1`、`Unexpected error while attempting to verify the entered password`。下一步在 `PLJ110KeyStore.cpp` 接通/核对 `_aks_verify_password`（无密码设备语义）及随后的 ACM `cmd=0x33`。
  - **短信 BlastDoor**：**用户确认短信正常**。`plj110_amfi.c` 补 `csblob_get_identity` 匹配 `"BlastDoor"`，多轮 `MessagesBlastDoo` 3 次 `reported sandboxed`，零 BlastDoor 崩溃。
  - **PLJ110Installer（仍未通过）**：16:11:48.674 `PLJ110Installer[365]` 已连接 `com.apple.mobile.installd`，但 `installd[274]` 在 `decoded.tsv` 及原始 `tracev3` 中均无输出行（待用户反馈屏幕上的新报错文字）。

- **r2160 两轮已结束，设备恢复 Android PLJ110 _b completed=1**。mailbox 2160。USB `plj110-20261218-233826-a50682b0-usb.txt`、`plj110-20261218-234401-bb575f5f-usb.txt`，均已核验回 fastboot，panic 0，CRASH 23/21。两轮统一日志 `.local/plj110/logs/unified-20261218-2339-r2160/decoded.tsv`（17 个文件，UTC）。
  - **配对未通过**。首轮 USB 9 字符 iSerial 导致 Mac 配对记录路径错误；从同一台 24A446 读取原生 UniqueDeviceID 存入私有 `.local/plj110/ios27/usb-mux-udid.txt`（保留，勿入 Git）。二轮 `plj110-20261218-234208-e2ca6547` 正确使用 25 字符，已在同一 USB 连接比对相等。ACM GetEnvVar 缺值改回 -7 后，15:45:23.115 Sensor trust verification did finish，原 Storage Code=2 消失；15:45:23.120 lockdownd policy 1028 报 LocalAuthentication -1000，LocationBasedTrustComputer ACM -16。MinimalACM VerifyPolicy 当前只实现未满足的要求，下一步核对真实策略和凭据验证支持，不能强制成功。
  - **安装器待重测**。旧 LS 固定 -4 已改用 MIInstallerClient，实机两轮返回 MIInstallerErrorDomain 2。按用户提供的屏幕提示，仅 PLJ110Installer 在 build.py 补 InstallForInstallCoordination 声明，独立 arm64e 构建、签名声明和 mock 已验证，未进上述两轮。待重新打包并验证实际安装、启动。
  - **短信**。首轮 SIM2 四段 TPDU（token 9–12）全部物理 ACK，CommCenter 分类 User，15:41:17.986 imagent 已交 BlastDoor。UnknownSendersBlastDoorService 从 15:41:18.087 起四度 SIGTRAP。去 slide 后 libswiftCore 0x181edaf54，BlastDoor 0x1b0d53f6c 对应 Sandbox.swift:70 “BlastDoor failed to enter post launch sandbox state”。需接通实际沙箱状态转换，再验落库与重开。第二轮 15:46:09 唯一下行为 VVM，不能作为普通短信验收。短信线程的 NAS73 能力与订阅快照变更尚未进 r2160，修正主机测试后 6 项通过。
  - **音频/触感未通过**。首轮 AUDIO CLOCK 已在 7.564 s 校正，早于触感启动；gen7 written=1108992、queued=1271040、silence_periods=2643、后端提交前 peak=0。触感 gen4 两轮 writes=0，分别 expired=406/73，full=0。优先核对 HAL 回调时间、计划播放时间与实际消费位置，不能据 PA 锁定宣告出声。

- **r2159 主机构建通过，未更新设备 mailbox、未刷机**：`plj110-20261218-232031-8f3a9fe0`，boot.img 19304448 B。r2158 USB 24.404–24.410 s SpringBoard 三次纹理分配失败，首笔 used=934805504、soft=939524096，6303744 被扩大到 8388608。NativeV2 BO 池将 >1 MiB 至 8 MiB 的请求按 256 KiB 分级，保留预算和 fence；plan/ffi 主机 291 通过、5 忽略。需核对峰值和失败数，未证明闪屏因果，锁屏三角仍待定位。


- **12/18 r2158 接手**：`plj110-20261218-225659-53aeb3e3-usb.txt` 确认加载 PLJ110GeneralMetal2158，USB 文件止于 34.519 s，统一日志在 `.local/plj110/logs/unified-20261218-2259-r2158/decoded.tsv`。17.346 s 触感 accepted/submitted/in_peak 均为零，PA 锁定不证明有声。r2157 用户确认超广角可用，发灰、锁屏三角和切应用闪屏仍在，待核对 r2158 表现。
  - SMS 仅证实底层链路：14:59:33 UTC 语音信箱 `vmd` 经 SIM 2 发出 5 字符 `kVVM` GSM7 短信，QMI WMS 请求 0x0020 有响应，`kSMSNoError`。15:00:37 UTC “信息”App 打开时 conversations=0；之后无第二条 WMS 0x0020，也无普通短信发送/接收或送达证据，因此不能据此判定短信功能正常。
  - 拨号前语音栈未就绪：r2158 日志 14:59:16–19 UTC 报 `getIMSCallModelForPersonalityID: Model not found`、`IMS config not found`、`Null IMS Client`、`IMS Voice registered: false`、`IMS Feature: already OFF`，VoLTE/VoNR 均 `NOT READY`；同期网络已 `kRatNR/kRegisteredHome`，默认语音为 SIM 1。归档时段 14:59:13–15:14:04 UTC 内无电话 App 启动或 QMI Voice 拨号请求，故可确认通话前 IMS 配置缺失是强阻塞，但不能定位用户实际点击拨号后的末次拒绝；需拨号窗口的新日志。
  - **已纳入 r2159**：camera_isp.c / camera_device.c 让 BT.709 输出沿用 sRGB 预览的对比度调整，主机核对 4096 项单调性及反解线性差 < 0.009。待同场景预览/成片比对。按用户要求与 GPU 修复合刷。

- **12/18 19:57 `r2156` 合测（`plj110-20261218-195748-cce5e3dd-usb.txt`，panic 0、CRASH 14，设备已核验回 fastboot）**：
  - **相机（三摄探测通过 + 色彩/缩放优化落地）**：
    - [plj110_camera_rails.inc](plj110/kernel/src/bsd/dev/plj110_camera_rails.inc) 修复超广角 `cam_uw_dvdd_alias` 对 MT6661 入口 `hw_op=0x80` 的误拒；[plj110_camera.c](plj110/kernel/src/bsd/dev/plj110_camera.c) 默认开启三摄（`wide 0x9186` + `front 0x0615` + `ultrawide 0x38e5`，均冷探测 `errno=0`；跳过 MCLK `cfg=08` 冲突的长焦 `sensor=4`），可选镜头干净下电失败时降级跳过。
    - [camera_device.c](plj110/camera/camera_device.c) 建出 `3 real streams (wide/front/ultrawide)`，启用行和为 1 的线性 sRGB CCM（告别单位阵发灰寡淡）；[PLJ110Framebuffer.cpp](plj110/kernel/src/iokit/Kernel/arm/PLJ110Framebuffer.cpp) `plj110_nv12_transform` 加入整数 1:1 裁切直拷与无除法递推缩放，`1254×2760 -> 1254×1672` 从 36 ms 降至 6 ms，首帧 `flags=0x3004` 旋转返回 `0`，主摄出流 32 帧无异常。超广角/前摄切换与色彩观感待用户确认。
  - **扬声器 / 振动 / 麦克风（共同根因定位与进展）**：
    - 反汇编 24A446 `VirtualAudio.plugin` 证实：`'spac'` 实际查的是其内部 `DSPGraph` 的 `AUSpeakerProtectionV3`（`aufx spp3 appl`）的 `kAudioUnitProperty_BypassEffect`（`0x15`），而非 HAL 插件自定义属性；且 `D421/VAD/graph_configurations.plist` 缺失 `actuator_general` 与 `speaker_*` 键同时导致扬声器 `HAL Speaker Protection is missing` 及振动 `forced virt chans: 2`（触发 `MultiOutputHapticSynth` `-10868`）。
    - [tunings27.py](plj110/audio/tunings27.py) 与 [0067-d93-peripherals-setup.patch](plj110/xnu/ios27/0067-d93-peripherals-setup.patch) 已补齐 `_actuator_general` / `_speaker_*` 配置并原子安装 `d42_actuator_general.dspg`、`d42_speaker_general.dspg`（`GRAPH SUPPLY: graph=0(1)`）；[microphone_plugin.c](plj110/audio/microphone_plugin.c) 改为 4 声道 S16 并修 `set_data`/`ssrc`（19:21 统一日志已证实 `RoutingHandler_Record_N51.cpp:224` 异常消失）；[actuator_plugin.c](plj110/haptic/actuator_plugin.c) 保持单声道 48 kHz Float32。本轮 USB 日志仍未见扬声器/振动/录音 `START`，需拉取 19:57 统一日志确认新 `.dspg` 加载细节。

- **12/18 r2155 合测候选**。沿用 mailbox。相机 24A446 CMImaging 查询的 IOSurfaceAcceleratorCapabilitiesDict 原缺失，最大缩放比为零使预览中间尺寸夹到 16×16。补能力字典和同范围 NV12 原生裁切、旋转、缩放，目标按客户端申请，查 PLJ110 SCALER: NV12 和发布 Y。
  - r2155 统一日志 audio-haptic.tsv 两次 HAL Speaker Protection is missing，USB AP-only missing mask=0x7f。AP 直驱改为独立 GuardedAP，仅受限幅、隔直、双 PA 状态检查的路径提供 spac，不宣称 DSP 校准。执行器已枚举，合成器初始化两次 -10868，按 SamplerBase 约束改 mono Float32 48 kHz，队列前量化。实际协商格式仍待确认。麦克风 pmbi 已发布，未见 MIC START。主机 NV12、扬声器准入和 HAL 状态、振动队列测试通过，均不代表实物验收。

- **12/18 r2155 已实测，已恢复 Android PLJ110 _b completed=1**。mailbox r2155；构建 `plj110-20261218-182638-18fd2d35`，USB `plj110-20261218-183043-0df41daf-usb.txt`，加载 PLJ110GeneralMetal2155，panic 0、CRASH 14，已核验回 fastboot 后恢复 Android。r2154 用户确认双摄黑屏；r2155 未验收画面或 60 fps。
  - r2155 补多平面直接 store/resolve 通知与 compute/blit shadow 写标记。USB 17 组同 ID/seed 的摄像进程发布与 backboardd 消费中心均 Y=16，mask=0。中间 id155 后期 Y=30–32，最终 id156/160/162 采样仍黑。优先查发布前的预览处理。
  - 只读提取 Data 统一日志 11 文件至 `.local/plj110/logs/unified-20261218-1831-r2155/`，见 decoded.tsv、camera.tsv。UTC 10:32:44.555 BWPixelTransferNode Preview Scaler 使用 16×16 中间缓冲，0° 旋转，两个 TransferImage 均返回 0。VTPixelTransferSession 有 39 次 -536870201（kIOReturnUnsupported）。10:32:53.479 起 VTRotationCeleste -12914，BWPreviewStitcherRenderer.m:1684 断言 18 次，ImageQueueInsertionFailure 9 次。早期黑帧和后期旋转失败尚未证实同因。
  - **状态栏**：`SpringBoard[30] PLJ110 STATUSBAR: DynamicSplitMedium hook installed` 生效；`WidgetRenderer_Default`/`InCallService` 延迟监听正常触发（因无 `STUIStatusBar` 跳过）。
  - **相机帧率/启动**：单遍 EEPROM 预读从 2.46 s 降至 0.63 s；去掉每帧 6 次冗余 AE I2C 与 3 帧忙等后，`cam_native_capture_next_locked` 从 66 ms 降至 14 ms（无 AE 写入时），内核帧间隔从 103 ms 降至 66–68 ms（15 fps），距 30 fps 满帧还差把 `14 ms` 再压到 `< 5 ms`（去掉 `cam_irq_repeat_publish_locked` 剩余的每帧全套硬件 guard 轮询）。

- **12/18 15:52 后摄里程碑与黑屏根因定位（`plj110-20261218-155125-f519f562-usb.txt` + `unified-20261218-1552/decoded.tsv`，panic 0）**：
  - **已修 3 个连续阻塞，后摄硬件→桥接→`CMCapture` 首帧全链路已跑通**：
    1. [plj110_vcp_cold_owner.c](plj110/kernel/src/bsd/dev/plj110_vcp_cold_owner.c)：`plj110_vcp_boot_init()` 默认跳过开机 0.3 s 早启动 VCP（早启动会触发 MMUP `CCF_TST` `HWCCF IRQ vote fail err 19` coredump 并卡死 `MM_2 bit 3`；需时用 `plj110_vcp_boot_early=1`），恢复打开相机时按需启动 VCP（38 ms `errno=0`）。
    2. [plj110_camera_mt6993.inc](plj110/kernel/src/bsd/dev/plj110_camera_mt6993.inc)：`CAM_GUARD_REUSE_NS` 从 `20 ms` 调至 `500 ms`，`cam_sensor_ap_guard` 从 5.76 s 降至 0.40 s，冷启动从 17.2 s（超时）降至 11.5 s。
    3. [camera_frame.h](plj110/camera/camera_frame.h)：`plj110_camera_valid_frame()` 允许 `f->focus <= 1023`（VCM 真实对焦位置 `511`），解除 `first RAW header rejected errno=100`。
  - **实测结果**：硬件与用户态桥接连续采集并向 `PrimaryScaler` 送出 **256+ 帧 1920×1080 `420v`**（约 10 fps，AE/AF 自动对焦扫完 19 步锁到 DAC=552），`CMCapture` 进入 `Running`、`First frame!`、相机 App 快门可点。
  - **快门可点但画面纯黑的精确根因（来自 `unified-20261218-1552/decoded.tsv`）**：
    - `BWPixelTransferNode`（`Preview Scaler`）收到每帧后调用 `VTPixelTransferSessionTransferImage`（走 `cameracaptured` Metal compute 缩放），首次编译后在 `91.722 s`（`07:53:20.442Z`）被 NativeMetal V2 拒绝：`PLJ110 NMV2: commit failed r=-3 malformed batch: compute resource pid=65 caller=cameracaptured`（`plj110nm-ffi/src/device/compute.rs:80` `plan_err` 吞掉了原始 `Error.message`）；3 ms 后 `TransferImage` 返回 **`-21774`**，随后每帧均在 0.2 ms 内直接返回 `-21774` 丢弃，`PreviewDidDisplayFirstFrame = 0`。
    - 另见 `Preview Scaler` 前置报 `using input crop rect ... for intermediate pass to 16 x 16 buffer` 及 `CVPixelBufferCreate width 0, height 0 -> -6661`，且 `cameracaptured` 存在 `VCPRender` / `relightFullsizeInput` imageblock tile shader `-8` 失败。
  - **10 fps 瓶颈拆解**：`interval_ms=102.8` = `read_ms=60.1`（内核帧重排 + 15 MiB RAW 拷贝）+ `process_ms=25.2`（CPU 解拜耳）+ `deliver_ms=14.2`。
  - **下一步**：① 在 `plj110/metal/NativeV2/rust/plj110nm-ffi/src/device/compute.rs` 保留 `plan_err` 真实错误原因并修掉 `cameracaptured` compute 批次拒收（同时核对 `BWPixelTransferNode` `16x16` / `-6661`）；② 出画面后优化内核连续重排/零拷贝与解拜耳路径冲 30 fps 满帧低功耗。当前手机停在 Android（`adb` 正常）。

- **12/18 15:27 `r2149` 联调验收（`plj110-20261218-152439-4f847da6-usb.txt`，`0081-union-root-fsid-attrlist.patch`，panic 0、设备已回 fastboot）**：
  - **状态栏 & 灵动岛**：已验收正常。
  - **PLJ110Installer**：`PLJ110 INSTALLER LS: invalidated removed=2`（清理 `InternalDaemon/*/Library/Caches/*LaunchServices*.csstore`）生效，`LaunchServices installed=1`，仅证明安装器自身注册，未证明 IPA 可装。
  - **Mac USB 配对**：`AppleUSBDeviceMux=1 IOUSBDeviceInterface=1 published` + `IOResources AppleUSBCableType=USBHost` 生效，r2149 用户确认仅枚举，未配对成功。
  - **Safari & WebKit**：`0080-union-traverse-nofollow.patch` 解冻主线程，`0081-union-root-fsid-attrlist.patch` 统一 `vnode_getattr`/`getattrlist` 的 union 根卷 `fsid`/`devid`（修复 `createVolumeURL: no mountpoint for path`），`lsd` 重建后 `com.apple.WebKit.WebContent`、`com.apple.WebKit.Networking`、`com.apple.WebKit.GPU` 全部成功拉起：`Networking` 走 `pdp_ip0` 解析 IPv4/IPv6（`17.253.144.10`、`2409:8c00:2421:1:3::c`、`36.143.194.86`），`GPU` 打开真实 Metal 上下文（`PLJ110GeneralMetal2149`，`gpu_completed=5939`）。另见两条次要线索待后续优化：1 次 `com.apple.WebKit[396]` `sandbox_container_path_for_pid() failed: -1`，以及 `com.apple.WebKit.GPU` 出现 `commit failed r=-3 malformed batch: unknown depth/stencil state`。
  - **Action Button**：`PLJ110 ACTION: GPIO14 down/up` 在 81.7 s / 85.9 s 均有触发。
  - **工具**：`plj110` 已增加 `adb` 端口自动枚举（遇 5037 `EADDRINUSE` 自动切换空闲 `ANDROID_ADB_SERVER_PORT`）；`PLJ110KeyStore.cpp` 补 `#include <sys/mount.h>`，`0080` 补 `bsd/conf/files` 的 `plj110_nfc.c`。

- **12/18 13:27 r2136 联调**。磁盘基线 `.local/plj110/logs/unified-20261218-1258/`。USB 证据
  `plj110-20261218-132114-afef0940-usb.txt`、`plj110-20261218-132512-045afa96-usb.txt`。不要刷
  131553，构造期间调用 aperture metrics 导致 SpringBoard SIGABRT，删除后恢复。用户确认岛出现，
  但信号在左且无时间，UIKitCore Modern 安装后无位移命中，查 SystemStatusUI。
  - Safari 先后卡在 SafariCore+59dc 搜索引擎本地化和 MobileSafari.framework+13c884 读取
    CFBundleShortVersionString。后者直接打开可选 InfoPlist.strings 仍阻塞（363 主线程 60/70 s）。
  - 蓝牙 gen1 扩展扫描 2041/2042 共 32 条 status=00，124 次 LE Meta，未验收设备列表/连接。
  - D421 VAD 和 Haptics 均 restored=1，graph/haptic/adm/config 全 0。audiomxd 117 在 30 s
    AudioToolboxCore _ReportRPCTimeout 后 stackshot 超 5s abort。9381 就绪，未见振动播放或 MIC START。
    扬声器仍缺 0x7f 保护/功放路由。GPS 单次 FDT 收集已接入但 HIF pending，缺 CONNV2 注册，
    gpsd SIGABRT 偏移 +6ada0/+10a44。下轮需保留 shim 失败原因至 XNU，USB 仅得到最初 4072 B shim。
  - Mac ioreg iPhone，usbmuxd 枚举 05ac:12a8，62078 Connect=0，QueryType 收到 EOF，Mac
    0xe8000084。未到信任提示。查 loopback 两端关闭原因，保留原生配对。安装器生成器未更新摘要，
    暂存 ID 恒为空串 SHA 前缀，发布两次 EEXIST。已按文件名/权限/内容摘要修正并接回 plj110。

- **12-18 已刷 boot_b** `plj110/out/ios27-fileset-plj110-20261218-124631-e354e578-r2136-boot-r1/boot.img`
  （19,234,816 B），沿用已配对 r2136。日志 `.local/plj110/logs/plj110-20261218-124803-f6d90d7e-usb.txt`。
  SPI6 CFG2 恢复 0x001f001f（406250 Hz），首包 a5 10 1c 00，0.519 s 开启 LBP，实测多次按下/抬起。
  对照 `plj110-20261218-1236-r2136-usb.txt` 两次 6.5 MHz 启动均读出 4a 20 38 00，识别失败。
  556dd24a 将 0052 和 plj110_keys.c 的 PSCI 改为 TOPRGU SWRST，旧镜像回读 60002003 后卡 Logo。
  本轮两处恢复 PSCI SYSTEM_RESET，保留 watchdog 兜底。90 s 累计 HID 357，6 次 continued header=ff ff 均恢复。
  **自动回 fastboot 仍失败**：94.688 s 回读 60002003，预告 PSCI，随即重新进入 iOS（第二次 LBP 0.508 s）。
  未重发。并行采集的 1236 日志补到第二轮 shim NONRST=0、NONRST2=40002000，无法据此判断 LK 决策。
  下次先核验设备状态，需手动回 fastboot，不能依赖自动回退。
- **PSCI 对照** 12/16–17 有主机结果的 20 份 plj110 USB 日志，重启前有 CAMERA SENSOR CAL 的 9 份全部再入
  iOS，另 11 份无校准、未见二次启动且主机检出 fastboot。相同 11:21:30 内核 112433 成功、123124 失败。
  213329 开始配置但未到校准即返回成功。12/18 124803 也符合；此前 SWRST 无相机也失败，分开分析。
  下一步同一镜像不进相机做对照，核对复位前 TOPRGU +0x20（相机/触感诊断写入）和 +0x24（模式），
  以及相机退出后 MM 电源状态。关联未证明因果；以二次启动优先判失败，勿用事后人工回退的 PASS。

- **此前后摄候选** `plj110/out/ios27-fileset-plj110-20261217-143322-69ca3364-r2116-boot-r1/boot.img`
  （18,751,488 B）。沿用 r2116，未刷机。上轮 142014 实测见
  `.local/plj110/logs/plj110-20261217-142528-42199b2d-usb.txt`，自动回退又进入 iOS，用户手动回 fastboot 后已核验。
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
    plj110_camera_smmu.inc 已细分冷启动 STALL 阶段，初版主机模拟 102 组通过。
    另补 live-record、live-latch、live-timeout 标记。下轮合测查看 STALL 的 step、mmio 与 reads。
  - Safari 采样长行截断已在 0004 改为逐帧短行，sample_symbolicate.py 支持续行和旧记录粘连，
    旧 UFS 识别出 26 条线程记录。补丁已编译，未实测。音频 test_hal_frames 和
    test_actuator_queue 通过 ASan/UBSan，未证明设备格式协商成功。

- **12-17 12:35 硬盘日志提取（r2116，`plj110-20261217-123541-0e097238`）**：设备在 Android
  （`PLJ110`、`_b`、`completed=1`）。对应 `plj110/out/plj110-20261217-123541-0e097238`（切回 fastboot/Android）
  及其前一次实测 `plj110-20261217-123124-8e5cba5d-usb.txt`（r2116，Boot 1 `04:32:02Z`–`04:33:38Z`，
  Boot 2 `04:34:03Z`–`04:35:45Z`，USB 日志在 Boot 2 的 `25.223 s` 中断）的硬盘日志已只读提取至
  `.local/plj110/logs/ios27-disk-20261217-123541-0e097238-r2116/`：
  - UFS 内核盘日志 `ufs-console.log`（`PLJ110UFSLOG` `sequence=57`、`header_crc_valid=true`、2,038,988 B），
    完整覆盖 Boot 2 `0.000`–`102.085 s` 至 `123541` 触发的 `PLJ110 BOOTLOADER ... PSCI SYSTEM_RESET`，
    含 5 轮 `PLJ110 SAMPLE: MobileSafari[370]`（60.2/70.2/80.2/90.2/100.2 s）。
  - APFS Data 卷（`container xid=12841`）只读提取 `db/diagnostics` 15 个文件 + `CrashReporter` 2 个 `audiomxd`
    栈文件（共 17 文件、41,543,224 B，覆盖 Boot 1 与 Boot 2）。
  - 离线解码 `decoded-r2116.tsv`（UTC `04:32:05Z`–`04:35:35Z`，总计 3,787,103 行，过滤 `rapportd`
    2,932,910 条重复清理行后剩 854,193 行，缺格式串 68,444 行）。解码二进制与 24A446 格式串基座已持久化到 `.local/`（见 §3.1）。
- **12-17 10:26 实机**：已回 Android（PLJ110、_b、completed=1）。本次 USB 见
  `.local/plj110/logs/ios27-20261217-1026-usb.txt`，Data 统一日志见同目录 `ios27-disk-20261217-1026/db/diagnostics`。
  CSF MCU boot+PING 成功，PLJ110Render 21 次拒绝均为 not local user，包括 backboardd、SpringBoard。
  Render 打开及 Compute 打开、调用已恢复前台权限检查。候选 plj110-20261217-103324-f2a81c10（r2115）已配对上机，日志
  `.local/plj110/logs/plj110-20261217-104603-fdc0c1f2-usb.txt`。backboardd、SpringBoard、MercuryPosterExtension
  均创建真实 GPU 上下文，94.5 s 时 GPU 提交和完成计数均为 4510，显示统计有已呈现图层。
  新增壁纸交互待验收。设备已回 Android（PLJ110、_b、completed=1），本轮 Data 统一日志已只读提取至
  `.local/plj110/logs/ios27-disk-20261217-104603-r2115/db/diagnostics`（11 个文件）。同目录树的
  `ios27-disk-20261217-104603-r2115/decoded-r2115.tsv` 为本轮离线解码，时间为 UTC。用 24A446
  的 DSC 和对应 UUID 的本地格式串，排除 rapportd 的 2,003,914 条重复清理消息后剩 723,982 行。
  仍有 84,164 行缺少格式串，另有隐私遮蔽。下列行号指此 TSV，USB 行号另注。

- **r2115 故障定位及当前工作树**（未构建新整机候选，未上机）
  - Safari PID 451 启动成功，USB 18137 有 NECP 路由。主线程最后可见偏好更新（591181），
    scene-create 超过 5 秒（627008），随后用户从切换器退出。watchdogd 654436–654438 正文被遮蔽。
    Create Active 0xA182 未见完成回执，同轮 Photos 0x9A1 已完成。两份本地 24A446 镜像的 WebKit
    离线预检通过。下轮合测可用 `plj110_sample_procs=MobileSafari plj110sd=60 plj110si=1 plj110sn=20 plj110_prefcheck=0`
    覆盖约 69 秒打开 Safari 的窗口，核对主线程调用栈。r2115 的 SMP 最后一轮仅到 44.954 秒。
  - 壁纸 Mercury 两次快照均已完成（140746、140772），SpringBoard 对应 BSAction 约 60 秒后
    均超时（652818、655965）。下一步查快照结果回传。Photos PID 428 从 USB 16894 起有 398 次
    render TLS/WLS 合并拒绝。NativeMetal 已补按批分配 TLS、共享描述符与 CORE_MAX_ID，
    主机 Rust 回归 276 通过、5 忽略，plj110nm-ffi 已独立交叉编译 arm64e。渲染阶段 WLS 仍拒绝，
    双平面 420f 的私有格式 500/540 仍未支持。插件变化须重新配对 mailbox 后才能实测。
  - VirtualAudio 两次明确因扬声器保护缺失拒绝路由（15218、378025）。保持保护要求。
    触感服务两次初始化报 -10868（18250、377830）。系统已创建 48 kHz 双声道到单声道转换器，
    需定位拒绝格式的 Audio Unit，未改 HAL 声道数。D93 原厂输入预检仍缺 OS 成员
    `043-70165-666.dmg.aea`，USB 中 ProductIDOverride=195，VirtualAudio 实际报告 ProductID 42。
  - 相机工厂已发布，CMCapture 建立 4 个内建 backing（8767），仅预留及归还流，未看到 graph Start。
    D421 的前置 Video-30 只供 UHD30，超出实际前摄上限。保留 30 Hz FullSensor 和输出上限的
    主机回归，需在实机打开 Camera 时核对会话、格式选择和首帧。


## NMV2 缺失 Metal 特性（2026-12-21 按 r2200 日志真实失败排序）
1. tile shading render-pass dispatch + imageblock seed/writeback（VCPRender/
   relightFullsizeInput，cameracaptured 断言）已落码未真机验：tile PSO 延迟
   变体、compiler 同 workgroup seed/writeback、planner DISPATCH_TILE 切段；
   r2212 plugin 构建/grep 与主机测试通过，未提交未刷机。能力报告仍 NO，
   真机出图验收后再翻。见 plj110/metal/NativeV2/docs/tile-shading-imageblock.md。
2. stitched libraries（Maps 等 5 次 refused）。
3. mesh/object shaders、ray tracing、tessellation（管线创建 refuse）。
4. rasterization rate maps、counter sample buffers、indirect command buffers。
5. function pointers / visible function tables（render 侧）。
