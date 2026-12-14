# PLJ110：USB PD / PPS 受电策略（未绑定硬件）

`X9PPSPolicy.h` 是主动的策略客户端，**不是** TCPC 硬件所有者。它调用
`Owner::submit` 提交请求，并根据真实所有者必须回送的事件推进或撤销状态。
当前仓库没有合格的 XNU 端口所有者：没有内核注册、默认开启、启动参数或
设备控制入口。现有 X9TCPC 只读采样不提供事件，也不能替代此接口。
主机测试唯一的实现是内存桩，没有屏蔽验证、改保护阈值或向设备发送报文。

## 所有者契约

1. 必须在同一串行工作循环上共享一份 `X9ChargePortLease`。USB 状态未知时拒绝；
   从接入到固定回退/续约全程持有 PD 票据，与 SUPERVOOC、UFCS 互斥。
   租约只是软件互斥；实际所有者还须在提交时原子复核端口、线缆、适配器、
   电池、热、输入和充电泵等保护条件。无法确认不得绑定。
2. `claim` 明确取得所有权后，每次消息或定时唤醒均由 `admit` 取得当前授权。
   所有时刻使用同一单调毫秒时钟。功率目标和上限都来自授权，单位 mV、mA；
   不从适配器标称功率、SOC 或 PMIC 状态推断。只处理已由所有者解析和校验的
   SPR 固定 PDO / PPS APDO；保留原始 PDO 位置。拒绝越界或错误单位，
   不对电压/电流向上取整。授权变化导致现有请求不再匹配时停止。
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
- `python3 -IB x9/sched/test_pps_policy.py`：ASan/UBSan 下用内存所有者
  验证提交、续约、回退、拒绝、时效、错序、重入、故障、跨协议互斥及延迟释放。
  夹具中的数值和加速时钟仅用于回归，不是硬件配置。
- `python3 -IB x9/sched/test_charge_state.py`：现有读路径和合同证据回归。
  单个 ARM64 测试对象成功编译不表示 iOS 已拥有中断、PHY、策略准入或真实合同。
