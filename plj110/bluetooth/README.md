# MT6653 native Bluetooth（进行中）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **状态更新 · 2026-12-20 夜班落码（未刷机、未真机验）：** file_errno=13 已定性为 vendor27 标记文件写 root-owned 目录的 EACCES 噪声（bluetoothd 为 mobile+沙盒），非重启根因，标记文件已删、stage 只走 sysctl note/os_log，生成 inc 已重建。ACL/A2DP/HFP 数据面内核为干净直通（scan shim 只改 LE、continuity 只观测、SCO MTK 头转换已在 worker），断点在 stock 侧无证据：新增默认开有界探针（PLJ110 BT LINK 里程碑 512/开机 + PLJ110 BT DATA ACL/SCO/ISO 计数首帧/每1000帧），下轮配对耳机即可分清未发 Create Connection / ACL 通无媒体 / SCO 单向。BTAudioDiag 已补 24A446 UUID 与 audiomxd 进程门（统一日志证 HAL 在 audiomxd 且已向 bluetoothd 注册），但 audiomxd 注入接线未做、暂休眠。
>
> **状态更新 · 2026-12-18 r2156：** 下文「厂商初始化阻塞」已被 vendor27 桥的 type0 路径绕过——`type0-installed` 在 r2136/r2156 真机成立、STATUS 701 不再出现。但 bluetoothd 多次重启、file_errno=13，扫描/配对/A2DP/HFP 仍未验收。下文为历史根因记录。

## iOS 27（24A446）：MT6653 启动适配与原生 H4 通道

**当前实机阻塞：原厂栈的厂商初始化，不是固件未启动。** 12 月 16 日 14:27 的磁盘
归档中，按原厂 `bluetoothd` 路径及 UUID 筛选，同一开机 26 个进程有 boot 回复；
其中 25 个进程各记录一次 `BCM_4399 supports the following VSCs`、8 条厂商指令
`STATUS 701` 以及 `BD_VSC_OLYMPIC_SET_DIAG_DEBUG_EVENT_BEHAVIOR` 超时，
随后明确因该操作重启（`reason=3602`）。另一次 15:17:33 USB 记录独立确认
完整 MT6653 会话、5 次通道就绪与首包发布；不要跨轮拼接。USB 的 `event=0f`
只是 Command Status 事件，单凭事件码不能认定控制器的具体错误或推断主机已收包。
尚未证实原厂支持的 MT6653 厂商接口；不能把 0x6653 芯片编号当作 HCI 厂商号、
改写控制器身份或模拟厂商成功回包。扫描、配对与蓝牙音频仍未验收。

**旧版真机基线。** 2026-12-15 同轮 USB 与磁盘记录：`plj110-20261215-225140`
（USB 后缀 `bf0431a0`）和 `plj110-20261215-231034`（`77272da0`）。
18 条厂商命令与固件会话分别在 2.222 s、2.241 s 完成，driver-own 已确认。
两轮原厂 bluetoothd 都选 H4；BlueTool 在 `xpcRunBuiltinScript` 找不到 AppleOLYHAL，
进入 `NO_FW_FOUND`；bluetoothd 报 boot 脚本超时，分别 4 次、2 次。未见脚本完成或
原生 HCI 收发。这里的“找不到固件”是 Apple 厂商脚本选择失败，**不是**板端固件下载失败。
不据此推断扫描是否被用户触发；无配对或音频成功证据。

**本地原件和边界。** [build_ios27.py](build_ios27.py) 固定 System 卷五件未改原件；
两个系统进程的 UUID 和两轮磁盘日志一致，bluetoothd 的摘要还与本地
UniXNU `reports/ipados27-bluetooth-native.md` 同版。下列地址只作离线 ABI 证据，不作补丁地址。

- `bluetoothd` 8E49197B-E6BC-3F3B-A8D3-DF4BEDD37F01：0x1004d2600–26f8 构造
  `RunBuiltinScript`、字符串 `script` 和可选 `btaddress`。0x1004d2a00–2af8 取
  int64 `result`（10、13 另有语义）、字符串 `firmware`、int64 `manufacturer`。
- `BlueTool` 4D871095-178B-3F28-BF38-04DE8CA22BE6：0x100045b1c–5d90 取
  `kMsgId/kMsgArgs`，0x100045df0–5e0c 校验脚本类型，0x100046080–6140 构造返回。
  原厂 job 是 `mobile`、`/usr/sbin/BlueTool -R`、`com.apple.BlueTool`。
- 原厂启动核查 `/dev/cu.bluetooth`（0x1001f3dac）不是打开数据通道的证据。
  H4 默认打开代码 0x10026fc88–ff78 查询 `com.apple.uart.sk.bluetooth`，走
  CTLIOCGINFO、connect、TIOCGETA、通道规格（1024 B，TX/RX 各 63）和 nexus UUID，
  再创建 Skywalk channel；0x100270188–1a0 使用 TIOCSETA。不能只开旧版字符设备。
- `BTAudioHALPlugin` 20BFCF48-2B06-35D2-9730-807713E60C0E 的
  `com.apple.BTAudioHALPlugin.xpc` 归 bluetoothd；`bluetoothaudiod`
  3FF4358B-A3F5-3DD7-BE72-1A175DBBE98C 是另一个原厂 job。不能用字符设备、
  SCO 帧或内置扬声器 HAL 冒充已建立 A2DP/HFP 路由。

**板端契约。**

1. D93 开启蓝牙时，ADT 地址来自与 MT6653 FC1A 相同的板端输入，网络序与命令线序相反；
   与内核生成头不一致、缺失或无效则不生成。私有地址、校准、固件、日志和原件不入 Git。
2. 仅 iOS 27 目标编译 [UART.SK 前端](../kernel/src/bsd/dev/plj110_bt_uart_sk.inc)。
   需显式 `plj110_bt_sk=1`（当前 27 候选已启用）。真实固件、厂商命令和 driver-own 成功后才
   注册；只读 `kern.plj110_bt_uart_sk=1` 仅表示控制端已注册。校验 mobile、平台身份和
   bluetoothd 标识，内核管道按 PID 绑定。和旧 tty 互斥，使用同一组串口队列和会话代号；
   只在实际排空后确认发送。RX 挂包成功再消费，旧环回调不得清空新会话。
   通道分配和槽位接口参考 UniXNU/QcaBluetooth 986d631 `src/qbt_transport.c`
   （[APSL 2.0](APSL-2.0.txt)），不使用其高通供电、固件、速率或任意字节出队逻辑。
3. [24A446 请求处理对象](PLJ110BlueTool27.c) 独立于 iOS 16 的启动器、地址绑定和部署工具。
   复用 [板级状态读取](PLJ110Bootstrap16.c)，只处理 boot/init/deepsleep；等待板端初始化，睡眠后显式
   恢复并校验实际状态。tty-only 旧内核、权限错误、未注册、忙、超时均失败。返回 `result=0/1`，
   原始错误单列 `plj110_errno`；未知厂商/版本为 -1 和空串，不冒充高通或 Apple。
   该对象本身没有 Mach listener，仓库另有候选守护进程；实验启动记录不等于平台认可的
   板端注册。不要把库对象暴露给未鉴权客户端。不在用户态写控制器地址、重下固件、
   代管配对密钥或虚构 HCI 回包。
4. 运行时 `FE01` 动态分段下载由同一板端 worker 处理，下载失败时保留原错误并退出到
   既有清理流程，在此之前不再领取下一条 HCI 发送。该故障分支仅主机注入验证，
   与上述原厂栈的厂商命令超时是两个独立问题。

**仅主机验证。** 输入目录使用私有副本（下例位于本工作树 gitignored 的 `plj110/out`）。
原件来自 24A446 System 卷的 `/usr/sbin/{BlueTool,bluetoothd,bluetoothaudiod}`、
`/System/Library/xpc/launchd.plist` 和
`/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/BTAudioHALPlugin`，
保留各自 basename。工具不改写、安装或执行原件。

```sh
python3.13 -I -B plj110/tools/bluetooth_vendor.py --required
python3.13 -I -B plj110/bluetooth/test_d93_address.py
python3.13 -I -B plj110/bluetooth/build_ios27.py --stock plj110/out/bt-24A446 --host-test --build
python3.13 -I -B plj110/bluetooth/test_native_serial.py
python3.13 -I -B plj110/audio/test_bluetooth_boundary.py
python3.13 -I -B plj110/bluetooth/test_ios27_evidence.py
```

28 例 macOS libxpc 回复和四组非法根对象检查（板端替身）、4 项 ADT（含当前板输入）、9 组
ASan/UBSan（内存通道，不是真实 Skywalk）、2 项音频隔离及 9 项证据/审查包/公开路由检查。
`--build` 只产出三个 arm64e Mach-O 对象与 `review.json`，`--check-bundle <目录>` 可复核类型、
摘要、禁止入口/注册符号，不含固件、作业、权限变更或安装。PLJ110 补丁表离线应用，
两个修改过的内核源按已记录的 arm64e iOS 27 参数编成对象。这不等于已链接可启动的镜像。

**原厂脚本路径已核实，不是可用的板端注册入口。** 原始 System APFS 中直接重算
BlueTool / bluetoothd 的 SHA-256，与上面固定原件逐字一致；原始 System、OS 两张 APFS
镜像内未列出 `etc/bluetool` 或 `private/etc/bluetool` 的脚本。不把未列出的文件当作
已获授权或所有 24A446 产品都没有脚本。

- 原厂 BlueTool 的型号/平台脚本查找（0x100014524、0x1000145d8）早于内置固件查找；
  **能读脚本不意味着能可靠报告初始化结果**。两条路径在 0x100014e08、0x100014f18
  调用逐行解释器后直接回读下一行，不检查命令返回；关闭文件后在 0x100014fe4 固定返回 0，
  XPC handler 0x100046080–0x100046094 再把该结果编码为 `result`。即使脚本中的
  串口打开、HCI 命令或供电失败，也没法经这个入口把失败交回 bluetoothd。
- 24A446 BlueTool 的 `sysctlbyname` 调用只读 `kern.bootargs`，没有 PLJ110 板端状态查询/转换
  指令。其旧 H4 电源路径以打开并持有电源文件、关闭文件描述符来切换（0x100043b44–b60、
  0x100043d48–d70）；命令正常退出给 0，不等价于验证 MT6653 固件/上电、SSPM 所有权、
  已排空并且没有活跃 H4 会话。不能用空脚本、修改默认返回值、猜测指令或虚构电源文件
  来越过这些条件。单独注册 UART.SK 也不提供原厂启动脚本结果。
- Core Bluetooth / [AccessorySetupKit](https://developer.apple.com/documentation/accessorysetupkit)
  管的是已由系统栈发现的外设；[DriverKit 的 iPadOS 支持](https://developer.apple.com/documentation/driverkit/creating-drivers-for-ipados)
  是 M 系列 iPad 的外接设备驱动。这些普通开发入口不是 24A446 D93 的原生 H4 控制器注册。
  16 的固定地址实现和 UniXNU 的 Qualcomm 参考实现也不是 24A446 原厂支持的 MT6653
  配置。未知厂商返回后的原厂通用控制器分类、能力协商和媒体路径未获验证。

**对应交付缺口。** 需要平台维护方提供 24A446/D93 上**合法接入原厂启动链的
MT6653 板端提供者或确切受支持的板级接口契约**，涵盖：

1. 执行方身份和已有授权，以及平台允许的构建、签名、注册和回退流程。普通开发签名、
   自行添加保留作业名或改保护不能替代平台授权，不需要提供私钥。
2. 原厂愿意采用的 controller/vendor 分类及 H4 启动顺序；接口要验证实际固件已启动、
   UART.SK 已注册、收发独占、休眠/恢复完成，并把真实失败传回 bootstrap 调用方。
3. 维护方认可的板端固件/校准版本、地址字节序和受支持功能；现在已知的是 PLJ110 在自己
   的 worker 中完成该板端会话，**不是** Apple 已提供 MT6653 的原厂脚本或签名驱动。

以上材料缺失时不生成注册包、不改 job/系统卷/签名策略、不启用历史 0050。
拿到受支持入口后再准备配套内核并按下面顺序实测；任何涉及 root 的写入仍需单独授权。

**验收证据（只读）。** 受控候选可显式加 `plj110_bt_evidence=512` 记录所选
[标准 HCI 事件语义](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/host-controller-interface-functional-specification.html)，
默认关闭，满 512 条有界停止。不记录地址、标识、密钥、句柄或媒体。
TX 记录在真实排空后，RX 仅表示帧进入该会话 FIFO；另需看到 Skywalk 发布（不是 daemon 已消费）。
同一轮已有日志可用 `check_ios27_evidence.py --usb <USB日志> --unified <同轮JSONL>` 只读汇总，
只用最后一次通道内同代的发送、匹配完成及非空发布作为验收前置条件。原厂上述超时或
明确重启标记为 `stock_vendor_initialization`，动态分段错误标记为
`dynamic_firmware_reload`；不会凭 HCI 发出成功扫描、同一设备重连、保存配对或有声结论。
[PLJ110BTAppEvidence](PLJ110BTAppEvidence.m) 可选链接至正常签名的测试 app，通过 [AVAudioSession.currentRoute](https://developer.apple.com/documentation/avfaudio/avaudiosession/currentroute)
读取本会话的端口类型，不启动会话、不播放、不录音；确认 A2DP 或双向 HFP 后仍要人工听/说验证。
若测试 BLE GATT，使用授权 app 的 [CoreBluetooth 回调](https://developer.apple.com/documentation/corebluetooth/cbcentralmanagerdelegate)，
连接并读一个需加密的特征；GATT 已连接不等于持久绑定，也不替代经典蓝牙的系统设置验收。

1. 同轮确认完整固件会话、UART.SK 注册、适配器脚本 errno=0、原厂收到脚本完成。
   开通通道，看到真实 TX 排空、RX 发布和匹配命令回包；核实命令/LE 能力，不能只看进程。
2. 仅对明确授权的测试外设，在系统设置验证 Classic Inquiry、BLE 广播报告和实际设备出现；
   再执行用户确认配对、ACL/LE 连接、断开、重连与开关循环。不得用扫启用命令当发现结果。
3. 经系统蓝牙 HAL 选中耳机，验证 A2DP 双声道播放、暂停恢复、断连回退；支持通话时再验
   HFP/SCO 双向音频、麦克风、路由恢复。留存脱敏结果，不存外设地址、密钥或媒体内容。

下文的 20H392 用户态实现只作历史参考。

### 板级串口与 HCI（主机验证）

在 Mac 运行 `python3 -I -B plj110/bluetooth/test_native_serial.py`。它用内存中的
中断环、时钟和复制回调执行实际 H4 解析器、队列及串口回调（ASan/UBSan），
不连接设备。接收帧按首字节的中断流位置划定有效范围：重新打开和输入
清空时不重置线上解析器，也不重放此前积压的事件。排空共用一次 2 秒
期限；SETAW/F 仅在发送完成后才更新参数，SETAF 同时清空输入。

板级 LE 前置三步只有逐条收到匹配的 Command Complete、状态为零才能继续；
只有 Command Status、拒绝、格式错或超时，都结束当前发送并向等待者返回错误。
命令额度为零时先等待真实的 opcode 0 额度更新，最多 1 秒，不丢弃无关事件。
参照 [Bluetooth Core Vol 4 Part E](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-60/out/en/host-controller-interface/host-controller-interface-functional-specification.html)
§4.1.1、§7.3.1、§7.3.79 和 §7.8.1。原生调用者自行发出的配置仍由它处理。

新版日志按 `generation` 关联同次打开的 `native tty open ... errno=0`、
`native tty first TX drained` 和 `native tty first RX read`，分别代表打开、
首帧完成物理发送、调用者首次读到数据。三者不能代替匹配的命令响应或配对证据。
`PLJ110 HCI` 只记录方向、长度和命令码/事件码/包类型，不输出参数或媒体。
延迟探针检查原会话是否仍有效，超时不再盲重发可能已执行的原生命令。

## iOS 16 历史适配

目标是未修改的 iOS **16.7.16 / 20H392** `bluetoothd`，不是 AppleBT kernel user-client 的仿制品。
本目录的 H4/vendor 适配仅修改经过 UUID 与指令校验的进程内映射，不改 Apple 原件文件。

## iOS 16 历史状态与证据（2026-11-26）

- **完整设备配置**：iOS 16 的 `plj110/build/boot-device.json` 已含 `plj110_bt=1 plj110_bt_init=1 plj110_bt_fc=1`
  （iOS 27 的 `plj110/build/boot-ios27.json` 同样含 `plj110_bt=1`）。
  `plj110_bt_fc=1` 使用 MTK SW 流控；`plj110_bt_init=0` 保留 metadata service 和
  `/dev/cu.bluetooth`，不启动完整硬件会话。
- **历史设备观察**：`~/425.txt` 对应 `plj110-bt-vendor-events-20261125`（提交 `414cbe3f`）。
  FE01 被识别为 connac3 动态固件 section 请求并完成 section 2 重载；完整 capabilities 已返回；
  `0xE0..0xFF` 厂商事件在 Apple H4 parser 前消费后，先前的 reason-607 崩溃消失，bluetoothd
  存活超过 139 s。这不是当前主线或当前设备状态的重新验收。
- **仍未验收**：Settings 灰色、`BluetoothManager.available`、实际扫描/配对/连接/BLE、
  A2DP/HFP/SCO 双向声音、睡眠与活动连接 suspend/resume。H4 只提供 HCI，不是 PCM codec。
- **Settings 观察**：`~/444.txt` 已有 120 条扩展广播报告，但 Preferences 收到
  `xpcConnectionIsInvalid` 后进入 CoreBluetooth `state=2`（unsupported）。未观察到
  `BluetoothManager` 的 session/setup 路径；不能直接改 state 或伪造 native 返回。
- 根 payload 的 `candidate_ready`、`stageable`、`root_installed` 与
  `runtime_verified/audio_verified` 是不同状态；当前没有搜索或音频成功证据。

## 启动入口

- `plj110_bt=1`：注册 metadata service 与 `/dev/cu.bluetooth`；不启动硬件下载。
- 旧 `plj110_bt_probe` / `plj110_bt_raw` ROM 探针与用户侧 H4 注入路径已移除；selectors 2/3 返回 unsupported。
- `plj110_bt_init=1`：完整 session 的 worker 入口。它不是绕过 ownership/SSPM handoff 的开关，
  失败仍保留确切 errno；完整初始化镜像必须同时提供 `plj110_bt_fc`。
- `plj110_bt_fc`：Android `UART_FC` enum，0=NONE、1=MTK SW、2=Linux、3=HW。
  缺失 `ENOENT`、范围外 `EINVAL`、尚未实现的 Linux/HW 模式 `ENOTSUP`，全部在供电前返回。
  enum 1 配置 AP 的 MTK SW backend（WMT byte `0x80`），不能选 0 绕过。
- `kern.plj110_bt_boot` 默认 `ENXIO`，仅完整 session 到 DONE 且 driver_owned 才可为 0。
  明确睡眠后为 `EHOSTDOWN`，转换中为 `EBUSY`，不能把保留固件当作 awake。
  `kern.plj110_bt_stage` 是最后返回的 session stage，**不是 ready 指标**。
- `kern.plj110_bt_power` 是同步的明确 ownership 请求：0=awake/resume、1=asleep、2=初始化/转换/不可用。
  只有 root/mobile 可写，sole UART worker 执行；重复目标幂等、并发转换拒绝，不重启或重下载。
  sleep 只允许关闭且 RX/TX 空、无 wire claim 的 transport，活动 daemon 返回 `EBUSY`。

## Settings 能力缓存

20H392 的 `CBXpcConnection initWithDelegate:queue:options:sessionType:` 和
`BluetoothManager _attach` 都先查询 MobileGestalt 的 `bluetooth`。前者的否定分支可在未创建
Mach 连接时直接通知 `xpcConnectionIsInvalid`，后者则在 session attach 之前返回。所以
444 的 invalid 回调不等同于 launchd 拒绝。444 也记录了旧 epoch 保留 MobileGestalt 缓存，
但未测出本次的 `bluetooth` 答案；陈旧缓存仍是需要实机验证的解释。

- PID 1 默认 `plj110_mgwipe=2`。只在上次缓存清理标记的 UI、Bluetooth、ALS、native camera
  配置及模式匹配时保留缓存；配置变化时先废弃标记，再删除两个可重建的缓存 plist。
  两次删除成功或文件本来不存在后才记录新标记。标记不代表 iOS 已重建缓存。
- `plj110_mgwipe=0` 不触碰缓存和标记；`plj110_mgwipe=1` 单次强制清理、不写新标记；模式 3 仍需
  `plj110_camera=2`。用模式 0 或旧内核绕过该机制后，如需重新核对缓存，应使用模式 1。
- 这条路径不修改蓝牙偏好、Apple 框架、Mach 服务或 HCI 状态。验证镜像可用
  `plj110_bt_root=0 plj110_bt_settings_diag=1`；仅在已安装诊断 dylib 与嵌入的身份相符时注入，不升级文件。

2026-11-27 离线静态复核（原件逐指令核对）：state=2 的门控来源已经分清，不是 XPC 拒绝、
也不是 session attach 失败。`CBXpcConnection initWithDelegate:queue:options:sessionType:`
（CoreBluetooth，0x1a5e33480）在 +0xa4 先以 `MGGetBoolAnswer` 查询键 `bluetooth`
（CFString 0x1d80619c0，字节即 "bluetooth"）；返回 0 时只在本地排一个异步的
`xpcConnectionIsInvalid` 通知（+0x12c 分支），**根本不创建 Mach 连接**，更不发任何消息。
`BluetoothManager _attach`（0x1d4d0ccf0）同样先查同一键（CFString 0x1dac5d058），为 0 时
在调用 `BTSessionAttachWithQueue` 之前直接返回。因此 444 的签名（诊断 hook 已就位、
五个 setup 与 attach 零记录、却观察到 invalid 回调）只与 MG 否定分支吻合；launchd/bluetoothd
从未收到连接尝试。树内没有任何针对 `bluetooth` 的 MobileGestalt 应答实现（只有身份生成
工具与本节缓存清理），答案来自 libMobileGestalt 的缓存/计算；444 的缓存为旧 epoch 保留值，
但其 `bluetooth` 实际值从未被读出过——“陈旧缓存为假”是与 445 mgwipe 候选下用户观察到
可搜索相互印证的首要解释，不是已读出的事实。诊断已补齐判别手段（见下）：下一轮上机
可直接读到 Preferences 进程内该键的答案，配合 `PLJ110 MGWIPE` epoch 行判别缓存新鲜度。

诊断取证已前移（2026-11-27，`PLJ110SettingsBTDiag.c`）：ObjC 侧安装改为在 add-image 回调内
同步执行——该回调对已加载镜像在 `_dyld_register_func_for_add_image` 注册时即触发，
位于构造函数内、Preferences 自身初始化之前；444 的主队列延迟正是漏采原因。三个 ObjC
安装点各有防重复标志。新增两个只观察、不改结果与状态的记录点：`-[BluetoothManager
_attach]` 的进入与返回值（校验类、selector、BOOL 返回类型与所属镜像后才替换），以及
第八个 native hook `MGGetBoolAnswer`（libMobileGestalt 0x19c55699c，逐指令校验），
只记录键为 `bluetooth` 时的答案，其余键静默转发。下一轮判别规则：若 `_attach` 进入、
attach hook 未触发且 MG 行为 0，即坐实门控在 MG；若 MG 为 1 而 attach 仍失败，
再看 attach/setup 的逐项 result。

## 内核实现

- `plj110_conn_power.c`：Wi-Fi 与 BT 共用的 connv3 lease / power-done / release；30ms → PMIC_EN →20ms →
  faultb 与 shared combo pre-on；第二 radio 不重启 PMIC、不重放 shared pin setup，最后 lease 才关电。
  未登记但已经为高的 PMIC 返回 `EBUSY`，不猜它属于 Wi-Fi。MT6993 vsel 为真实 no-op，antenna/32K callback 缺失。
  Wi-Fi 的真实 radio loop 保留 lease；返回的失败/诊断路径只释放 Wi-Fi，不再直接关闭 BT 的 PMIC。
- `plj110_bt_hardware.c`：PCLK/HCLK 检查先于 hub MMIO；SRAM default 位于 **0x00113c00+0x1e4**，写0x10001；
  multi-host RX/TX request → 最多50ms真实ready → PLL/SPM resources → idle-host 检查 → AP-only FIFO隔离/bypass/pins。
  忙 MD/ADSP、残留 XOFF、未停止的 AP IRQ/DMA 均拒绝，不强行复位运行中的 radio。
  AP UART 的115200分数计算、24M sample7/point3/fracdb,1来自8250；CMM不复制这些参数。
  MTK SW配置AP的EFR=0x1a、XON1/2=0x11、XOFF1/2/INB_WORD=0x13、ESCAPE_DAT=0xdb、ESCAPE_EN=1；
  START/STOP字符已从当前Android tty只读取得，launcher原件亦确认enum1设置c_iflag的MTK专用位。
  8250参考原件的SW分支与源码一致；escape与XON/XOFF由UART硬件处理，不二次软件转义H4或下载原始流。
  只启用PIO的RDI/RLSI，屏蔽无handler的XOFF/RTS/CTS IRQ；baud/bank/IER修改与真实RX IRQ共用锁。
  失败回滚还恢复XON/XOFF/INB_WORD bank，不只恢复DLL/DLH/EFR。**实现已编译不代表24M PIO已上机验证。**
- **SSPM/CMM 移交**：Android generic CMM 24M config 是 TODO，不能据此给 CMM 写 AP 参数。
  当前离线材料包含活跃 slot 的 2 MiB SSPM 原件、ID 0/1/99 与 BL2 loader 结构，以及 Android
  启动日志中的 hub 208 MHz/mux 2 与 dev0/CMM 配置。post_download 只在当前 request-ready、
  resources、208 MHz mux、CRC 与两端配置全部匹配后恢复 multi-host；非生产 SW 流控、inband
  或任何配置不符仍 `ENOTSUP`。log 425 的 capabilities/FE01 证据不替代 CMM 移交、sleep/resume
  或活动连接 suspend 的独立验收。
- `plj110_bluetooth.c`：将 session/下载器接入 worker；XO必须读取已有7个boot args且record长度25，不使用默认校准。
  UART3真实SPI0x148+32的IRQ收包、32KiB原始ring、worker WMT完整帧与opcode选择、保留无关包、实际partial TX。
  不宣称这是Linux APDMA，也不启用没有resume callback的wake-enhance。失败先关自己的IRQ、复位BT、按lease清理。
  UART IRQ hook同步存于overlay与 `plj110/xnu/ios16/0006-bt-uart-irq.patch`；没有修改共用XNU源树。
- `bluetooth_board.py`：171 B production `sku/hw-0` BT connfem命令，3 B原顺序pinmap，七个必需flags；
  私有 `plj110_bt_board.inc` 不入git。`plj110_bt_session.c`严格执行 ROM→24M→XO→下载/connfem→真实FW flags→routing→ownership→WMT function-on→有效controller配置。
  function-on只接受完整opcode6 ACK；仅明确busy=2才50ms退避，超时/解析/TX失败不重发，busy耗尽不假报成功。
  UART额外calibration callback在Android中实际为no-op，不能将ownership替代function-on。
  **已取得当前加载的HAL/vendor库及有效校准对象的NVRAM成员**，确定MT6993选择MT6653的24项preload表；
  原件优先读取 `/vendor/odm/etc/bt/BT_FW.cfg`，才fallback到 `/vendor/firmware/BT_FW.cfg`。
  ADB恢复后已补得优先配置、实际properties及完整6448 B btinit。优先配置末行**实际启用FC37的A2DP dynamic min power**，
  不是注释或空配置。countrycode/country-NV/SSPdebug/PIP四项实测为空，RAT为N/Lf/Lt/W/G。
  原件构造器离线分析已遍历24项，17条构造命令、2个property skip、5个内部无命令路径；这不是实机回包或生产输入。
  `bluetooth_vendor.py`现按原ELF指令正式移植构造器，当前输入生成17条命令+优先cfg末行FC37，接入session。
  构建只读固定 `.local/plj110/bluetooth/android-mt6653/` 的原ELF、完整btinit、properties与优先cfg，
  不依赖Unicorn/Capstone/离线emulation JSON。ELF版本、24项表顺序、平台/chip/type、配置字段与已解析TX limits均严格校验。
  BDADDR反序、radio的signed-byte长/短分支、功率表96+6+96+6交错、sleep literal尾部覆盖均按原load/store实现。
  尚未移植的可选表/属性分支在构建时报错，不会静默跳过；缺输入的passive stub在runtime供电前ENOENT。
  session供电前校验**全部**packet，再在function-on后顺序等待每条真实Command Complete/status0，记录失败step/opcode/status，
  无模糊TX重试，最后确切FC37 append不可缺失。controller_config不再是固定ENOENT；log 425已观察完整capabilities，
  但搜索、配对、连接、睡眠与音频仍须各自验收。
  不将注释中的VENDOR_CMD或源码示例 `bt.cfg` 当作生产配置。
  `uart_launcher` 的 `HCIUARTSETBAUD` 保存用户所选配置；node==1的LOADPATCH是no-op，下载在pre_open。
  `bt.cfg` loader只编入node==0路径，不能把node==1的生产HAL/vendor流程错误归成“等待bt.cfg”。
- 普通HCI vendor命令现在有独立16-bit opcode的Command Complete/Status匹配路径，与WMT E4的一字节opcode分开，
  只由完整初始化worker独占；不开放btctl注入。`plj110_bt_session_vendor_command`严格检查完整H4长度/opcode和实际status；
  Command Status不能冒充完成，失败/partial TX/timeout不重发，不复制Android原common回调忽略Status错误的缺陷。
- `plj110_bt_download.c`：完整52 B section spec、首个匹配type `{0,2,3,0x80,0x90,0x10000}`、type3后connfem、最后bin index3；
  raw firmware1988 B单元或WMT ACL phase1/2/3，所有写入与drain有界，无模糊TX失败后重发。
- `plj110_bt_serial.c`：mobile501/0600、独占open、阻塞read/write/select、64-bit termios、16KiB RX/TX FIFO与generation。
  native HCI流只在完整初始化之后接入，不与bootstrap IOUserClient共用命令队列。
  native TX现在claim完整H4帧（command/ACL/SCO/ISO），不发送只有header的半帧；保留队列计数直到真实UART drain完成，
  finish在同一锁内发布错误和唤醒，避免TIOCDRAIN把失败误报成功。TX在wire上时close拒绝立即reopen；
  同方向拷贝按调用串行，读写可并行；uiomove 仅提交实际复制的字节，避免交错或丢掉未读帧头。
  RX整帧原子入FIFO，暂时满则worker保留整帧；真实IRQ overflow仍明确失败，不切断H4尾部。
  worker独立8192 B上限覆盖实测4096 B ACL payload+5 B H4头（旧bootstrap4096上限不够），不修改metadata ABI/控制器MTU；
  incoming/TX缓冲放静态sole-worker存储，不在kernel stack分配8KiB frame。保留pending帧依序交给native通道。
  无新字节的半帧也会超时；仅帧边界按Android node==1 raw_filter处理0xff/0x00，不在payload中过滤、不套node==0的0xf0规则。
  私有 `_IO('X',1)` 只取消阻塞 READ，供原生 close 在 BSD fileproc_drain 之前唤醒 reader；
  不取消 TX、不发送 HCI、不改硬件，reopen 清除 cancel。select 同样报告取消，drain 在队列为空时仍检查真实 worker 错误。
- 明确 sleep/resume 已接入 sole worker 和 serial admission。sleep 的完整 WMT ACK 拒绝为 `EBUSY`，保留 driver-own；
  成功后实际 drain、mask 自有 UART IER/GIC，再按 Android 释放 host-awake/TX/RX requests，不释放固件供电 lease。
  resume 先 TX request/SSPM resources/host-awake，保留 SPI route、pending 与 FIFO，再仅在 DEV0_BT_AWAKE=0 时发送一次 raw FF，
  有界轮询 CMM/DEV0 awake，核对 own-clear ACK 后恢复 RX request；任何不确定阶段均不发布 READY。
  MT6653 raw FF 与 own-clear 的 ACK 完全相同：在提交 own-clear **之前**独立消费 FF 完整 ACK，
  缺 ACK/重复/畸形均失败，不用固定延迟或 BT_AWAKE 代替回复归属。不启用自动 idle sleep、wake-enhance 或活动连接系统 suspend。

## iOS桥

- `PLJ110H4Transport.c`锁定20H392 arm64 UUID `AA9424E8-0648-34E2-B3CF-E6C793B9D471`。
  原件SHA256 `8b7c0a0bea51544db82269d7f2775ab7996b8740927283428c4753e032df3a8f`。
  原POSIX open实际是UART.SK/Skywalk；仅替换open为cu.bluetooth，复用原RxLoop/TX/close。
  H4 buffer先初始化再创建RX线程，完整board结果为0前拒绝open。
  close slot 在原件已确认的 RX stop 标志后调用 READ-only cancel ioctl，再执行未修改的原生 close，
  避免 socket→character vnode 转换后 `fo_no_drain` 导致 blocked read/close 死锁；四组 stop/exit 指令先校验。
- `PLJ110Vendor16.c`仅在显式 `PLJ110_BT_VENDOR=MT6653`、正确UUID/指令与完整board结果为0时安装type0路由；
  null vendor ops返回原生NOT_IMPLEMENTED，不伪造BCM私有能力或成功；保留generic callback及supported-commands真实status。
  LE features回调的日志分支也保留入口status（x20保存，不把日志返回值当作成功），原生8 B mask存储不改。
- `PLJ110Vendor27.c`（24A446 type-0 兼容桥，默认开，`plj110_bt_vendor=0` 或 env
  `PLJ110_BT_VENDOR=0` 关）：bluetoothd 二进制证据——chip 枚举 0=THIRD_PARTY_DONGLE，
  type-0 下 VSC 支持位图全空、原厂栈不发厂商 VSC、不伪造成功。桥 dylib 构造器
  校验进程路径+UUID+9 处 guard 后 COW 改 4 个字（两构造器 `mov x20,xzr`、两
  setter `str wzr`），任一不符不改。`build_vendor27.py` 构建 arm64e dylib 并把
  字节+SHA256 生成进 `plj110/kernel/generated/plj110_bt_vendor27.inc`；PID1 按 camera
  bridge 模式安装到 `/private/var/plj110/bluetooth/24A446/lib/PLJ110Vendor27.dylib`，
  kern_exec 按 AppSync 模式 hash 校验后注入 `/usr/sbin/bluetoothd`。
  `test_vendor27.py` 对 pinned 原件核 4 edit/9 guard/vtable 槽位（原件不在
  `plj110/out/bt-24A446/` 时 skip）。`PLJ110BluetoothTransport` 默认名改为 `bluetooth`
  （`plj110_bt_discovery=0` 恢复 bootstrap 名）并发布 ADT
  `/arm-io/bluetooth` 的真实 `local-mac-address`。真机验收：bluetoothd 日志
  `PLJ110 vendor27: native type0 routing installed`、无 Broadcom VSC STATUS 701
  重启循环、扫描/配对。
- `PLJ110Capabilities16.c`绑定真实supported commands/local/LE features，发布扩展扫描/广播、periodic、PAST、coded/2M PHY及广播数量。
  广播数量通过真实203b查询（软件容量上限5），回包前不发布部分能力；原provider once初始化后才同步缓存和标准HCI selector。
  日志分开报告controller实际数量和native分配slots，拒绝203b成功回复中超出0..0xf0的数量，避免MIN把畸形回复变成5。
  当前Android原始HCI捕获返回16；这只用于理解适配边界，iOS仍必须自己读取，不能把16硬编码进桥。
  HCI Reset保留真实失败状态，并清理各层能力；旧epoch的未完成203b不能推进新初始化。
  broadcaster启动时刷新构造阶段的legacy选择（本版本实例+0x88），不套iOS27布局。
  标准extended scan门为 `19a7e8→85a646`，取真实ext_scan；独立Apple VSC scan门
  `19a83c→85a645` 必须为0。原provider后续初始化与此一致，否则会进入空vendor ops返回0xe11。
  2041临时serializer的头不会原样发出：native queue按真实cursor提取payload，H4发送端重建正确
  `3+5*PHY_count` plen；无需修改该serializer。标准200d/2043及LE01/0a/0d事件保留原生路径。
- LE-support/LE-buffer/SupportedStates/FilterAcceptListSize/PAListSize初始化回调保留真实错误。
  后两种size是scalar，0不是NULL；SupportedStates才是8 B指针。成功继续原件cache setter，不伪造payload。
- CIS host-feature、subrating host-feature、default-subrating三个完成回调不再无条件返回成功；
  保留原件按真实LE feature/descriptor在**提交前**跳过不支持项的路径，已提交命令的真实失败则清能力并传给init sequencer。
  HostFlowControl完成回调也保留入口status，不让0x2cd日志分支吞错或泄漏logger返回值。
  四个回调原件均无payload/cache setter，桥不虚构参数或缓存；全部text改动先核原指令及容量。
  HostBufferSize 0c33声明的是不含4B ACL header的payload容量。原H4 RX固定包预算2032，
  ACL payload实际2028；现去掉原builder再加4的指令，不把serial_open的4096 TX staging误当RX容量。
  默认原HCI config的host flow为0；现于原HCI Init注册前clone完整12B配置，仅开启BR/LE ACL信用归还，
  SCO保持关闭。0c33声明2028B payload/1 ACL packet；先按iOS实际SupportedCommands逐项检查0c31/33/35，
  只有0c31真实status0且原模块保有该配置时才启用桥侧active标志，不拿配置意图当运行成功。
  信用归还复用原ID5f特殊marshaller和command-credit bypass，保留原blocked/count门禁，入队成功才清count；
  活连接零长ACL补同一归还路径。0c35入队、异步transport及标准0e/0f真实错误均进入原native fatal，
  不重发可能已上线的credit，不伪造Complete、pending或timer。Reset/vendorinit清active；六entry hook及
  config/queue/RX/error原指令contract在任何text修改前核对。协商与信用路径已接通源码，仍须iOS实机验证。
- `PLJ110Bootstrap16`同时核对只读ABI1状态（READY/error0/FW-ready1/chip6653/baud24M）和 `kern.plj110_bt_boot=0`。
  只在service尚未注册或真实INITIALIZING时等待；PASSIVE/FAILED立即保留失败。内核在serial boot结果后才发布READY。
- `PLJ110BluetoothLaunch`保留mobile501身份，等完整board就绪后设置 `BT_HCI_TRANSPORT=H4:POSIX`、
  `PLJ110_BT_VENDOR=MT6653`、`DYLD_INSERT_LIBRARIES=/usr/lib/PLJ110H4Transport.dylib`，exec原件bluetoothd。
  不能由exec成功推断dyld注入/COW安装成功，必须实机验证。
- `PLJ110BlueTool -R`实现原件 `com.apple.BlueTool` XPC契约，`RunBuiltinScript boot/init`明确调用 resume，deepsleep 明确调用 sleep；
  成功前验证实际 power/boot 与 resume 后完整 IO READY。失败result1、原始BSD errno另存plj110_errno；不吞 EPERM、不合成manufacturer/firmware，未知命令拒绝。
  launcher 与无旧 FD/RX 线程的 H4 reopen 同样调用 resume，不用 boot-status 冒充睡眠。
- **未完成**：完整 vendor/session 的当前主线复验、CMM/SSPM 移交与 MTK SW PIO 的独立证据、
  Linux/HW backend、sleep/firmware-own/resume 实机验证、实机 COW 与能力/缓存路由、Settings 可用性、
  扫描/配对/BLE 与 A2DP/HFP/SCO 音频验收。当前不安装或修改 root 上的 launch plist。

## 编译与只读核对

```sh
python3 -I plj110/bluetooth/build.py --kernel-objects --out plj110/out/bluetooth-native/<唯一名>
```

编译/adhoc签名 `btctl`、`PLJ110H4Transport.dylib`、`PLJ110BluetoothLaunch`、`PLJ110BlueTool`；单独编译6个BSD对象、UART IRQ hook及2个IOKit owner对象。
使用常规BT/Wi-Fi私有生成器；不链接完整kernel、不打包boot、不测试、不安装、不操作设备。
输出 `build.json` 保持 `stageable=false`。
完整显式 init 构建拒绝重复 selector，要求 `plj110_bt=1 plj110_bt_init=1 plj110_bt_fc=1` 和全部原始 firmware/connfem/vendor 输入。
并行构建可用 `plj110/xnu/build-xnu.sh macos --isolated plj110/out/<唯一名>/dxb`，不修改共享 `.local/dxb*/xnu`。
`plj110/bluetooth/package.py --runtime <完整userland输出> --out plj110/out/<新名>` 只生成离线 root payload，
保留原始 jobs 与只改 Program 的候选，**不安装，不写设备，不等于原生运行验收**。

正式完整初始化/启动整合候选（不是功能验收或 root 安装）：

```sh
python3 -I plj110/bluetooth/candidate.py --name <全新简单名字> \
  --config plj110/out/bluetooth-native/xnu-lifecycle-20261115/local.json \
  --boot-config plj110/build/boot-device.json \
  --boot-arg plj110_bt_init=1 --boot-arg plj110_bt_fc=1 \
  --launchd-source plj110/out/bluetooth-native/launchd20h392-input \
  --launchd-cache-source plj110/out/bluetooth-native/launchd20h392-input/launchd.plist --jobs 8
```

同一次编排完成全 overlay kernel、用户态/jobs及权威launchd cache、离线 root payload、一次 boot.img；全部 exit0 后才发布
`manifest.json` 的 `built_complete/candidate_ready=true`。`runtime_verified/stageable/root_installed` 仍为 false。
失败保留日志、无完成 manifest、如已生成被拒绝镜像则改名 `.failed`，不能交付为完整候选。
**boot.img 本身不安装 iOS 根盘中的桥或 jobs**；root 修改先确认、核对原件及 live root preflight，用户手动 boot 后才验原生功能。

### 首次启动由内核安装（推荐，替代 Android 侧定点写）

`--boot-arg plj110_bt_root=1 --apple-originals plj110/out/bluetooth-native/apple-originals20h392-stage`
让 candidate 先建用户态/root payload，再由 `root_header.py` 把全部文件（约1.04 MB）嵌入内核
（gitignored `plj110/kernel/generated/plj110_bt_root.inc`），然后编译内核和 boot.img，并额外生成
`boot-rollback/boot.img`（同一内核，`plj110_bt_root=2`）。PID1 在原 launchd 读 cache 之前
（`plj110_bluetooth_root.inc`，与 torch/camera/HAL 安装器同一位置）：

1. 核对 `/usr/sbin/bluetoothd`、`/usr/sbin/BlueTool` 与构建原件一致，嵌入数据 SHA 正确；
2. 先把全部目标分类（已安装 / 待装 / 未知），任何未知内容即整体不写；
3. 四个新文件：temp→fsync→校验→`link` 发布（不覆盖已存在目标）；
4. 两 jobs 与 launchd cache：当前必须是 Apple 原件，先硬链接保留 `<path>.plj110-orig`，
   新文件校验后 `rename` 原子替换；cache 最后替换，中断后 launchd 总拿到完整新或旧 cache；
5. 日志 `PLJ110 BT ROOT:` 是唯一 receipt。已装好的再次启动只校验不写。

升级：`--previous-payload <已装到设备的旧 candidate>/root-payload`（可重复）让内核把内容等于旧自有版本的文件
原子 rename 升级（被替换的 Apple 文件要求 `.plj110-orig` 已核对存在）；其它未知内容仍整体拒绝。

`boot-rollback/boot.img` 反序恢复：cache 先回 `.plj110-orig`，再删四个自有文件；不需要 Android。
回滚镜像显式传 `plj110_bt_init=0 plj110_bt_fc=0`；省略这两个 token 会触发当前板级默认开启。
若安装候选显式指定 Settings 诊断，回滚将其替换为 `plj110_bt_settings_diag=0`。
不读整个根盘、不 macFUSE/COW、不需要 Android 侧 owner 修正（内核以 0:0 创建）。

`stage_targeted.py` 是 iOS 16 HFSX 根上、当时许可下的定点 root 安装器（备用；iOS 27 根是 APFS 容器，不是它的对象）。用户禁止全盘读/备份：不运行旧
`stage.py --apply` 的 whole-root snapshot/clone/fullhash。私有 macFUSE RPC 只读取真实必要块，
原生 HFS 的所有修改先入本机 COW；detach 后定点修七文件 owner、冻结并重验全部读依赖，
再按现有 pinfile OLD-SHA compare-write。只保留必要块缓存和变化块回滚前像。
最终验证真实七路径/bytes/mode/owner、Apple 原件与 clean journal；未知/torn block 拒绝覆盖。
具体命令、预算、资源保留与恢复约束见 [STAGING.md](STAGING.md)。安装许可不提升 audio/runtime 验收状态。

已确认的音频边界：20H392 type0 VSC support 表全0，`"shci"` source2 的 PCM 路由操作会经
`BD_VSC_WRITE_PCM_PARAM` admission 返回 unsupported，不更新原路由状态；上层继续，不证明它阻断初始启动。
Android 已有 FC72 voice-interface 初始化，不是标准 `WriteVoiceSetting`，其常量不证明 HCI/I2S 路由语义。
不能把 type0 unsupported 当作音频成功，也不能直接发 BCM 私有命令或伪造 route state；SCO/WBS 等价桥仍待真实证据。

当前活动 `btmtk_uart_unify.ko` 已证实：所有 SCO（不只 VTS）在 UART 上使用 MTK 头，
`03 AA BB LL payload` ↔ `03 AA (LL+2) (LL+1) BB payload`。
worker 仅在 UART 边界转换；native serial、pending 与背压队列始终标准 H4。
RX 先核两长度关系与整帧再转换；TX 在额外 wire byte 已真实 drain 后才退原 native claim。
payload 上限251按原模块声明 maxlen255/四字节wire头的安全预算设置，**不是实测固件拒收界限**；
真实控制器已报告 SCO244。长度回绕或畸形帧 fail closed，硬件SW转义不再软件二次编码。
这项修复是传输适配，不证明 HCI voice-route、WBS 配置或 HFP/SCO 音频验收成功。

### HCI 与 PCM 是两条独立链

- `PLJ110H4Transport` 只复用 Apple 的 H4 HCI open/RxLoop/TX/close；kernel serial FIFO 也不是 codec。
  UART SCO 长度转换只保证 H4 wire 形状，不产生或消费 PCM。
- 当前 PLJ110 `AudioServerPlugIn` 只有 Speaker/Hawking，没有 PLJ110 编写的 Bluetooth PCM consumer。
  AP↔DSP/AFE ring、`3D00` 或 FC72 都不是 Bluetooth PCM 路由证据。
- 20H392 原生 `bluetoothd` 仍有 XPC audio publication、A2DP start/stop/data、HFP SCO completion、
  HFPAudioDevice 与 HCI send-thread 等候选消费者；静态符号存在不证明它们在 PLJ110 上成功实例化。
- Android traced HFP 使用标准 HCI `0x043D`，input/output data path 位于 payload offset 50/51。
  FC72 是 MTK voice-interface 初始化，不是 per-codec route，也不能替代标准 HFP 状态机。
- A2DP 最小验收链：真实 controller/ACL → Apple A2DP 初始化与编码器 → start/stop/suspend →
  media payload → 对端实际声音；HFP 最小验收链：SCO/voice-setting → `0x043D` 与连接状态 →
  双向 PCM callback → 对端与 PLJ110 实际声音。
- **PCM consumer ABI 尚未建立（2026-11-26）**：现有静态证据已闭合标准 HCI 的
  SCO send/receive 与 Android `0x043D` data-path 链，但没有建立 stock
  `HFPAudioDevice` 的 XPC selector、请求/回复序列化或 audio-device publication
  descriptor；符号存在不能证明 PLJ110 上实例化。host 测试直接编译真实
  `PLJ110AudioPlugIn.c`，确认 `DeviceList` 仅发布 Speaker/Hawking，Bluetooth/
  HFPAudioDevice UID 翻译为 unknown，未知对象的 StartIO/StopIO/DoIOOperation
  全部 fail closed。测试不初始化 IOKit、不模拟 callback 或 route。
- 实现真实 consumer 前仍缺的合同是：稳定的 Bluetooth device UID/transport/
  input/output stream 与 ASBD/timing publication；Start/Stop/zero-timestamp 与
  ReadInput/WriteMix 的 buffer 生命周期；把双向 AP PCM 实际绑定到 SCO TX/RX 的
  codec/ring supplier；以及 stock XPC peer 的真实实例化证据。kernel serial FIFO
  和 UART 长度转换均不能充当该 supplier。
- 下一离线步骤是从既有原件/捕获追上述 XPC selector、序列化和 publication 字段，
  先证明首个消费者合同，再决定是否需要 PLJ110 PCM endpoint；不得伪造 route state、
  PCM callback 或 audio_verified。
- 2026-11-27 静态续查：stock `HFPAudioDevice` 的实现就在未修改的 bluetoothd 本体内
  （日志串 `Creating HFPAudioDevice for device ...`、`HFPAudioDevice readHandler called
  on data of size ...`）；它面向 CoreAudio 的发布通道是 XPC 服务
  `com.apple.BTAudioHALPlugin.xpc`（bluetoothd 内字符串），对端为原厂 HAL 插件。
  另见端点串 `com.apple.bluetooth.AudioPipe`，语义未解码。PLJ110 根 payload 不删除
  原厂 HAL 目录，只并置 `PLJ110Audio.driver`。因此缺的不是发布合同的实现（原厂两侧
  代码都在盘上），而是三项证据：原厂 BTAudio HAL 插件在 PLJ110 配置下是否被 coreaudiod
  加载并连上该服务、HFPAudioDevice 是否在 PLJ110 上实例化、其下的 HFP 会话/ACL/SCO
  数据链是否走通（至今零 ACL 连接验收）。该 XPC 的 selector/字典序列化未在本轮
  逐项钉死，故不写 PLJ110 侧 PCM consumer，fail-closed 边界不变；下一取证点是上机后
  观察该 Mach 服务是否被激活，而不是先写端点代码。

`python3 -I plj110/tools/bluetooth_vendor.py --required` 是纯标准库的原件移植构建入口，生成gitignored
`plj110/kernel/generated/plj110_bt_vendor.inc`。`build.py all`也接此生成器；显式`plj110_bt_init=1`时要求完整原件，
不能从零输入生成“成功的空vendor初始化”。私有生成物包含地址/校准，不入git、不打印参数。

可选 `--launchd-source <仓库内原始20H392 plist目录>` 仅生成启动候选配置：
须同时提供 `--launchd-cache-source <仓库内原始20H392 cache>`。
先校验两个原job的Label/mobile身份/ProgramArguments/MachServices，再仅override `Program` 为
`/usr/libexec/PLJ110BluetoothLaunch` 和 `/usr/libexec/PLJ110BlueTool`，保留原arguments、MachServices、KeepAlive、events及其它字段。
输入原件副本在输出 `launchd-originals/`，派生件在 `launchd-candidates/`；两者不入git、均未安装，
不是自动可stage或已验收包；完整候选只可在明确 root 许可后由上述安装器安装。
这版launchd正常启动会优先使用 `/System/Library/xpc/launchd.plist` 的cached job，独立plist不能覆盖它。
`launch_cache.py` 仅append六个对象（两Program值、两job及两父dict），保留所有其它records、原707339B
object region、22269个IDs/offsets及2B ref width，不全量重排。原cache796447B，派生cache798777B；
内核Siri仅接受两种精确size/trailer并继续核全部32个原string guards。package/stage同时备份、比较并安装
第七文件cache，拒绝旧六文件payload；原cache必须与live root逐字节相等，不删cache或.sig。

未来工具正常交付后仅有只读metadata入口：

```sh
btctl --status
btctl --sections
sysctl kern.plj110_bt_boot kern.plj110_bt_stage
```

log 425 已提供 HCI Reset 后 capabilities 与厂商事件过滤的历史证据；当前主线仍须复验完整初始化，
并单独验收扫描/配对/BLE、A2DP/HFP/SCO。不得把这些历史观察外推为当前设备搜索或音频成功。

## Android在线原件取证与离线解码

设备由用户打开蓝牙并接好ADB后，只读采集到**全新**gitignored目录（默认要求只有一台online设备，不打印序列号）：

```sh
python3 -I plj110/tools/bluetooth_capture_android.py --out plj110/out/bluetooth-native/<新采集名>
# 可追加 --hci /data/misc/bluetooth/logs/<已确认的原始HCI文件路径>
python3 -I plj110/tools/bluetooth_hci_facts.py <原始.cfa>
python3 -I plj110/tools/bluetooth_sspm.py <原始sspm分区.bin> --extract plj110/out/bluetooth-native/<新提取名>
```

采集器解析实际加载的ELF导出符号大小与当前maps，只读取btinit这一已知对象（当前6448 B，含6136 B NVRAM及cfg尾部），
不转储整个进程。失败/连接断开不会覆盖先前原件，exec-out的exit0但内容为cat错误也不冒充有效ELF/firmware。
Toybox ps可能只显示basename，采集器另核对当前 `/proc/PID/exe`；完整对象跨入匿名`.bss`，按PT_LOAD+完整maps约束读取。
远端dd统计可能混入exec-out的stdout，因此在设备端仅抑制dd stderr并严格要求符号size，含统计的先前输入保留为.failed。
它不关闭蓝牙、不发HCI、不写debug寄存器、不启动其它程序、不重启、不写分区。
HCI解码器只发布同reset epoch内、匹配请求且成功的控制器能力/缓冲区回复，不输出地址、名字、连接内容或配对密钥；
SSPM索引/提取仅验证原容器，不把静态分段匹配当成当前LK移交成功。

### 433 的 H4 teardown 空跳转（2026-11-26，离线观察）

`~/433.txt` 的 194.615 s `bluetoothd` SIGSEGV，PC/FAR 为 0；LR
去 slide 后为 `0x1000f3b50`，前一条 BL 至 `0x1000e6aac`。
20H392 静态切片中，该函数读取 `0x100844850` 指向的 transport 表：
表类型非零时直接跳转 `+0x60`，不检查空值。`BT_HCI_TRANSPORT=H4:POSIX`
选择 H4 表 `0x100844228`，该表的 `+0x60` 原始为空。此表与
`PLJ110Vendor16.c::vendor_init` 管理的 vendor 表不同。日志和静态切片
一致支持空回调跳转，但未捕获寄存器证实实际表身份。

对 stock `__text` 的直接 BL 检索有两个调用者：`0x1000f3b4c`
（433 栈）及 `0x1003ca25c`，均未直接消费返回值。尚未穷尽间接
引用及回调的完整语义，因此不能将全局填槽视为安全修复；也未确定
为何发生 teardown，或其是否与更早的灰色开关有关。下一步优先限定
首个调用点、调用时 transport 与生命周期，谨慎设计诊断或局部 guard。
单独 kernel 更新不能更换已安装的 H4 dylib；root 安装须另行授权及
确认确切 predecessor 与 preflight。未声称扫描、配对或设备修复。

2026-11-27 已按“限定首个调用点”实现局部 guard（`PLJ110H4Transport.c`，随 H4 dylib 更新；
未上机）：逐指令复核确认 thunk 0x1000e6aac 只查当前表（全局 0x100844850 所指）的类型字
便尾跳 +0x60；H4 表 0x100844228 类型为 1、+0x18/+0x20 均非空（0x1000685a4/0x1000685c0）、
唯 +0x60 为空。teardown 函数 0x1000f3b44 只有一个直接调用者（0x1000895d0），其后续步
调用 +0x20 thunk 是安全的。guard 只改写该函数内 0x1000f3b4c 的一条 BL，目标为一个
naked 包装：复刻 thunk 的寄存器合同（仅动 x8/plj110、不碰 x30），表为空、类型 0 或 +0x60
为空时直接返回，非空时尾跳未修改的 thunk。thunk 的第二个调用者 0x1003ca25c 与表本身
均不触碰（不填槽）。补丁前校验 teardown/thunk 全部相关指令，BL 距离超界则整桥不装、
不改任何表。主机测试 `test_h4_teardown_guard.py` 钉住合同字、原 BL 编码与范围边界。

单文件 Settings 诊断 header 使用 `PLJ110_BT_ROOT_SETTINGS_ONLY`：安装和回滚前要求唯一诊断目标且其 `.plj110-bt-temp` 路径不存在；已有文件、符号链接或目录均拒绝，不能自动清理。写入以 `O_EXCL` 创建临时文件；通用 root header 不改变。中断后遗留临时文件须另行核实，不能将主机测试当作设备状态或安装验收。

#### Settings 单文件安装预检

`preflight_settings_diag.py --mode install` 默认只检查主机输入。设备进入已授权的 rooted Android 会话后，加上 `--android-serial` 和私有 `--root-manifest` 运行实盘预检。

```sh
python3 -I plj110/bluetooth/preflight_settings_diag.py --mode install \
  --payload "$bt_payload" --apple-originals "$bt_originals" \
  --root-manifest "$plj110_manifest" --android-serial "$plj110_adb_serial"
```

实盘入口先复核 userdata 路径、pinned extent 和 HFSX UUID，再检查干净 journal、目标和临时路径、目录及 Apple 原件。原始读取总预算为 32 MiB，包含元数据检查使用的 64 KiB。实盘通过时 JSON 包含 `device_probed: true` 与 `live_hfsx.status`。安装候选使用 `plj110_bt_root=1 plj110_bt_settings_diag=1`，运行时以 `PLJ110 BT ROOT` 安装结果及打开设置后出现的 `eight native hooks installed` 日志验收。

替换已安装诊断时，`settings_header.py --replacement-dylib` 接受新签名 dylib，`--payload` 指向实际安装过的旧包。生成的 header 只允许一个旧版身份。PID1 在原子替换前重新验证旧文件的长度、SHA-256、模式和属主。

### BTAudio XPC 只读记录钩子（PLJ110BTAudioDiag，2026-11-28）

目的：实录一台真实 HFP 设备 Publish/StartAudio 的信封原值，补齐写消费端前
缺的五项未知（DeviceType 值域、DeviceUid 构造、属性键值类型全集、StartAudio
双向 shmem 布局、AudioPipe 角色）。此前汇报称该钩子已随候选存在系误报：
树内与候选内均无（kBTAudioMsg 零命中），本节即从零实现的版本。

**注入点判定（原件工件证据）**：消费点在 **coreaudiod 内的 driver**，不是
bluetoothd。三条证据：① driver 的 Info.plist 在
`AudioServerPlugIn_MachServices` 下声明 `com.apple.BTAudioHALPlugin.xpc`，
服务由 HAL driver 在 coreaudiod 进程内托管；② driver 二进制含
`BTHAL got kBTAudioMsgProperty...`、`HAL received ...` 日志串，是解析方；
③ driver 的 libxpc 导入只有读侧 {apply, get_int64, get_string, get_value}
（外加 create/set 用于回复），bluetoothd 则导入完整 set_* 族（它是组装方）。
bluetoothd 侧仅保留为第二点（同一 dylib 被注入 bluetoothd 时按其 UUID
AA9424E8 绑定它自己的读侧指针，覆盖回复读取）；未知项的权威值以 driver
收到的为准。

**钩子形态**：`PLJ110BTAudioDiag.dylib`（build.py 与 Settings 诊断同批编译，
install_name `/usr/lib/PLJ110BTAudioDiag.dylib`，build.json 带
`audio_diagnostic_contract`）。构造器仅在进程名为 coreaudiod/bluetoothd
且 env `PLJ110_BT_AUDIO_DIAG=1` 时经 `_dyld_register_func_for_add_image` 等待
钉住 UUID 的镜像（driver 9899D1C1-2F49-3AAB-9223-DFAD564CFE2E），解析其
Mach-O 间接符号表，只重绑定 `__la_symbol_ptr`/`__got` 中四个读侧符号的
槽位（vm_protect 写后恢复只读；不改任何指令、无跳板）。每个替代函数先调
原函数、原样返回其结果，再在字典含 `kBTAudioMsgId` 时整棵转储信封
（深度 3、data 只记长度+16B 首部、shmem 经 xpc_shmem_map 记长度+48B
首部）；不写字典、不改返回值、errno 保留、记录失败一律 fail-open。
上限：每进程 16 条消息、每条 220 行、同一字典 2 秒内只录一次。日志走
`kern.plj110_bt_note` + os_log，前缀 `PLJ110 BTAUDIO:`。类型判定用创建探针对象
取 xpc_get_type，不引用任何 `_xpc_type_*` 符号。主机测试
`test_btaudio_diag.py` 锁上述合同。

**重构 BT 候选接线（2026-11-28 已按此落地：payload 9 文件、coreaudiod 注入器、settings_boot/candidate 参数与回滚均已接线，主机测试锁定）**：

1. payload：`package.py` 的 `BINARIES` 加
   `'PLJ110BTAudioDiag.dylib': '/usr/lib/PLJ110BTAudioDiag.dylib'`，并像
   settings_diagnostic 一样校验 build.json 的
   `audio_diagnostic`/`audio_diagnostic_default`/`audio_diagnostic_contract`；
   root payload 文件数 8→9，同步 `root_header.py` 的文件表、
   `test_settings_diag.py` 的 payload 断言（entries 9、modes
   `['0755']*6 + ['0644']*3`）与 stage 的文件计数口径。
2. 内核注入器：仿 `plj110_bt_settings_exec_env.inc` 新增
   `plj110_bt_audio_exec_env.inc`，目标 exec 路径 `/usr/sbin/coreaudiod`，
   门控 `plj110_arg("plj110_bt_audio_diag",0)!=1` 直接返回；env 已有
   `DYLD_INSERT_LIBRARIES=` 或 `PLJ110_BT_AUDIO_DIAG=` 时按 settings 惯例跳过
   并打日志；`plj110_btr_check` 校验嵌入的 `/usr/lib/PLJ110BTAudioDiag.dylib`
   字节后才追加 `PLJ110_BT_AUDIO_DIAG=1` 与
   `DYLD_INSERT_LIBRARIES=/usr/lib/PLJ110BTAudioDiag.dylib`。在 kern_exec.c 中
   于 `plj110_bluetooth_root.inc` 之后、与 settings 注入器同位置 include 并
   调用。可选第二目标 `/usr/sbin/bluetoothd`（原件经 PLJ110BluetoothLaunch
   exec，注入器按 exec 路径匹配仍然成立），默认不开。
3. 参数：`plj110_bt_audio_diag=1` 共 18 字符 + 1 空格 = **19 字符增量**；
   `settings_boot.py` 的 `SCOPED_KEYS` 加 `plj110_bt_audio_diag` 并纳入
   verify/install/rollback 派生（rollback 置 0）。与 settings diag 同轮
   开启时两开关合计 +38 字符，按其 COMPACT 挤压顺序核算 608 上限。

**实录判读法**（USB 日志 grep `PLJ110 BTAUDIO:`）：

- `recorder armed process=coreaudiod`：注入成功。随后 driver 被加载时
  `hooked BTAudioHALPlugin image=... rebound=4 of 4`：4 个读侧符号全绑；
  rebound<4 记缺哪个；rebound=0 说明 GOT 写被拒，改走文本 prologue
  路线再议。
- 连接前应先见握手类 `msg ... id=13`（method 13 注册），`process=` 应为
  bluetoothd 侧进程串。
- Publish：`msg ... id=2 uid=<值>` 一行定 DeviceUid 构造格式；转储中
  `d1 kBTAudioMsgArgDeviceType = i64 <值>` 定 DeviceType——同一台 HFP
  耳机与一台 A2DP-only 设备各录一次，差分即 HFP 值；
  `dict kBTAudioMsgArgDeviceProperties keys=<N>` 下每行
  `d2 kBTAudioMsgProperty* = <类型> <值>` 汇总即属性键值类型全集。
- StartAudio：`msg ... id=5` 的 Args 中
  `kBTAudioMsgArgDeviceSharedMemoryInput/Output = shmem len=<N> head=<hex>`
  定双向 shmem 大小与首部布局；AudioPipe 角色由 Input/Output 两键与
  `kBTAudioMsgPropertyDirection` 的实测值对照定。
- 阴性判读：有 armed 无 hooked = driver 未被 coreaudiod 加载（HAL 枚举
  问题，与钩子无关）；有 hooked 无 msg = bluetoothd 未向该 MachService
  发消息（查服务注册/握手）；有 msg 无 id=2/5 = 设备未走
  Publish/StartAudio（连接类型不对或 SCO 未起）。
