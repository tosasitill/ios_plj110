# PLJ110 厂商协议会话（未绑定）

`X9VendorChargeSession.h` 是正常厂商策略的客户端。它实际调用 owner 的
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

1. 同一物理端口、所有协议共享一个常驻 `X9ChargePortLease`，所有调用和
   事件在一个串行工作循环执行，回调不重入。默认 USB 归属未知，确认仲裁后
   才可由所有者解除优先状态。当前保守策略阻止所有快充客户端抢占 USB；
   厂商路径与 USB 争用 DP/DM，标准 PD 在 CC 上通信，这个准入门槛不是
   PD 协议要求，也不代表 USB 数据与 PD 无法共存。
2. `begin` 的 epoch 由物理所有者按连接递增；ticket 区分同次连接中的不同尝试。
   计时统一使用所有者单调时钟。sample 每次须原子重采并分配递增序号。
   request 必须原子复核本次许可、保护和独占，交由厂商策略识别及握手。
   只在它明确保证没有副作用时才可返回 Refused，否则按不确定处理。
3. 在每个相关事件及超时调用 `service`，在样本过期前续取证据。
   返回排队不等于供电。仅 `activeMode(now)` 且匹配 CPA、PHY、IRQ、DP/DM、
   确切协议、线缆/适配器/鉴权准入、保护及泵和供电反馈才承认当前模式。
   owner 独立负责所有硬件保护与看门狗，不依赖此客户端保证时限。
4. 取消、拔出、故障、过期、USB 抢占或下发结果不确定均进入收尾。stop
   按原 ticket 取消队列及工作，不重放。即使 USB 请求随后撤销，也必须先由
   原所有者给出新鲜终态，确认所有任务结束、供电路径退出、PHY/IRQ 空闲且
   DP/DM 回 AP。超时或停止失败隔离并保持占有；收到有效终态才准下一客户端
   进入。所有者及会话在退出 Idle 前不能销毁。

主机验证：`python3 -IB x9/sched/test_vendor_charge.py`。仅内存、ASan/UBSan。
