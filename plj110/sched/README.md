# PLJ110 调度与功耗策略（MT6993）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **状态更新 · 2026-12-18 r2156：** DDR 负载投票与调度 v3 已落码并过主机测试，真机功耗/流畅度未验收；睡眠仍只有熄屏、无 SoC suspend。下文 12-15 记录为历史。

## iOS 27 · 24A446（2026-12-15）

- **灭屏轮询**：主机模拟 10 秒无触点，亮屏轮询 1,112 次，逻辑灭屏后 604 次。代价是灭屏首触的最长请求等待增加 8 ms。第 5 节列出触发条件；真机唤醒、漏触和耗电还未对照测量。
- **充电**：r93 的两次采样都有外接电源，电池净电流却一正一负。r93、r94 的记录均不足以确认快充。[PD / PPS](PPS.md) 和 [SUPERVOOC / UFCS](VENDOR_CHARGE.md) 已用模拟事件验证，仍缺实际端口与共享中断接入。

从仓库根目录运行以下主机回归（macOS Command Line Tools，9 项）。这些用例不接触硬件，也不需要设备树文件：

```sh
(cd plj110/sched && python3 -B -m unittest -q test_sched_policy test_charge_state \
  test_charge_arbitration test_pps_policy test_tcpci_transport test_mt6379_pmif \
  test_vendor_charge test_sc8547d_owner)
```

默认 Xcode 15 的 ASan 若在 macOS 27 初始化失败，可只在测试 shell 内
使用 `export DEVELOPER_DIR=/Library/Developer/CommandLineTools` 及
`export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)`。拓扑另测：
`python3 -IB plj110/sched/test_mt6379_route.py -v`，可选将 `PLJ110_MT6379_DTB`
指向已保存的 PLJ110 `live.dtb`，不访问设备。

## 策略 v2 的设计依据

下文第 1 节为策略调整前的基线。结论标注：**实证** = 代码/原厂
源码可直接核对；**推断** = 由结构推导，未上机测量。性能与温升效果一律以
上机验证清单的数据为准，本文件不声称已提升。

## 1. 调整前的调度基线

### 拓扑与调度器

- MT6993（天玑 9500）：cpu0-3 = C1-Pro（capacity-dmips-mhz 793，调频域 0）、
  cpu4-6 = C1-Premium（952，域 1）、cpu7 = C1-Ultra（1024，域 2）；一颗 DSU，
  MPIDR Aff1 = 核序号。来源：OPPO `mt6993.dts` cpu 节点
  （performance-domains 0/1/2）与实测 MPIDR。【实证】
- ADT 把 8 核压成一个调度簇（`plj110/tools/mkadt.py`：cluster-id/type 全 0，
  真实分簇只以 `plj110-cluster` 私有属性发布）：XNU 按 `MAX_CPU_CLUSTERS=1`、
  无 `__AMP__` 构建，第二个 ADT 簇会越界其簇数组。后果是 XNU 调度器对三档
  核心完全无感知：线程放置不分轻重、没有 capacity 概念、QoS 只在单簇内
  排序。【实证：mkadt.py、`ml_parse_cpu_topology`、`cpu_data_init` 的
  CLUSTER_TYPE_SMP 默认】
- 8 核开机全在线且永不下线：`PLJ110CPU::quiesceCPU/haltCPU` 直接 panic，
  resume 未实现，树内无 PSCI CPU_SUSPEND 调用点。原厂 dts 有
  cpuoff/clusteroff/mcusysoff 深度空闲态，本移植只能靠 WFI 门控。【实证】

### 频率（governor v1，已在树内）

- CPU 调频不经 XNU cpufreq 框架（`bsd/dev/plj110_cpufreq.c` 是 SM6225 旧物，只在 `plj110/xnu/ios16/0001` 补丁里），
  由 `plj110_gpu_dependencies.c` 的 governor 线程独占：FDVFS 写频率请求
  （MCUPM 管电压），50 ms 周期（灭屏空闲 1000 ms），`plj110g` bit32 门控，
  默认开（plj110g 默认 61）。
- v1 决策：每域取域内最忙 CPU 的窗口利用率（XNU 累计 tick，非频率不变），
  wanted = 当前频率 × util/80，OPP 取整，降频保持 100 ms；触摸只给小核域
  1300 MHz 下限（与原厂 touch_boost 默认同值）；温度取 GPUEB 共享状态，
  ≥85°C 才收敛（85–95 线性到 idle OPP），温度未知时 cap = 开机频率。
- GPU governor 同线程：util/80、活动下限 900 MHz、上限 `plj110_gpu_khz`
  （设备配置 1716000）；DDR 由 DVFSRC 在 `ug=5` 下 INIT 锁定高档，
  `plj110_ddr_level=9` 另行投票。
- 放置干预只有两处且默认关：bit64 推荐核掩码（触摸+高负载时推荐
  cpu0+大核+prime）、bit128 把 swap 线程绑 prime（plj110g 默认 61 不含二者）。

### 卡 / 烫归因

卡：

1. 【实证】调度器无簇感知（上）：交互/渲染线程可能落在 C1-Pro 低频上，
   或与后台任务挤在大核上；默认连 bit64/128 干预都没开。
2. 【实证】调频反应慢且会振荡：50 ms 窗口 + 从当前频率按比例爬升，突发
   负载要多拍才到顶频；util 非频率不变，同一任务低频虚高、高频虚低。
3. 【推断】无场景区分：相机预览、游戏等持续负载与普通滑动共用一条 util
   曲线和 80% 目标，没有帧驱动的大核下限（触摸只抬小核）。

烫：

4. 【实证】热收敛太晚：85°C 前不限制顶频，撞墙后才急刹；温度未知时
   cap = 开机频率而非保守值。
5. 【实证】无 CPU 下线/深度空闲：8 核常驻在线，灭屏只能降到 idle OPP。
6. 【推断】持续负载下 GPU 1716 MHz 上限、DDR 高档与 CPU 顶频可同时
   成立，CPU/GPU 之间没有场景化的功耗让行（只共用温度 cap）。

## 2. OPPO 原厂对照

原厂源码：`.local/references/oppo-modules-dt-mt6993/kernel/
kernel_device_modules-6.12` 与 `.local/references/oppo-kernel-mt6993`（GKI）。

| 机制 | 原厂做法 | 本项目现状 | 等价落地（本分支） |
| --- | --- | --- | --- |
| EAS + 能量模型 | 按 capacity/能耗选核，FLT 负载跟踪，VIP 任务优先（sched/eas、mtk_energy_model） | 单簇 SMP，无 capacity | 调度器内不可行（MAX_CPU_CLUSTERS=1）；governor 侧场景推荐核掩码近似（bit2）。逐线程 QoS→簇未做 |
| schedutil（MTK sugov） | PELT 频率不变 util，util/目标比，上下调速率限制，nonlinear_opp_cap 按能效选 OPP | tick 窗口 util，比例爬升，仅降频保持 | v2（bit1）：峰值衰减 util 近似 PELT；场景目标 65–80；升频立即、降频几何步进 + 100 ms 保持 |
| touch_boost | 小核 1300 MHz，100 ms 时长，150 ms 间隔（performance/touch_boost） | v1 已同值实现 | v2 保留为 INTERACT 场景小核下限 |
| FPSGO | 帧时间驱动 CPU/GPU 下限与渲染线程放置（performance/fpsgo_v3/v8） | 只有 swap 计数，无帧策略 | v2：swap 活跃 → INTERACT；CAMERA/LOAD 给大核域 50%/60% 顶频下限；GPU 在 LOAD/CAMERA 目标 80→70（bit4） |
| core_ctl | 按负载上下线核，min_cpus = {4,0,0}（大核簇可全下线） | 无下线能力（quiesce panic） | 不做：需先补 PLJ110CPU quiesce/PSCI suspend，属独立工作；IDLE 场景以推荐小核掩码 + idle OPP 近似 |
| PPM / 热管理 | 温度分级 cap，提前收敛（ppm_v3、thermal） | 85°C 起收敛，未知温度 = 开机频率 | v2：70°C 起线性收到 idle OPP（95°C）；未知温度维持开机频率 fail-safe（与 v1 一致） |
| cpufreq-hw / FDVFS | MCUPM 管电压，内核写频率请求 | v1 已按原厂方式实现 | 不变 |

## 3. 本分支落地（boot arg `plj110sched`，2026-11-29 起默认 15；`plj110sched=0` = 全部旧行为）

- bit1 CPU 策略 v2：纯策略头 `plj110/kernel/src/bsd/dev/plj110_sched_policy.h`
  （场景目标/下限、峰值衰减 util、70–95°C 平滑热 cap、几何降频），
  glue 为 `cpu_govern2()`，与 v1 共用 util 会计与 FDVFS 写路径。
  主机测试 `plj110/sched/test_sched_policy.py`（99 项断言）。
- bit2 场景转向：场景分类（idle/light/interact/camera/load，信号 = 灭屏、
  触摸、swap 计数、GPU util、上拍 CPU 峰值）→ `sched_perfcontrol`
  推荐核掩码：idle = 小核域（0x0f），interact/camera 且温度允许 =
  cpu0+big+prime（0xf1），其余 = 全部（0xff）；interact/camera 同时打开
  bit128 的 prime 绑核窗口。调度器自有饥饿 failsafe 不受影响。
- bit4 CPU/GPU 协同：load/camera 场景 GPU governor 目标 80% → 70%。
- bit8 交互 GPU 滞回带（2026-11-29）：interact 场景下 GPU 利用率在 25–55% 之间保持当前频率；超出这个区间时，按 util=40% 计算所需频率（`plj110sched_gpu_wanted_khz`）。最初的纯 40% 目标在 493 上造成振荡：挂死前 4 s 内提交 26–30 次 OPP 切换，在 858↔1716 MHz 之间来回跳，两次挂死均发生在此期间。形态参考 OPPO mt6993 GED loading-based 策略（`ged_dvfs.c`，high=100-margin(30)、low=high×f[i+1]/f[i]，区间内保持，≥95 升 5 档，<20 降 2 档）。由于本 governor 的周期是 50 ms，区间取得更宽。主机模拟使用 485/486 实测的抖动负载：旧目标 40 个 tick 内切换 40 次，新滞回带只切换 1 次，稳定在 1248 MHz。属推断修复，尚未上机。
- 默认值：bit1/2/4 在 486 实测（滑动帧率中位数 32.8→43.7），2026-11-29 起默认开启；`plj110sched=7` 复现 486，`plj110sched=0` 逐字回旧行为。尚未完成 10 分钟重度使用稳定性验收。interact 大核/超大核下限已于 2026-12-17 补上（见 §3.1）。
- 相机场景经 `plj110_sched_camera_active()` 提示进入；当前无调用方
  （预定接入点是 `plj110_camera.c` 的会话起止，本分支未动相机文件
  以免与并行相机工作冲突），接入前 camera 场景不可达，其余场景不受
  影响。
- 可观测性：启动横幅 `PLJ110 SCHED: plj110sched=…`；周期日志 `PLJ110 SCHED:` 行
  （当前场景、五场景驻留 tick、三域 up/down commit 数、热 cap 触发
  tick、steer 掩码），与既有 `PLJ110 CPUFREQ:`/`PLJ110 GPU GOV:` 同周期。
- 前置条件：依赖 plj110g bit32（默认开）与 governor 就绪
  （`cpu_boost_ready`）；任一 bit 单独可关，`plj110sched=0` 逐字回旧行为。

### 3.1 2026-12-17 整机调度/睡眠增量（默认开，随 plj110sched bit1）

- INTERACT 场景大核下限 = 顶频 40%、超大核 35%（FPSGO 式）：场景转向已把渲染
  线程放到 cpu0+大核+超大核，此前大核/超大核无下限，线程可能落在 idle OPP
  上等比例爬升。场景只在触摸/swap 后保持 100 ms，能耗窗口有界，热 cap 仍优先。
- peak util 衰减分场景：LOAD/CAMERA/INTERACT 维持 /8，LIGHT /4、IDLE /2，
  LIGHT 降频保持 100→50 ms。突发结束后更快回到高效 OPP（schedutil 速率限制
  的等价物）；升频仍立即。
- 修灭屏 GPU floor 不可达 bug：原 delta-and-not-dark 门控使 IDLE（必然灭屏）的
  450 MHz cap 永不生效，后台 GPU 工作继承亮屏 active floor。现灭屏/IDLE
  请求 cap 450 MHz，亮屏保持 active floor。
- 未做：CPU 下线（plj110cpuoff 仍默认关，PSCI 热下线从未真机验证，贸然默认开
  有 panic/挂死风险，需按 plj110/cpuoff/README 清单上机探测后再默认开）；
  相机场景提示仍无调用方（相机文件并行工作中）；DDR 仍 INIT 锁定高档
  （DVFSRC 动态投票未做）；系统深度睡眠（suspend）无实现，灭屏靠
  idle OPP + 1000 ms governor 周期 + 触摸轮询降频 + GPU retention。
- 主机测试 test_sched_policy 通过（含新下限/衰减断言）；未刷机。

## 4. 上机验证清单

同一候选分别以 `plj110sched=0`、`plj110sched=7` 与默认值（15）启动对照：

1. 桌面滑动 60 s：日志 scene=interact、steer_mask=0xf1；对比
   `PLJ110 CPUFREQ:` 的 request 分布与帧时间（既有 frame 日志）。
2. 持续 GPU 负载（游戏）5 min：约 1 s 持续高负载后 scene=load；
   温度曲线对比——到达 85°C 的时间应变长、峰值温度应下降；
   capped tick 计数随温度上升而增长。
3. 灭屏待机 10 min：scene=idle、steer_mask=0x0f、governor period=1000，
   三域回到 idle OPP。
4. 冷启动重应用：对比启动耗时与小核/大核域 up commit 节奏
   （v2 应更快到顶频、回落更平滑）。
5. 回退确认：`plj110sched=0` 时无 `PLJ110 SCHED` 横幅，行为与旧候选一致；
   单 bit 关闭可定位问题来源。

## 5. iOS 27 逻辑灭屏下的 S3910 轮询

- 固定 UniXNU 的 12377 补丁没有这一板级策略；本地参考的 CPU idle 统计也不能替代
  S3910 的 SPI 读。OPPO / Synaptics 的 ATTN 中断方案不可直接照搬：r87 有两次
  报告在读前采样 ATTN 时未拉低。仍定时读，不用 IRQ 或探针开关判断有无触点。
- r87 的 135.911 s 出现 display off，140.584 至 280.652 s 的 14 个完整窗口合计
  15,806 次轮询均为空读。CPUFREQ 的灭屏样本为 100/0/0%，请求 2700/500/500 MHz，
  GPU GOV 窗口均值 0%，周期仍是 50 ms。前者是各域最忙核在采样瞬间对应窗口的
  利用率，不是整机平均值；不能由此把 CPU 负载归因于触摸。只有 CPU 峰值低于
  5%、GPU 无新增忙时、渲染空闲检查通过且逻辑灭屏，governor 才选 1000 ms。
- `plj110_touch_poll.h` 只在逻辑灭屏、无触点、无恢复、连续 32 次空读之后，将下次
  轮询等待由 8 改为 16 ms。收到亮屏请求会唤醒长等待，登记后复查状态防止漏唤醒。
  亮屏空闲仍为 8 ms，按下仍按 plj110g bit8 为 4/8 ms，错误重试仍为 4/20 ms。
  黑屏首触的最长**请求等待**增加 8 ms，另计总线时间和调度抖动；是否漏短触、
  实际亮屏延迟和耗电均待设备对照。该策略不控制深度睡眠、GPU retention 或充电。
- `python3 -B plj110/sched/test_sched_policy.py` 中的合成 10 s 无触点序列，每轮假定
  1 ms 读耗时，旧版和亮屏均 1112 次，灭屏 604 次。仅为代码路径对照，非实测唤醒。

## 6. 充电状态与协议证据（只读）

- r93 的两次采样同为 `SOC=62% external=1 status=1`，电池净电流却从
  +484 mA 变为 −390 mA。OPPO MT6993 的 `mt6379-charger.c` 中，
  `mt6379_get_charger_status` 把充电使能且处于 SLEEP 至 BKGND 的状态归为
  charging。这是充电器状态，不等于电池有净增益，也不能推出 USB 输入功率。
- `PLJ110Gauge.inc` 延用原有读数与周期，额外在状态变化和恢复时记录
  `pmic_stage`、`enabled`、`capable`、电池侧 `net=in/out/zero` 及
  `battery_net_uW`。当前没有真实协议所有者，`contract=unobserved`、
  `input_valid=0`，零值不表示实测为零。新增[带时间戳的输入样本](CHARGING_ACCEPTANCE.md)
  与电池侧净值独立。读失败、两次检测插拔状态不一致、未知阶段或样本被拒
  时撤销外接和充电标志。先看 `PLJ110BatterySampleValid`：无效不代表已拔线，
  也不能继续使用上次电流。失败分支在主机复现，不是 r93 负电流的已证实原因。
- 板级设备树有 MT6379 TCPC 和独立 VOOC/UFCS PHY，但本采样路径没有它们的协议事件。
  不能把检测到供电或支持 APDO 当成 PPS 已生效；需同一次连接中的能力、
  对应 PPS 请求与 Accept、PS_RDY 等控制器证据（[USB-IF PD 测试规范，p.39](https://www.usb.org/sites/default/files/USB%20PD3%20CTS%20r1.4%20V5_OR.pdf#page=39)）。
  厂商协议也需要受支持接口的会话反馈。这里不发协商报文，不改变既有供电、
  电流限制或保护策略，不宣称已接通快充。
- `python3 -IB plj110/sched/test_charge_state.py` 用主机内存桩运行实际
  `gaugePoll → PLJ110BatteryReport → PLJ110Battery`；不链接硬件访问代码。

## 7. PLJ110 的 MT6379 Type-C 只读驱动（默认关闭，未上机）

`PLJ110MT6379TCPC.inc` 进入 iOS 27 plj110 overlay。仅在显式 `plj110_tcpc_ro=1`、
MT6993 和与 r93 相符的 0x4231 电量计上下文中，由原有 worker 在成功发布电池
样本后**另行**取得 PLJ110PMIF 锁。不增加线程或改变轮询周期。依据：

- 保存的 `live.dts` 第 694、2672、2818 行：MT6379 的 SID=14；
  `spmi-dev-mask=0x55a8` 第 14 位为 1，对应 PMIF-P（0x1c018000）。
  OPPO MT6993 源码 4d505a42 的 `drivers/spmi/spmi-mtk-pmif-core.c` 将该
  位映射至 path 1，`mt6993_pmif_arb` 使用 SWINF2。r93 USB 第 984 行相同
  父总线读到 DEV_INFO=0x75；**这不验证子设备已经可访问**。
- `drivers/misc/mediatek/typec/tcpc/tcpc_mt6379.c` 的 `rg_xlate` 把 TCPC
  逻辑页 0 映射至父设备的 0x400 页。要求 PMIF 已启用，先匹配父设备 0x75，
  再匹配子设备 VID:PID 29cf:6379。未匹配、传输或加锁失败则停止该观察器，
  不撤销已发布电池数据、不重置总线。不读 RX FIFO 或厂商中断事件寄存器，
  不清 ALERT/FAULT（原厂另有写清操作），不改 CC 或电源。既有 SWINF
  VLDCLR 是接收本次主机读结果，不是 TCPC 应答或 IRQ 清除。
- 只接受两轮一致的角色、CC、MTST1、FAULT 和 ALERT；拒绝 DRP 搜寻中、
  双 CC、过温/故障及 VBUS 与外部检测矛盾的单 CC 受电判断。
  `sink-cc1/2` 仅指采样时的受电端口迹象。ALERT 可能是历史锁存；
  10 秒轮询无法捕获完整握手，不能从这个观察器派生合同或电流预算。
- 标准 PD/PPS 仍需经确认的 `pd_evt` 中断归属、收发与复位时序、受保护的 TCPM
  策略和充电准入。原厂 `oplus,pps_charge → virtual_pps → mtk_pps`；
  SUPERVOOC/UFCS 则有独立链路。`live.dts` 里的 I²C1 主 SC8547D
  同时标记两种 PHY，`oplus_hal_sc8547d.c:2462` 按启用的协议分发中断。
  还需核定 DP/DM 与 USB 数据的互斥归属、充电泵、线缆/适配器、温度与
  厂商准入。不能仅因 MT6379 同时声明 UFCS 节点就选它代替实际 PHY。
- `python3 -IB plj110/sched/test_charge_state.py` 运行 17 组主机用例，包括实际
  PMIF 单字节命令生成、地址白名单、身份拒绝、读超时、撕裂读、拔插和故障。
  测试以纯内存寄存器代替真实 MMIO，未触碰设备。

### PD 协议事件消费接口（独立主机验证，未绑定）

`PLJ110PDContractEvidence.h` 仅接收未来合格的单端口控制器所有者归一化后的
SPR 受电事件；没有注册入口、报文发送、设定电压电流或给充电器授权的能力。
它不在运行时 overlay 中实例化。现有 10 秒端口观察器不能充当所有者。

- 同一所有者在同一单调递增会话内按序提交 Source Capabilities、已发送的
  Request、对应 Accept、PS_RDY。随后仍需最新的受电角色、明确合同、已选
  PDO 位置、协议类型和电压/电流回读逐项匹配。事件顺序号与事务号是所有者
  归一化的标识，不拿 PD 头中的循环 MessageID 做跨方向关联。
- 原厂 `pd_dpm_reaction.c:dpm_get_pd_connect_state` 的 APDO 就绪值只看源端能力。
  `pd_policy_engine_snk.c` 记录接受的 RDO 位置，`pd_process_evt_snk.c` 在
  Transition Sink 中处理 PS_RDY，`tcpm.c:tcpm_inquire_pd_contract` 要求
  explicit contract。仅有原厂任一单项回调均不足以证明选中了 PPS。
- 错序、失去所有者、拔出、拒绝、复位、故障、过期或回读矛盾撤销证据。
  事件截止时间须由合格所有者提供；这里不猜测协议计时常数。结果仅是
  对日志/事件的保守判读，不改变实际合同。上面的主机测试还用合成事件
  验证了 APDO 已提供但只选固定 PDO、旧会话重放和新会话恢复等分支。
