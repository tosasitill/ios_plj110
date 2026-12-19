# 20H392 WDS 请求与 448 的 IMS 承载边界

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

`448.txt` 在两次 SIM2 拨号时都读到 IMS 原始注册状态 0。捕获中成功建立的是 SIM1 默认数据承载。WDS `0x5566` 和 `0x5568` 的请求名称已从 20H392 原件核实，分别属于蜂窝数据状态和动态数据换卡许可。现有桥对这两条请求返回 `0x5e`，仍缺对应的 MT6993 状态接口与确认合同。

## Apple 请求形状

静态输入是固定 20H392 的 `libCommCenterMCommandDrivers.dylib`，arm64 UUID `7C3F4685-46D6-3178-B3EA-B43E59F11923`。以下消息均为 WDS service `0x01`。其他 service 可以使用相同的消息编号。

| WDS | 20H392 构造与字段 | 448 观察 |
| --- | --- | --- |
| `0x5566` | `QMIDataCommandDriver::updateCellularDataStatusInfo_sync(bool)`，`0x1f19ccc64` 构造请求，`0x1f19ccdac` 写入 `CellularDataStatus`。TLV `0x10`，u8 状态。回调 `0x1f19d7c2c` 检查结果并在失败时记录 `SetCellularDataStatusInfo`。 | 8 次，TLV 摘录 `10 01 00 01`，全回 `0x5e`。 |
| `0x5568` | `QMIDataCommandDriver::notifyCellularDataSwitchingAllowed_sync(bool)`，`0x1f19dfc50` 构造请求，`0x1f19dfe3c` 写入 `DynamicCellularDataSwitchAllowed`。TLV `0x10`，u8 许可。回调 `0x1f19dffac` 检查结果并在失败时记录 `NotifyDynamicCellularDataSwitchState`。 | 3 次，TLV 摘录 `10 01 00 00`，全回 `0x5e`。 |
| `0x5569` | `QMIDataCommandDriver::updateCurrentDataSIM_sync(SwitchSimCause)`，`0x1f19d751c`。`NotifyCurrentDataSub` 携带 TLV `0x10` u8 订阅和 `0x11` u8 原因。桥在 `PLJ110WDS.inc` 中只接受已经过 `020e` 确认的默认数据 SIM，并保护现有 bearer。 | 55.269 s 与 56.715 s 两次已确认的 SIM1 路由，原因值 3。 |

前两种请求的 TLV 类型可由构造路径引用的 RTTI `0x20dd2cd28` 与 `0x20dd2d638` 核对。表中的四字节摘录由日志 `10/1=01` 和 `10/1=00` 按 TLV 类型、一字节值的长度（小端 u16）、值还原。两个 Apple 回调在这条路径上只检查结果和记录失败。448 在两种请求都被拒绝后仍建立了默认数据会话，因而这个拒绝没有阻断该次默认数据会话。现有 `DATA_SET_CONFIG 0211` 还有默认数据 SIM 和启动设置字段，不能据请求名称把它绑定到这两个 Apple 通知。

## 448 的数据承载

`PLJ110 BB: QMI request to …` 由 `PLJ110Baseband.cpp` 的 400 条全局上限控制。应结合 `coachz_baseband.cpp` 的 COACHZ QMI 事务记录和 WDS 专用日志查询后段。448 最后一份 COACHZ 预算报告是 232.548 s 的 1,447 条、预算丢弃 0。WDS 在该预算内逐消息记录。

| 时间 | 同一捕获中的观察 |
| --- | --- |
| 57.453 s | WDS `0x20`，CID 15/14 分别请求 SIM1 mux 1 IPv4/IPv6，两条 Start 日志的 APN 长度均为 0。 |
| 58.412–58.413 s | 两个 client 在同一 SIM1 PDP3 上获得独立 lease。随后同一对 WDS CID 14/15 的 `0x2d` runtime settings 成功。 |
| 60.988 s、138.212 s | 两笔 SIM2 `0901` 后的 `0a05` 都报告 IMS 原始状态 0。拨号窗口未捕获 SIP 诊断或 ECPI2/132/6。 |
| 231.965 s | 同一对 WDS CID 发出 `0x21` Stop。 |

捕获可见的 `0x20` 和 `0x2d` 都归属于上述默认数据会话。448 没有可归属到 SIM2 IMS 的 WDS Start 或 runtime settings。这个观察覆盖 Apple 可见的 WDS 路径。MTK 内部 IMS context 是否曾建立、失败或由其他路径恢复，仍要靠同卡 MD 侧证据确认。

## IMS runtime settings 的后续合同

20H392 的 `QMIDataContextIPBase::parseImsSettingsFromResponse`（`0x1f1a97f14`）读取 `0x23` `ProxyIPv4List`、`0x2e` `ProxyIPv6List` 和 `0x32` `SnssaiPdnInfo`。普通 settings 路径在 `0x1f1a96508` 经 context 条件调用它，`ExtendedIPConfigChange` 触发的 IMS settings 路径在 `0x1f1a989b0` 也调用它。现有 PLJ110 `0x2d` 分支只从有效 lease 中返回已知 APN 和 IP family settings，未提供对应的代理地址或 S-NSSAI。其 ACT 路径用 `APN_TYPE=1`，不能用该会话的结果补充 SIM2 IMS 数据。

下一轮要对齐同一 SIM 和订阅的实际 carrier bundle 与 provisioning 状态、IMS context 或 MD 侧等价承载、P-CSCF 来源、`0a05/4a01` 和 SIP REGISTER。只有同卡承载和字段来源成立，才有条件接 IMS runtime settings。拨号推进另以 SIP 与 ECPI2/132/6 验证。

## 离线复核

从集成工作树运行。`awk` 只输出 WDS 事务头、两类拒绝、WDS Start 和最后一条预算报告。

```sh
llvm=/opt/homebrew/opt/llvm@22/bin
lib=.local/apple/dsc-20H392/System/Library/Frameworks/CoreTelephony.framework/Support/libCommCenterMCommandDrivers.dylib
"$llvm/llvm-dwarfdump" --uuid "$lib"
"$llvm/llvm-objdump" --arch-name=arm64 --demangle -d \
  --start-address=0x1f19ccc60 --stop-address=0x1f19ccdb4 "$lib"
"$llvm/llvm-objdump" --arch-name=arm64 --demangle -d \
  --start-address=0x1f19dfc4c --stop-address=0x1f19dfe40 "$lib"
"$llvm/llvm-objdump" --arch-name=arm64 --demangle -d \
  --start-address=0x1f1a97f14 --stop-address=0x1f1a98228 "$lib"
awk '
  /COACHZ qmi: (host|to-host) .* svc 0x1 / && / msg 0x(20|21|2d|5566|5568|5569) / { print }
  /PLJ110 QMI AT: reject service 0x1 msg 0x556[68] / { print }
  /PLJ110 WDS: Start msg/ { print }
  /COACHZ qmi: .* held back by the budget/ { budget = $0 }
  END { if (budget) print budget }
' "$HOME/448.txt"
```

本轮是静态源码与已有捕获复核。基线 `bb5c8557` 加集成工作树已有补丁，两套主机回归共 111 项通过。桥行为、镜像和设备状态未改动。


## 后续（2026-11-27）：`0x5566`/`0x5568` 已接为有状态通知

桥现已在 `PLJ110WDS.inc` 准入这两条请求（`plj110w_data_notice`）：校验请求形状（11 B、TLV `0x10` 恰一字节），
按客户端所属 SIM 记录最新状态字节（`plj110w_cellular_status` / `plj110w_switch_allowed` 及 seen 标记），
并走 `plj110w_request` 的统一成功回复（result 0）。畸形请求回 `PLJ110Q_ARG` 且不改状态。

语义边界与本文证据一致：两个 Apple 回调只检查结果并记录失败，448 在两者被拒时仍建立了默认数据
会话，故它们只是状态通知。记录值不进入 DDS/`0x5569` 路由、不改任何 bearer 状态、不下发 MD——
`DATA_SET_CONFIG 0211` 的默认数据 SIM 与启动字段不能仅凭名称绑到这两个通知上，若日后有 MD 侧
证据再另行接线。主机覆盖在 `plj110/baseband/test_wds_data_notice.py`：提取生产 handler 验证接受、
逐卡记录、最新值覆盖与畸形拒绝，并以源码合同锁定准入表、分发分支与"不触路由"的保证。
## 2026-11-27 补证：P-CSCF 来源闭合与 0x2d 下发

PR #13 的工厂 IMS ACT 已建立同卡承载；其 `0202` 确认帧即 P-CSCF 的 MD 侧来源。原厂基线 `radio-baseline.txt` 18:38:15.639 的 IMS ACT CNF（440 B payload）逐 TLV 解析如下（地址值在捕获中被 `2a` 掩码，只取结构；同帧 cbnet CNF 464 B 作对照）：

| TLV | IMS CNF | cbnet CNF | 含义 |
| --- | --- | --- | --- |
| 0x000 len4 | 0 | 0 | result |
| 0x100 len1 | 1 | 2 | CID |
| 0x101 | len1=0 | "cbnet" | APN |
| 0x102 len1 | 2 | 3 | PDP/APN 类型 |
| 0x103 / 0x8104 | 无 | 有 | IPv4 地址 count/地址 |
| 0x108 / 0x8109 | 1 / len16 | 1 / len16 | IPv6 地址 count/地址（PDN 自身地址） |
| 0x10d / 0x810e+i | 无 | 有 | IPv4 DNS |
| 0x112 / 0x8113+i | 2 / len16×2 | 2 / len16×2 | IPv6 DNS |
| 0x117 / 0x8118+i | 无 | 无 | **P-CSCF IPv4** count / 地址（4 B） |
| 0x11c / 0x811d+i | **2 / len16×2** | 无 | **P-CSCF IPv6** count / 地址（16 B） |
| 0x123 / 0x124 | 0 / 0 | 0 / 0 | MTU v4/v6 |
| 0x125 / 0x12a | 2 / 0xca | 3 / 0x12f | channel / trans_id |

tag 归属由本机 `libmtkmipc-ril.so` 的 `RmmDcEventHandler::decodeDataCallProfile@2bcad0` 反汇编独立确认：该函数以 0x117 为 count、0x8118+i 解码 IPv4 地址后打印 `pcscfV4`，以 0x11c 为 count、0x811d+i 解码 IPv6 地址后打印 `pcscfV6`；与上表"IMS 有、cbnet 无"的分布一致。本机原厂 IMS PDN 为 IPv6-only，故只有 v6 列表（2 个 P-CSCF）。

QMI 侧编码由固定 20H392 `parseField<ProxyIPv4List>`（`0x1f192539c`）与 `parseField<ProxyIPv6List>`（`0x1f1925564`）反汇编确认：均为 u8 count 后接原始地址数组（v4 每项 4 B、v6 每项 16 B，逐字节拷贝）。桥的 v4 地址在 MIPC 侧为小端存储，下发时按 `plj110wr_ipv4_tlv` 既有约定逐字节反转。

实现（分支 `radio/ims-runtime-settings`）：工厂序列 stage 4 在 ACT 确认后以 `plj110w_pcscf_publish` 把双列表存入逐卡 `plj110w_pcscf_lists`（count 上限 4、地址须通过 `plj110wr_address` 校验，解码失败不覆盖）；`PLJ110WDS` 的 `0x2d` 处理仅当该客户端 bearer 的有效 APN 为 `ims` 且同卡已有存储列表时，才在原 runtime settings 后附加 0x23/0x2e。默认数据会话输出不变。

S-NSSAI（0x32）结论：**无来源，不下发**。ACT CNF 的完整 TLV 清单中没有 S-NSSAI 字段，MD 侧数据面也不携带切片信息；Apple 解析器虽读 0x32，但桥没有任何可信输入可填，继续缺省。
