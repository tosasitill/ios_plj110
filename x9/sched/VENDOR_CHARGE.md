# PLJ110 厂商协议会话（未绑定）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

**iOS 27 · 2026-12-15：SUPERVOOC / UFCS 未在真机完成验证。** 主机回归覆盖回调超时、退出期间拔线和跨协议争用。旧会话的回调不能重新启用中断；拔线后必须取得新的停止确认才能释放端口。板上仍缺共享总线与中断管理、厂商认证和热保护接入。r93 外接供电不代表任何厂商协议已握手。见[离线回归入口](README.md)及[独立的 PD / PPS 路径](PPS.md)。

`PLJ110VendorChargeSession.h` 是正常厂商策略的客户端。它实际调用 owner 的
`sample → request → sample → stop → sample`，没有默认 owner、用户态入口、
电压或电流设置、寄存器操作或鉴权替代。当前只有主机测试绑定内存回调；
没有在 iOS 运行时接入物理控制器，不能据此判断实机支持快充。

## 板级依据与映射

- PLJ110 保存的 `live.dts:8775` 主 SC8547D 同时标记 VOOC 与 UFCS。
  OPPO MT6993 模块源 `4d505a42` 的
  `vendor/oplus/kernel/charger/v2/ufcs_ic/oplus_hal_sc8547d.c:sc8547_interrupt_handler`
  按使能模式分派同一中断，不能同时开两种接收路径。
- 同目录 `oplus_chg_cpa.c` 的 `oplus_cpa_request` 请求识别，
  `oplus_cpa_switch_start` 确认选中的协议，`oplus_cpa_switch_end` 只安排收尾；
  没有哪一个单独证明已在充电或已完成释放。VOOC 家族的选择还须区分
  `oplus_chg_vooc.c` 中的 SID、启动和实际充电状态，不能把普通 VOOC
  提升为 SUPERVOOC。`oplus_chg_ufcs.c` 同样分开 ONLINE 和 CHARGING，
  并有到 UFCS 和回 AP 的 DP/DM 路由。
- 以上是 Linux 参考语义，不是可直接在 XNU 链接的 ABI。固定版本 UniXNU
  `e893717` 的相关配置、补丁、驱动和报告未找到该板 SC8547D 协议所有者。

## 所有者约束

1. 同一物理端口、所有协议共享一个常驻 `PLJ110ChargePortLease`，所有调用和
   事件在一个串行工作循环执行，回调不重入。默认 USB 归属未知，确认仲裁后
   才可由所有者解除优先状态。当前保守策略阻止所有快充客户端抢占 USB；
   厂商路径与 USB 争用 DP/DM，标准 PD 在 CC 上通信，这个准入门槛不是
   PD 协议要求，也不代表 USB 数据与 PD 无法共存。
2. `begin` 的 epoch 由物理所有者按连接递增；ticket 区分同次连接中的不同尝试。
   计时统一使用所有者的单调毫秒时钟。必须提供无 I/O 的 `clockMS`，在
   capture 持锁时也能读取；入队时间不能代替回调返回时刻。sample 每次
   须原子重采并分配递增序号。
   request 必须原子复核本次许可、保护和独占，交由厂商策略识别及握手。
   只在它明确保证没有副作用时才可返回 Refused，否则按不确定处理。
3. 在每个相关事件及超时调用 `service`，用当前时间，而非旧事件时间。
   `nextDeadlineMS()` 是当前有效期上界（0 表示未设截止时间），必须在到期前
   完成采样。识别、IRQ 处理、采集或归还耗时跨过上界时，不得承认新快充
   状态、重开中断或通过新样本填补失效间隙。终态样本自身也须在返回时
   有效且仍属独占者。隔离后仍需响应独立终态事件。
   返回排队不等于供电。仅 `activeMode(now)` 且匹配 CPA、PHY、IRQ、DP/DM、
   确切协议、线缆/适配器/鉴权准入、保护及泵和供电反馈才承认当前模式。
   owner 独立负责所有硬件保护与看门狗，不依赖此客户端保证时限。
4. 取消、拔出、故障、过期、USB 抢占或下发结果不确定均进入收尾。stop
   按原 ticket 取消队列及工作，不重放。即使 USB 请求随后撤销，也必须先由
   原所有者给出新鲜终态，确认所有任务结束、供电路径退出、PHY/IRQ 空闲且
   DP/DM 回 AP。超时或停止失败隔离并保持占有；收到有效终态才准下一客户端
   进入。所有者及会话在退出 Idle 前不能销毁。
5. 物理所有者确认拔出时按原票据传 `cancel(key, now, Detached)`。清退中才
   到达的拔出仍需拔出后的独占终态；不重发 stop、不延长等待。首个收尾原因
   保存在 `reason()`，`sawDetach()` 单独记录拔出。释放后共享端口拒绝旧连接
   代际，必须以更高 epoch 重新接入。仅失去 sink 角色不视为物理拔出；普通
   取消仍允许同一连接在确认静止后切换协议。

主机验证：`python3 -IB plj110/sched/test_vendor_charge.py`。仅内存、ASan/UBSan。

## SC8547D 主控制器适配（未绑定实机）

`PLJ110SC8547DOwner.h` 实例化上面的会话，连接板级 I²C 读、主 IRQ 分派、
原厂 CPA 请求、取消和终态。下列源文件相对于上述 OPPO `charger/v2/`。

- `live.dts:8742,8775,9092,9135`：主芯片 I²C1 地址 0x6a、GPIO 38；
  I²C3 上的同地址是从泵，不能用从泵的应答认主芯片。只允许在 owner
  的一致快照内读取 0x36、0x2b、0x07 各一字节。按
  `ufcs_ic/oplus_hal_sc8547d.c` 的 `sc8547d_hw_version_check` 匹配 0x49，
  按 `voocphy/phy/oplus_sc8547.h` 区分 VOOC 使能和主泵使能。
  使能位不等于在供电。短读、身份不符或快照期间发生换主都不准入。
- 主 IRQ 必须由绑定者在采集时标注原票据、序号和互斥路由。仅交给一个
  原厂处理器，重复、丢序、过期和冲突不派发。适配器不抢读或清除中断，
  不动 FIFO。中断处理返回成功只表示已处理，不能当作握手成功。
- `include/oplus_chg_cpa.h` 中 VOOC/UFCS 请求分别为 3/4。
  `oplus_chg_cpa.c:protocol_identify_request` 可能先写待处理位再返回
  `-EBUSY`，也可能返回 0 但尚未调度。因此所有非零返回按结果不确定清退，
  0 仅表示已提交。终态还检查对应待处理位、充电状态、主泵关闭和独立归还凭据。
- `include/oplus_chg_vooc.h` 的 SID 低四位为 3 才是 SVOOC，另须核对
  ONLINE、STARTED、CHARGING 和非普通路径。`ufcs/ufcs_event.c:ufcs_check_handshake`
  消费硬件握手结果后立即恢复 IDLE；`ufcs/ufcs_policy_engine.c` 之后还要
  完成 PING，才能由 `ufcs/ufcs_intf.c:ufcs_handshake_success` 确认。
  单次硬件成功或 UFCS ONLINE 均不够。两条路径都要求对应实测的供电、
  主从泵健康、线缆、适配器、认证、热控和保护准入。

### 真实绑定仍缺的输入

1. PLJ110 的 MT6993 I²C1 串行访问及版本一致性保障，包括休眠/唤醒和总线错误；
   `PLJ110Battery.cpp` 的 Qualcomm GENI I²C1 不能代用。capture 必须核对本次
   连接和实际绑定的主芯片；`hal/oplus_virtual_ufcs.c` 经
   `ufcs_get_ufcs_device()` 取运行时设备，不能仅凭设备树断定当前后端。
2. 主 GPIO 38 中断归属与两个原厂处理器；由真实所有者在消费中断前再次
   核对所有权、对应物理路由、保护和时限。停止阶段的硬件收尾中断由原厂
   驱动自行处理。DP/DM 必须独立确认：`hal/oplus_virtual_dpdm_switch.c`
   的 setter 即使底层失败也会记录请求模式，getter 只返回缓存。
3. 同一受保护所有者提供 CPA 原子准入和原始返回、MMS 与 UFCS 类实时状态、
   真实鉴权及充电泵、实测供电、温控、看门狗、USB 仲裁，撤销待执行请求
   并按原票据出具硬件静止凭据。缺任一条件不绑定；不提供裸寄存器写接口
   或用户态绕行入口。

运行 `python3 -IB plj110/sched/test_sc8547d_owner.py` 以主机内存桩验证该适配器
和实际会话调用链。通过不代表已取得实机 I²C、IRQ 或厂商策略所有权。

## MT6993 I²C1 父层（FIFO 实现，未取得实机总线）

内核只提供带 `bus, route, domain, generation` 的构造器，直接使用 `PLJ110MT6993I2C1`；
简化构造器和合成 IRQ 入口只用于非内核测试。
此时 `provider.readByte` 必须为空。两种传输同时给出会拒绝绑定，
总线异常不得回退到另一入口。执行位置在 capture 与 finish 之间。
`test_sc8547d_owner.py` 同时覆盖这个入口；内存桩只实现父层映射与寄存器行为，
未替代 FIFO 事务代码。

- 数据来自 PLJ110 的 `live.dts:8742,14172`，OPPO 模块源码
  `4d505a42` 的 `kernel/kernel_device_modules-6.12/drivers/` 下
  `i2c/busses/i2c-mt65xx.c`、`clk/mediatek/clk-mt6993-peri.c`、
  `pinctrl/mediatek/pinctrl-mt6993.c`。I²C1 走 MT6991 兼容 v2，
  无 ch-offset，400 kHz 上限；GPIO 196/197 复用为 SCL1/SDA1。
  校验主时钟、PERAO DMA 时钟、引脚、电平、已初始化低速/快速时序、空 FIFO、
  无中断和空闲 APDMA。只借用 owner 已锁定、合格的时钟和时序，不改门控。
- 仅对 0x6a 做 1+1 字节合并读；地址寄存器用 SLAVE_ADDR1，
  数据口按字节访问，控制寄存器为 32 位。`mtk_i2c_transfer` 对同址先写后读
  关闭 auto_restart；因此 WRRD 控制有重复起始位，但 START 不带 MULTI_TRIG。
  编程控制器不等于写充电芯片：唯一发送的字节是三个允许的寄存器索引。
- 轮询步长 5 μs，每次最多 50 ms，另有循环次数上限；仅确认单一成功且
  START 停止、FIFO 恰有一字节时才清本次完成位。芯片 ID 错误也要恢复
  已借用的寄存器。写后失去归属、出错、数据长度不符或结果不确定均隔离，
  不清他人事件、不复位、不重试。隔离时由物理父层保留恢复责任。
- 真机仍缺板级 bus pin：必须与 0x75 的常开 RT6160 等所有使用者及
  休眠恢复共用排他锁，核验主从映射、实际时钟代际与读写屏障，并在整个
  事务中复核原票据和样本有效期。不能只靠空闲寄存器推断所有权。无这些
  条件不会注册、访问设备或替代真实 IRQ、认证、热控和充电泵策略。

## GPIO38 单次中断交接（尚未注册共享父中断）

- `live.dts:8783,12957,14051,15144–15152`：PIO 的 EINT 矩阵中 GPIO38
  对应实例 0、局部索引 29，即 EINT-E（0x12080000）首个 STAT 的 bit29；
  bit28 属于从泵 GPIO37。共享父线是高电平 GIC SPI 414，不是 GPIO 编号。
  `mtk-eint.c` 的四元组及触发类型翻译、`oplus_hal_sc8547d.c:sc8547_irq_register`
  要求实际子线配置为下降沿、one-shot，不能把 DTS 中类型 0 当作已配置。
- `mt6379_route.c` 在同一轮 LK 收集中校验 I²C1/3 总线资源、主从地址、
  两种 PHY 声明、PIO 引用、主 GPIO38/从 GPIO37 及 EINT 逆映射。只在匹配时
  发布 `/chosen/plj110-sc8547d-route` 32 字节；缺项时保持为零，不授权所有权。
  XNU 在申请总线前独立核对这份拓扑，仍需真实 `route` 和运行时主控制器回读。
- 共享父驱动在 begin 完成前保持子线屏蔽。硬中断必须在 `deliver` 内
  `take` GPIO38 后提交同一代 `PLJ110MT6993EINT::Shot`；`Edge` 不再允许手填
  STAT、MASK 等寄存器值，只带互斥协议路由及时限。成功时按值排队一个
  Notice。capture 不锁、不分配、不碰 I²C，不读取可变会话。
- 工作循环优先调用 `service(notice, now)`，此时才分派真实协议回调。
  队列丢失、边沿/屏蔽条件无效、过期或 USB 抢占按故障收尾。停止先关闭
  捕获，父层同步等待在途 ISR、撤销旧工作后才可确认 workDrained。
  只有成功处理且仍持有线路时才允许父层按原 Shot 重新使能该子线。撤销时由
  原生父层独立收尾并核实停止，不能用重开掩盖丢失的工作。I²C FIFO 在各次
  guard 中复核同代、同一待处理票据；中途失去凭据且事务有未明写入时隔离。
  真正供电还须核对[保护和独立总输入反馈](CHARGING_ACCEPTANCE.md)。
  PLJ110 尚无此共享 EINT 实例的物理分发器，本代码不写 EINT/GIC、GPIO 或
  任何屏蔽/应答寄存器。主机测试同 `test_sc8547d_owner.py`。
