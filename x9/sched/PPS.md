# PLJ110：USB PD / PPS 受电策略（未绑定硬件）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

**iOS 27 · 2026-12-15：未确认 PPS 合同。** r93 的外接电源状态和电池电流是采样值，不能说明协商结果。主机用模拟寄存器验证了 MT6379 收发、续约、超时与回退；真机还缺共享中断分发、端口仲裁和独立保护策略。验收时需核对同一事务的请求、接受、供电就绪和合同回读。见[离线回归入口](README.md)及[厂商协议的独立路径](VENDOR_CHARGE.md)。

`PLJ110PPSPolicy.h` 是主动的策略客户端，**不是** TCPC 硬件所有者。它调用
`Owner::submit` 提交请求，并根据真实所有者必须回送的事件推进或撤销状态。
当前仓库没有合格的 XNU 端口所有者：没有内核注册、默认开启、启动参数或
设备控制入口。现有 PLJ110TCPC 只读采样不提供事件，也不能替代此接口。
主机测试唯一的实现是内存桩，没有屏蔽验证、改保护阈值或向设备发送报文。

## 所有者契约

1. 必须在同一串行工作循环上共享一份 `PLJ110ChargePortLease`。USB 状态未知时拒绝；
   从接入到固定回退/续约全程持有 PD 票据，与 SUPERVOOC、UFCS 互斥。
   租约只是软件互斥；实际所有者还须在提交时原子复核端口、线缆、适配器、
   电池、热、输入和充电泵等保护条件。无法确认不得绑定。
2. `claim` 明确取得所有权后，每次消息或定时唤醒均由 `admit` 取得当前授权。
   所有时刻使用同一单调毫秒时钟。功率目标和上限都来自授权，单位 mV、mA；
   不从适配器标称功率、SOC 或 PMIC 状态推断。只处理已由所有者解析和校验的
   SPR 固定 PDO / PPS APDO；保留原始 PDO 位置。拒绝越界或错误单位，
   不对电压/电流向上取整。普通事件中授权变化导致现有请求不再匹配时停止。
   只有所有者主动发起的 `retune(key)` 能换档，参数中没有电压电流。必须有晚于
   现有合同回读和原授权的最新策略，原合同此时仍要安全；重新读回后只在同一
   APDO 的有效区间内按新目标发单笔 Request，重新等待 Accept、PS_RDY 及回读。
   旧确认不能用于新目标；不允许在途叠加、变更续约预算或用换档掩盖应停机的故障。
   依据原厂 `oplus_chg_pps.c:oplus_pps_pdo_set` 及 CP 电压、电流反馈路径；
   此处不移植或猜测原厂调节曲线。
3. `receive` 收到实际 AttachSink 和 SourceCaps 后按授权匹配对象并调用
   `submit`。返回 Queued 只表示入队。必须收到同一次请求的 RequestSent、
   Accept、PS_RDY，随后 `readback` 确认相同会话、事务、选项位置、合同类型、
   电压、电流，才返回 Fixed 或 PPS。事件号是所有者去重后的连续序号，不是
   不同方向的 USB PD MessageID。所有者须异步投递；回调重入不再发第二笔。
4. 由所有者按 `nextWakeMS()` 安排 `tick`，同时独立执行超时及保护。PPS
   续约从 RequestSent 时间起算，续约间隔由授权给出，必须早于硬截止，
   硬截止不超过 10 s。每次续约重新提交且重新确认；固定合同时不发续约。
   本客户端和底层原生计时器不可并行重复续约。
5. 没有匹配 APDO、明确未发送或已收到对应拒绝时，只有在所有者重新批准
   后才可提交第一个 5 V 固定 PDO，电流仍由授权给出。提交结果不明、
   错序、故障、过期、抢占、拔出不会盲发第二笔。统一通过 `quiesce`
   取消未决工作并由受保护的原生策略处理退出。回调返回时复查单调时钟和
   截止时间。退出须拿到对应会话和票据、未早于停止且未过期的独立静止回执；
   若退出时重入、回执失效或未确认静止，保持 Draining 与票据，外部只可
   再次通知退出结果；不得以超时替代释放确认。
   所有者在销毁对象前必须调用 `stop` 并确认 Off。再次进入须新会话代号。
   清退时才收到拔线也必须更新回执时间下限，最后以 `releaseAfterDetach` 让
   所有协议拒绝旧连接。PM 先 `suspend()` 锁住端口并清退原票据；未排空不得
   断电或 `resume()`。恢复后 USB 归属重新未知，仍需新连接代次和独立复核。
   这是工作循环契约，不是已经接入真实 IOKit 休眠/唤醒通知。

物理父层的 `admit` 及 `readback` 必须分别返回新鲜的 `PLJ110ChargeFeedback::Frame`。
未取得充电器、线缆身份和实时输入范围时，连 TX 暂存也拒绝。已建立合同后仍需
按原事务读取真实输入总线，不能把请求上限乘积当作供电功率。见[共同反馈约束](CHARGING_ACCEPTANCE.md)。

## 依据及验证边界

- OPPO MT6993 源码 4d505a42：
  `vendor/oplus/kernel/charger/v2/charger_ic/oplus_hal_mtk6991V.c` 的
  `oplus_chg_set_pps_config` 使用 TCPM APDO 策略、请求及显式合同查询。
  部分拒绝分支也返回 0，不能只靠包装层返回值认定成功。
  `tcpc/inc/pd_core.h` 的普通 SPR 字段单位、`pd_process_evt_snk.c`
  的 PS_RDY 和 PPS 定时事件是这里的接口参考；未复制 Linux 驱动、鉴权材料
  或私有协议。
- [USB-IF PPS 概览，第 15 页](https://www.usb.org/sites/default/files/D2T2-1%20-%20USB%20Power%20Delivery.pdf#page=15)：
  定期请求及保护要求。[USB PD CTS，第 146–149 页](https://www.usb.org/sites/default/files/USB%20PD3%20CTS%20r1.4%20V5_OR.pdf#page=146)：
  续约、超时、切回固定 PDO 的验证语义。这里没有执行合规性认证。
- `python3 -IB plj110/sched/test_pps_policy.py`：ASan/UBSan 下用内存所有者
  验证提交、续约、回退、拒绝、时效、错序、重入、故障、跨协议互斥及延迟释放。
  夹具中的数值和加速时钟仅用于回归，不是硬件配置。
- `python3 -IB plj110/sched/test_charge_state.py`：现有读路径和合同证据回归。
  单个 ARM64 测试对象成功编译不表示 iOS 已拥有中断、PHY、策略准入或真实合同。

## MT6379 的 TCPCI v1 收发（标准 SPR 受电端，未绑定硬件）

`PLJ110MT6379PDSink.h` 把 `PLJ110PPSPolicy` 的提交回调接到 MT6379 父设备
regmap，并将实际 RX 字节、发送结果反向交给策略。它没有内核注册点，
**当前 iOS 镜像不会因此发出请求**。现有只读观察器没有 RX、IRQ 归属，
不能作为这个接口的所有者。也不使用本路径操作 SUPERVOOC 或 UFCS。

- 对照 OPPO MT6993 4d505a42 的 `drivers/mfd/mt6379-spmi.c` 和
  `drivers/misc/mediatek/typec/tcpc/` 下的 `tcpc_mt6379.c`、
  `tcpci_alert.c`、`pd_core.c`、`inc/std_tcpci_v10.h`、`inc/pd_core.h`。
  只走已确认的 PLJ110 PMIF-P/SID14，核对父设备 0x75 与子设备
  29cf:6379；每个父 regmap 片段最长 2 字节，短读/短写按失败处理。
- `attach` 要求受保护的独占所有权；`service` 处理一个串行化的中断快照。
  RX 先完整读 32 字节，再校验字节数、SOP、角色、修订、MessageID 和对象数。
  只接受标准固定 PDO 和可验证的 SPR PPS；保留其他 PDO 位置，不把需要额外
  PDP 证据的受限 APDO 视为无条件可用。扩展帧、未知控制消息和复位等
  非本子集事务交由原生所有者退出/恢复。
- TX 仅能写一个经过策略批准的 Request。写入计数、头和 RDO 后复核
  ALERT 状态，再触发发送。只接受同会话、同票据、唯一在途事务的单一
  TX 完成位。发送成功后仍需 Accept、PS_RDY 与独立合同回读。
  同批 TX 与 RX 按发送结果优先处理，重传帧去重。仅对匹配的 TX 位与
  已复制、支持的 RX 事件写一清除；保留其他告警，不清故障，不改掩码。
  不确定的发送结果不重发。调用者须按 `nextWakeMS()` 服务 `tick`，
  在断开/失去控制时进入有终态凭据的停机流程。
- 真机绑定仍需：① 对下述 MT6379 regmap 的独占准入、总线和电源域暂停/恢复
  确认；② 真实 `pd_evt` 中断归属、父级分发/重触发、
  SOP/GoodCRC 接收初始化、复位与收发序号，一次仅一个在途事务，中断采集时
  关联其描述符（不能事后猜 ID）；③ 实时 CC/角色/VBUS、SinkTxOK、线缆、
  适配器和电池/温度/充电泵保护准入，提交时原子复核，电源切换及独立合同
  回读、中止和安全静止回执。缺任一项不得注册，亦不能和另一个 TCPM 并发。
- 运行 `python3 -IB plj110/sched/test_tcpci_transport.py -v`。内存桩仅提供父级
  寄存器、时间及保护回调，收发和策略代码与待集成版本相同。测试覆盖
  精确的 PD2 固定档和 PD3 PPS 帧、续约、拒绝回退、合并中断、重复和长帧、
  非本方告警保留、过期/冲突/故障/撕裂/短传输、回调重入以及设备撤离。
  这些验证不替代 TCPCI 时序、真实总线接入或台架充电测试。

## PLJ110 的 MT6379 PMIF-P 父适配器（代码已接，未实例化）

`PLJ110MT6379PMIF.inc` 在 `PLJ110Battery.cpp` 中复用已有的 `gaugePMIF` 映射、
`PLJ110PMIFAcquire/Release` 和 MMIO 屏障。其内嵌的收发器使用这些实际父级回调，
而不是内存 regmap。iOS 27 overlay 已列入依赖；没有自动创建实例、额外映射或
新启动开关。未提供合格的板级所有者时不能运行。

- 对照 OPPO MT6993 的 `drivers/spmi/spmi-mtk-pmif-core.c` 以及
  `drivers/mfd/mt6379-spmi.c`。只允许 SID14 的 TCPCI 身份、状态、接收区、
  已归属中断的写一清除及标准请求暂存/触发。每次传输仅 1 或 2 字节；
  只有自己发起、已经返回有效数据的读取才退还 SWINF valid。继承的忙事务
  不清除；超时或错误隔离当前实例。写后持锁等待 9 µs，防止其他客户端
  立即重叠读取。锁竞争和保护回调之后均重查时限及所有权。
- 真正的所有者必须在同一串行工作循环提供端口租约、独占 IRQ、保护状态、
  合同回读及退出回执。`clockMS`、`owns`、`permitLocked` 在共享锁内
  不能睡眠、分配内存、再次访问总线或回调协议栈。板级所有者须在触发时
  原子核实已认证的线缆、适配器、功率目标、SinkTxOK 与全部保护条件，
  同时将唯一在途事务关联到收发中断。缺少准入回调、独占条件、匹配的
  设备身份或启用了只读观察器都不得发送。
- `python3 -IB plj110/sched/test_mt6379_pmif.py -v` 以主机内存替换最底层的
  SWINF 寄存器、时钟和硬件所有者，实际运行父适配器、TCPCI 收发、合同和
  策略。覆盖完整请求、合并中断、时限、锁释放、拒绝授权、NACK、超时、
  已有待读结果的保留及异常隔离。未验证真实中断时序、板端保护或输入功率。

## PLJ110 的 pd_evt 交接（内核入口，未注册物理中断）

- 保存的板级 DTS：共享 EINT 的 GIC SPI 414 高电平 → EINT-W 实例 2
  （0x13080000）索引 28 → GPIO61 低电平 → MT6379 的 hwirq 120。
  61 和 120 都不是 GIC 中断号。由原生所有者提供真实资源给 claim，逐项
  核对；不映射或改写 EINT/GIC，不操作 RCS。依据 OPPO MT6993
  pinctrl/mediatek/mtk-eint.c、mfd/mt6379-{core,spmi}.c 和
  tcpc_mt6379.c 的 mt6379_pd_evt_handler、rg_xlate。
- PLJ110MT6379PMIF::capture 只接受本轮分发的 GPIO61 单次 Shot，固定大小描述符
  按值排队，不访问总线。事务号在触发命令前发布，在中断采集时锁定，不从
  延迟处理时的当前请求反推。service 在同一串行工作循环每次处理一项；
  先在同一票据下采集并完成 MT6379 MFD 兄弟事件，随后按 0x8a
  判断是否需要读 TCPCI，复核 ALERT 一致才处理。0xdf 位 0 仍经
  finishPD 交给原生所有者处理，必须限制重入并重新采集；不使用旧的软件
  事件假装新 TX/RX。过期、丢失、冲突、角色外事件或交接失败停机。
  quiesce 须同步撤销所有采集和排队工作后才能报告静止并释放端口。
- 不再接受调用者自行提供的 STAT。父层必须由同一代共享控制器在 deliver 内
  调用 take、capture 并排队，确认所有兄弟 MFD 子项、受电端服务和真实工作
  回执后才能 rearm。共享控制器撤销或交接失败即撤回准入；即使再看到
  pd_evt 也不能重放旧票据。只读父域不提供受电端准入；attach 和定时器要求
  GPIO61 无待办，服务及各次总线事务只接受正在处理的 Shot。过早重开使旧工作
  失效，重开失败只隔离该子线到排空完成，不将其他 GPIO 一并停用。
- 已实现软件工作循环及挂起/清退契约，未接入持有物理中断和 PM 的真实驱动，
  也没有原生安全策略，不会在手机启动。

### GIC / EINT 原生父层（缺真实资源所有者，默认不挂接）

`0064-charging-eint-lease.patch` 在 PLJ110 外部 IRQ 分派的 BT / ADSP /
相机过滤后加一个仅针对 INTID 446 的分支。不改 IAR、EOI 或 GIC enable；
未发布父所有者时保持原默认 handler。此处没有虚构 IOKit GIC nub。
`PLJ110MT6993NativeEINT` 只凭本次 LK handoff 映射已知 GICD 与五组 EINT，
统一由共享父控制器锁及 PM 生命周期保护。确认为固定 affinity、已分配的
Group 1 视图和 level SPI；挂接前确认尚无 enable/active/pending。
在所获 IRQ 上还复核当前 CPU affinity、GIC active 和 enable。
不猜测/重写 IROUTER、优先级和安全组，不借用蓝牙或相机的线号。

- 挂接前审计五组的实际 MASK/STAT：未屏蔽或待处理位须逐项有现成消费者；
  未知待处理位或掩码变化即拒绝。运行时父层必须掌管所有子 IRQ 以及后续
  unmask。软件静态路由、空闲位或 DT 里的映射本身均不授予所有权。
- `PLJ110MT6993EINTParent` 仅允许同代现用票据的单比特写入 MASK_SET、ACK
  和 MASK_CLR（`mtk-eint.c`），偏移按该 bank/word 独立核验，并使用
  device barrier。其余 IRQ 交给真实兄弟所有者；无握手回执不重开。
  分派失败立即撤回协议准入，并由共享拥有者负责停源。关停先证实 SPI
  停放、IRQ 和工作循环同步，再用代次计数排空，排空前不释放映射或让新
  所有者接手。无启动参数，无自动注册、enable 或快充尝试。
- `test_mt6379_route.py` 的已保存 PLJ110 DTB 通过端到端原始拓扑检查；
  内存模型覆盖错误 SPI/CPU/配置、非空线、错误屏蔽、遗漏兄弟、保留位、
  重复票据、寄存器读回和关停在途等。`test_mt6379_pmif.py` 另外从
  内存 GIC 注入 SPI，跑实际 EINT 后端、IOKit 队列逻辑、MT6379 PMIF
  和 PPS Request→Accept→PS_RDY，再读经独立测试提供者返回的反馈；
  不是手机或 USB-IF 真实认证。

板级需要的真实所有者：保存的设备树中 GPIO61同时出现在 MT6379 和
`/subpmic-pmu-eint` 拓扑别名，别名未见独立使用者，但仍不能默认抢占。
其他 PIO 客户包括触控、连接子系统、NFC、PA、SIM 相关线和 SC8547D 主从。
先在**原厂系统正常供电**下保留五组实际使能/掩码/触发类型与每个活跃 IRQ
的消费者绑定、MT6379 的 pd_evt / 充电器/ADC/保护订阅、挂起及恢复时状态；
仅设备树和已保存 USB 日志不足以证明 iOS 持有这些资源。没有全线共享所有权、
安全策略和真实报文/功率回读时，保留原先基础充电，不运行此快充链。

### MT6379 MFD 与 XNU 工作循环（代码接通，未注册物理 IRQ）

- `PLJ110MT6379MFD.h` 按原厂 `drivers/mfd/mt6379-core.c` 的十组 IRQ_IND、
  EVT、MASK 表，由已取得 GPIO61 Shot 的工作循环读取真实 PMIF 寄存器。
  EUSB、GM30、UFCS dummy 提供各自的归属；兄弟所有者必须先保留完整快照和消费能力，
  否则不写一清除。允许的单字节 W1C 仅为本轮已取样、未掩码且仍在的位。
  如果写入半途失败，交付回执带尝试及已确认位；后半截无证据不能强行清除或重开。
- `mt6379-spmi.c:mt6379_spmi_check_of_irq` 在 GPIO-EINT 设置 bypass_retrigger，
  因此 PLJ110 的这条路径**不写 RCS 0x2b**。REG_PD_STAT/0x8a 仍独立确认
  是否存在 PD 事件，单独 ADC、USB 或充电器唤醒不代表 PD 合同。
- `PLJ110ChargeWorker` 只使用 IOKit 软件 `IOEventSource` 和 `IOTimerEventSource`，
  自身不注册硬件中断。真实共享 EINT 父层仍须拥有原子单次屏蔽、
  取票、提交和工作后重开权限；生产者只写固定单槽票据，收到队列重叠即挂起，
  不覆盖旧票据。工作循环只服务通过的 PD/厂商事件，按最早期限定时；硬件仍要有
  自己的保护时钟。休眠、逻辑故障或拆卸前由父层停 ISR 与同步，真实回执没到则
  保留对象和资源。主机以无物理 IOKit 源及模拟 PMIF 验证。
- 按原厂 `pd_policy_engine.c:pd_check_sink_tx_ok` 和
  `pd_process_evt_snk.c:PD_TIMER_SNK_FLOW_DELAY`，已有合同时主动 PPS
  续约/调档的 TX 提交，在同一 SWINF 锁下读当前 TCPC_CTRL、ROLE_CTRL、
  CC_STATUS 和 ALERT；活跃 CC 必须确实是 Rp 3.0 (SinkTxOK)，另一条开路、
  Rd 和极性一致、没有待处理告警。初次响应 SourceCaps 不走新发起 AMS 的条件。
  这仍不能替代原生 TCPM 按规范处理碰撞、异常反馈和线缆限制。

### MT6379 ADC 旁证（不推出总 USB 功率）

`sampleADC` 必须由持有稳定 PD 合同且无在途工作的一方在同一工作循环调用，
同时独占实际 ADC 转换器和 PM。只允许 PDVBUS 和 MT6379 支路 IBUS。
按 `drivers/iio/adc/mt6379-adc.c` 观察转换开始、等最短转换时间、
轮询有界、确认选择通道、读两个大端字节并恢复选择；共享 PMIF 锁在各次访问后
立即释放，等待不持有总线。原厂处理值乘 1000 得 µV/µA，返回值是 mV/mA，
无默认校准或电压安全假设。掉线、期限跨越或短读失败不返回样本；试写后不确定
则要求父层隔离 ADC 并撤销充电，不重试。该接口不是独立合同回读、更不能把
单支路电流当作主从泵活动时的总输入值。

### PPS 专用原生绑定及 IOKit PM（当前没有物理提供者调用）

`PLJ110PPSNativeBinding` 将专用共享 GIC/EINT 父层、GPIO61 单次票据、真实
`PLJ110MT6379PMIF` 与 IOKit 工作循环实例化为一组。从静止绑定开始，只有板端
`candidate` 给出当前物理连接、已初始化且隔离的接收端及时间窗后才允许
`claim`；`armPD` 成功前不开放 GPIO61。IRQ 的时间/票据从同一有资格的父层
取得，未处在 PD 所有权时照常交给本来持有的 MFD/兄弟驱动。
调用方不能给出自制 EINT 域或旧代次，必须由真实内核提供者交付一次完整绑定。

`PLJ110PPSPowerInterest` 用 IOCommandGate 串行注册在**同一真实 power parent**。
`WillChange` 先撤销租约、停交付并排空 PPS，只有收到真正静止回执才立即 ACK；
否则以板端已知的清退时限等待真实完成。`DidChange` 已到而回执找不到时隔离，
不得晚 ACK 或在下一轮直接恢复。注册和睡眠同时发生时，不能用初始 On 状态覆盖
新睡眠。恢复只开放重新准入，仍需新连接和 USB 仲裁；不自动开始协商。
这不是用软件阻止系统断电，硬件独立保护必须在 OS 超时的情况下仍成立。

以下是仍须由该手机原生驱动供应、当前**未绑定**的输入，不是默认模拟实现：

- DRV：GIC 446 全体 GPIO 当前消费者和 PM 所有权（`eint.held/covers/allow`），
  实际 `parkPD/parkAll` 和中断/工作撤销回执。GIC 使能和 TCPC 初始化不由这里代做。
- TCPM：`pmic.claim` 要求已由实际 Type-C 驱动初始化角色、极性、GoodCRC、
  收发序号和保护；`candidate/armPD` 要求物理连线，`admit/permitLocked`
  要求真实适配器、线缆、电池、热、看门狗和功率路径准入。
- MEAS：`pmic.readback` 绑定真正的连接、合同事务和独立回读；与同窗实测
  总输入一起发布。参见原厂 `tcpm_inquire_pd_contract`、`tcpm_dpm_pd_get_pps_status`
  及[验收](CHARGING_ACCEPTANCE.md)。Linux API 的同名地址、APDO 就绪状态、
  电量计净值、单支路 ADC 或复制 RDO 都不是此 iOS 接口的证据。厂商会话的
  独立认证、DP/DM 和两路泵所有者也没有通过这个 PPS 专用桥自动获得。

### 已初始化接收器的读回核验

接入、实际 PD 中断消费前及策略重新准入时，通过同一受保护 SWINF 回读
TCPC_CTRL、ROLE_CTRL、CC_STATUS、FAULT、MTST1、MESSAGE_HEADER_INFO、
RECEIVE_DETECT 和告警掩码。只接受单路有效、极性一致、未切换且非 BIST 的
受电端；要求 VBUSVALID、无 VBUS80/接口过温、SOP + Hard Reset 接收及
厂商要求的保护告警。异常不改配置、不抢清告警，需原生所有者撤销并按新一轮
接入重新核验。来源：mt6379_get_cc、mt6379_init_alert_mask、pd_core.h、
tcpci_core.h、std_tcpci_v10.h。后者的宏对 GoodCRC 使用 PD_REV20（1）
字段，与邻近注释不一致；这里只匹配厂商代码生成的头，绝不试写猜测值。
每次准入及最后的 TX 提交还直接读取 MT6379 CHRDET_STAT、IC_STAT、原厂
过压/欠压/过温、WDT、掉线和电芯监测故障位；MFD 清除故障前已保留同一
Shot 的原始标志，清位并不恢复本次准入。TCPC 的 MTMASK/MTINT/MTST 则检查
OTP、VCONN、VBUS 对 CC 短路、FOD 和活跃 CC。严格拒绝，不写保护、限流或
掩码寄存器，也不以这些干净读数替代真正的板级保护。

请求电流超过 3 A 还须在同一 TX 锁内读取同次连接的真实 SOP′ Discover
Identity ACK，验证绑定代号、时间窗、被动线和 5 A VDO（原厂
`pd_core.h:PD_VDO_CABLE_CURR`、`tcpm.c:tcpm_inquire_cable_inform`）。
不凭 CC Rp、source PDO、标称或 USB 设备属性推断 e-marker；不主动开启
VCONN 或发送 Discover，当前不承认主动线的大电流类型。时间跨过最后一次
板端准入也作废，不用这个校验给线缆供电授权。

读回不是 GoodCRC 实际收发证明，亦不能替代防抖、先配头再打开接收、
挂起/恢复和复位时序。参见 [USB-IF TCPCI §4.4.12–13](https://usb.org/sites/default/files/USB_TCPCI_R2_V1p3_30122_CLEAN.pdf#page=78)。

### 本次启动的物理路由凭据

`mkadt.py` 只预留 48 个零字节。独立的 `plj110/shim/mt6379_route.c` 使用现有
有看门狗和时间上限的收集器，仅在 LK FDT 完整通过验证、相关 phandle
全树唯一、PMIF-P/SID14 和 GPIO/EINT/TCPC/充电器资源全部匹配时填入
`/chosen/plj110-mt6379-route`。属性不匹配则保持空白，不会触发硬件操作。
`PLJ110MT6379PMIF` 在申请拥有权前用 SecureDT 独立核对；实际所有者交出的
中断资源也须一致。验证的是拓扑，不是签名、板端设备状态或中断所有权。

在仓库根目录运行 `python3 -IB plj110/sched/test_mt6379_route.py -v`；
可设置 `PLJ110_MT6379_DTB` 指向本地已保存的 PLJ110 抓取以额外验证，不将
原始 DTB 加入仓库。另由 `test_mt6379_pmif.py` 覆盖错误长度和每个字节
损坏时拒绝申请。未执行引导、测量启动耗时或认定正式镜像已接收该属性。

**未完成的物理桥接**：SPI 414 对应 INTID 446，由整个 EINT 共享。
`osfmk/arm64/sleh.c` 的 BT、ADSP、相机专用 filter 不能替代多路分发。
当前 ADT 没有可供 IOInterruptEventSource 使用的 MT6993 EINT/MT6379 子源。
还需拥有该共享线的真实 EINT 提供者处理各 bank 及其原有消费者，再由
MT6379 MFD 所有者分发、同步撤销 GPIO61 的 level-low 中断和 pd_evt，
并串行化挂起、恢复、独立保护准入与合同回读。不得直接挂接或屏蔽共享 SPI。

### MT6993 共享 EINT 分发核心（没有注册 GIC）

同一次 LK 收集额外发布 `/chosen/plj110-mt6993-eint`：464 字节，保存五个
bank 和本次启动的 213 项逆映射及去抖能力。PLJ110MT6993EINT 只接受已由
共享父设备持有、固定并供电的映射，使用 SecureDT 验证。按厂商
`pinctrl/mediatek/mtk-eint.c` 的端口步幅读取十个 STAT 字；非空时读取
MASK/SENS/POL/SOFT，逐位交给**所有**原有消费者。无法认领的位、掩码位、
软件触发、双沿和去抖均须交给原生所有者，不能直接当作充电中断。一个
消费者拒绝不会吞掉同轮其他 bank；失败后停止下一次分发，必须等同步撤销
回执后重绑。测试用上面的 DTB 命令，替换为普通主机内存，不操作设备。

目前没有能为这个核心提供映射、共有中断回调及各消费者撤销同步的原生
IOKit 父设备。保留原来 BT、相机、音频和其他中断路径；不抢占 INTID 446，
不配置域、复用或唤醒。父层还要持有所有消费者的分发权，包括 SPMI、触控、
SIM、NFC、独立 SC8547D 主/从及 MT6379 的其他子功能。

### 固定触发子线的单次交接

符合条件的普通子线才允许父控制器在 deliver 内调用 take。对照
`mtk-eint.c` 的 mask/ack/unmask 及 GKI `kernel/irq/chip.c` 的
handle_level_irq：先复核本位 STAT/MASK/SENS/POL/SOFT，给授权父层
一位 MASK_SET 操作，读回已屏蔽，再交付一位 ACK。返回的 Shot 保存
屏蔽前状态和屏蔽后掩码。完成工作后同一父层以原 Shot 调用 rearm，
父层要独立核实已完成回执再执行一位 MASK_CLR，并复核读回。不会再 ACK
新到达的边沿；不确定的写和重复票据不重试。无 issue 回调则没有任何
写入通道。issue 仍须在真实控制器锁内确认独占子线、原生模式及电源状态；
此处没有提供实际 GIC/EINT 寄存器写后端。一次性票据表须随父设备常驻，
不可临时放到中断栈。
