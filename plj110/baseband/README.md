# PLJ110 基带桥：AT 控制面、MIPC IPv4 WDS、DPMAIF 与通话状态

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **状态更新 · 2026-12-18 r2156：** 短信（park WMS ready 查询）与 IMS（park NAS 0x0073 至 serving sample）修复已落码，但短信收发、IMS 注册（qualified=1）、通话语音数据面均未真机验收；语音音频数据面尚未构建。下文 12-15 记录为历史。
>
> **状态更新 · 2026-12-21 空心信号（落码未验，进 r2196）：** r2194 真机 NAS73 park 已成功（双卡 sysmode 12、services 0x3）、factory IMS config 已接受、IMS ACT 41/46 s 成功，但信号仍空心。根因是 `plj110i_voice` 只发 TLV `0x14`（LTE service-status，SysInfo 内已重复存在），从未发 libqmi voice-support `0x21/0x29`，且值被 MIPC 注册快照 validity/epoch 门控。已改为双 tag 同发、仅以 CGATT+LTE/NR 注册+已证 carrier Voice service 为门，转换时打印 `PLJ110 IMS: SysInfo SIMx ... voice-support TLV 0x21=1 0x29=1` 探针；主机测试 `test_ims_voice_tlv.py` 通过。真机验收仍待 r2196：信号实心 + qualified=1，未验前不宣称修好。
>
> **状态更新 · 2026-12-20 夜班（落码未验）：** NAS 0x0073 park 改为 sysmode 与 services 双条件才答（此前 serving 样本一到就答，factory IMS config 未接受时 services=0 会把 bb_mask=[None]/qualified=0 锁死整机；指示消息号未闭合、无后续更新可修），deadline 只答已证状态；DSD 加 5G-A 输入探针（modem 无 NR-Advanced 上报，不伪造制式）。通话发布时默认打印 `PLJ110 CALL: voice data-plane` 分层状态（SpeechOn 未发：无 SPC/CCCI transport；AD50 仅 qualified pin 下构造不提交：无 voice IPI transport；Hostless 无 owner；Baseband Voice 无 PCM provider），USIP 描述子默认 bind（不映射）。qualified=1 与双向音频仍未真机验收。

## iOS 27 · 24A446（2026-12-15）

**蜂窝联网、VoLTE 和短信收发均未验收。** r93 反馈蜂窝数据不可用。r94 的 57 秒 USB 记录中，两卡短信服务均收到主机就绪确认，基带也接受了两卡的 IMS 激活重试，但没有看到拨号或发送短信的请求。IMS 注册快照的变化早于重试，不能把它算作重试成功建立语音服务的证据。

主机回归覆盖换卡后迟到的响应、队列满时的重试、通话方向映射和语音流失效。仍需在真机分别确认数据包往返、运营商 IMS 注册、双向通话音频和短信投递。见[本轮时序、剩余接口与离线测试](#radio-r94)。

<a id="cellular-24a446"></a>

### 24A446：区分联网资格、数据控制通道与真实承载

12-15 23:29 同一开机的 USB 和磁盘记录分别在
`.local/plj110/logs/plj110-20261215-232904-d2b173ea-usb.txt` 与
`.local/plj110/logs/plj110-20261215-232904-disk/la.logarchive`，均不入 Git。

- **观察**：CommCenter 的 `pp.mas` 报没有基带激活票据，`pp.mdl` 报没有缓存票据；
  23:29:51.209 的 Data Service 快照为 `fActivationEnabled=true`、
  `fTicketAvailableSink=false`、`fBasebandActivatedSink=true`。此快照在基带状态转为
  false（23:29:51.269）前，不可当作复位后的新快照。四条成对的 DSD `0x24` 响应在
  USB 和磁盘的相对偏差约 215–216 ms；按该对照，快照记录和 USB 复位请求近乎同刻，
  不据此判两者毫秒级顺序。
- **恢复后的激活证据**：23:29:51.933、51.984 的独立 `server.activation` 记录仍报
  `No ticket dictionary to extract URL`。23:31:18 的 `Unlocking postponement ticket`
  仅记录请求侧动作；没有票据可用或接受结果。CommCenter 捕获到 23:33:02，
  mobileactivationd 的最后记录到 23:30:01，不能用后段无记录推断没有再尝试。
  22:31、22:51、23:10 归档也各有一次找不到基带票据；22:51 和 23:10 的多次状态
  恢复仍见无票据字典。现有 BSP 兼容应答不是有效票据的确认，USB 开机初期
  `bbticket.der` 的 ENOENT 和 AP 启动票据不是同一验证机制。
- **观察**：23:29:51.316 基带状态转回 true。WDS 两卡的 context 0 均完成 BindMux 与
  IPv4/IPv6 首选族设置，SIM1 DSD 收到 5G SA，原始附着恢复，已有 Settings.1:0 的激活器。
  23:30:22.257 的 Internet.1 观察器仍报告 `kDataNotSupported{context is not assigned}`。
  USB 未见 Start，末次四路均未绑定，TX/RX 0，路由丢包 4。SIM2 早先的 Attach C8 拒绝
  不是 SIM1 拨号失败的证据。`not DDS` 表示客户端绑定不是默认卡切换；native DPMAIF
  不走 IPA 初始化，所以 `step 0` 本身也不是故障判据。
- **推断**：对照同构建 CommCenter 的 Internet 可用性检查，缺票据且激活检查开启可导致
  上述拒绝，即使有配置与 WDS 客户端。该提示不是运营商拒接，也不证明仅有这一个原因。
  先核实系统受支持的激活结果与新快照；不要伪造票据、改检查结果、重放真实请求或强制拨号。
  通道 INITIALIZED 不代表地址配置成功，仍需按第 5 节验证。

离线复核：把同次开机 `unifiedlog_iterator` 原始 JSONL（可仅保留 CommCenter 完整记录）
送至标准输入。解码器可能写 `issues.jsonl`，须在独立私有输出目录运行，不覆盖仓库文件。
示例为已解码的本地文件：

```sh
python3 -IB plj110/tools/ios27_cellular_report.py --usb "$USB_LOG" < "$CC_JSONL"
python3 -IB -m unittest discover -s plj110/tools -p 'test_ios27_cellular_report.py' -v
```

工具拒绝混合开机或进程，按 UTC 排序；仅输出固定字段、相对首条 CommCenter 记录的毫秒
和独立 USB 区间。最后一份完整快照与末次基带停用以后的观测分开；后者单独统计找不到
票据字典、票据未找到及实际可用性报告。CommCenter 整体和激活相关类别各有最后可见时刻，
不是连续捕获或完整成功/失败的保证。缺失字段为 `null` 而非 false。不得据此认定两路
时间自动对齐、系统已接受凭据或曾有联网成功。

## 历史基线 · iOS 16（2026-11-26）

- 历史 CELL131 / log 189 有两卡信号、5G 与 attach 证据，但 `CreateProfile27` 被 94 拒绝 142 次，
  没有 Start20/ACT201/GET205/EIF4302，PDP TX/RX=0。后续 RAM profile、ACT/队列修正没有新的
  蜂窝设备验收；不能把注册或 5G 图标写成联网成功。
- 当时的源码发布一次 **VOICE09**；**VOICE20** 带 SIM2 owner/transport/transaction retry fencing；
  **CallList46** 已启用并带 client deduplication、generation/epoch/revision 与真实 RAT gating。
  这些是主机编译/源码状态，不是可拨号或可通话验收。
- stock typed `ims::Call`/FSM/delegate owner、双向 voice PCM、AudioObject/IOProc 与 IMS SIP
  信令仍未接通。MD→DSP `3D00` 不是 AP↔DSP REG_DMA，不能据此声称语音传输。
- 短信 `0606` 只表示 modem 接受，不表示对端投递；生产 WMS tag→MIPC flag 为 `{2,1,3,4}`，
  `0608=0x210000` 可由 CPMS 或 CMGL 的失败确认产生，不能解释为空收件箱。
  真实失败入口仍待采证，详见 [v1 确认链与下一步](../../docs/telephony/sms-result-path.md)。
- 当时的候选、构建结果与待办见旧 NOTES（`git show 27ab81a0:NOTES.md`）（现 [`../../NOTES.md`](../../NOTES.md) 只保留当前交接）；`qcom/` 的 UniXNU 代码仅作为 portable 上游参考。

`qcom/` 引入 UniXNU/QcomBaseband（BSD-2-Clause，HoshinoYumeka / chiba233；上游提交见
`qcom/UPSTREAM.json`）。只使用 portable `baseband/`：AppleBaseband IOKit、QMUX/QRTR、
Sahara 兼容桥、PDP helper 与 VINYL Tape。Qualcomm IPA/GSI 不适用于 MT6993 的 DPMAIF。
未导入参考项目针对 iOS17 的 CommCenter/BBTicket 机器码修改；本项目保留原始 20H392 用户态。

## 历史 hs 候选（不是当前测试要求）

`plj110-rev252hs-md` 是历史候选：当时使用 34 MiB external pinned/immutable 固件包与插件 275，
boot.img 为 12,918,784 B；这些数字不描述当前主线。iOS 27 的插件 allowlist 在
`plj110/kernel/generated/plj110_render_external_manifest.h`（当前为插件 r2103，与旧线的 275/280 无关）；
固件与 root manifest 必须来自实际私有输入。历史 hn/hr 未上机，hm 不作为候选；旧日志不得拼接成 hs 的运行证据。

本设备不支持临时 `fastboot boot`。只有用户明确授权时才写 `boot_b`，由用户手动启动并提供
新日志。不得改 GPT、删除 Android、解除 root/插件/日志/固件专用文件的保护。构建成功后不额外
解包、重算 hash、反汇编或运行测试套件。

### 当时的重编命令（历史，勿直接复用）

- **不用再放固件或挂载目录**：独立 34 MiB pinned+immutable 固件文件已 stage；不重新 create/resume。
- 历史构建使用 external 固件与当时 allowlist；不得据此判断当前固件或插件已经 staging。
- 不 flash、不改 GPT、不删除 Android，不解除 root/插件/日志/固件专用文件的保护。
- 回退镜像：`plj110/out/plj110-rev252hl-md/boot.img`。hn/hr 为历史未上机候选；hm 不作为上机候选。
- 新日志另存为新的 `~/N.txt`；不要把 156/157 的缓存拼接成 hs 的运行证据。

iOS 16 `build.py all` 流程下直接重编（本机私有配置、固件/根盘 manifest 已准备时）：

```sh
python3 -I plj110/build/build.py all --name plj110-rev252hs-md \
  --boot-config .local/plj110/modem/boot-rev252hi-md.json \
  --boot-arg plj110_dpmaif=2 --boot-arg plj110_mipc=1
```

同名目录会覆盖：后续代码变更使用新的候选名。保留内置 20 MiB boot guard、原启动配置及 options。
构建完成不额外解包/hash/反汇编镜像、不运行额外测试套件。hs 构建输出 boot.img **12918784 B**，
日志 `plj110/out/plj110-rev252hs-md/build.log`；大小/编译成功不是设备启动结论。

## 链路和所有权

```text
Apple 原始用户态：ABM / CommCenter
       │ AppleBaseband、QMUX、QMI SDU
       ▼
qcom/baseband/coachz_baseband.cpp（单 QMI owner）
       │ QRTR：node 1，port 0x2000 + service
       ▼
PLJ110Baseband.cpp → PLJ110QMIAT.inc（32 个有界异步 job）
       │ submit / take / cancel，不直接写 CCIF
       ▼
plj110_modem_bridge.h → plj110_at_bridge.inc（16 槽邮箱）
       │ 唯一 MD owner；ttyC0 RX ch10 / TX ch12，queue5
       ▼
plj110_modem_s3.inc → CCCI/CCIF → 物理 MT6993 MD → SIM/网络
```

`plj110_bb=1` 在 launchd 之前准备 PDP helper，物理 HS2 后才启动完整桥。
桥启用时 `plj110_qmi_at` 默认 1，并统一使用串行 level3 初始化；ATE0、CMEE1、
SIM/注册 URC 设置、CFUN1 完成后才接 QMI job。设 `plj110_qmi_at=0` 可回到诊断/未支持响应，
不是另一条完整蜂窝实现。

AT 没有事务 ID：完整终止行才完成，不用 `+CME ERROR` 子串提前判定。
响应最多 2048 B；溢出后仍排空至 final，再返回 overflow；缺 final 或 TX 失败则隔离 ttyC0 到下一次 boot，
不拿迟到 OK 匹配新请求。已发请求被取消也必须排空；exception/offline 清理 active。
TX 可能等待 ring，必须在邮箱 mutex 外执行。物理监听在 `plj110_bb=1` 时持续运行，不再四分钟后退出。

QMI SDU 检查 flags、精确长度、TLV 边界及重复 tag，保存原 transaction/message ID。
client allocation 有 64 位 generation；queued/held 请求保存 generation，过期请求丢弃。
DEL_CLIENT callback 取消全部 job/订阅后才释放该 port，防迟到回复落到新 client。
AT 正文、SIM 标识、APN、APDU 和 ch10 包正文不写 USB/pstore；仅记录协议头和结果。

## 已编码的消息与限制（全部待 hn 实测）

| 服务 / 消息 | 实际读取链 | 不能声称的能力 |
| --- | --- | --- |
| UIM CardStatus `0x2f` | CPIN READY → CRSM GET RESPONSE EF_DIR → FCP → READ RECORD → BER AID | 不从 READY 编造 AID；未知 PIN/UPIN/personalization 保持未知 |
| UIM SlotStatus `0x47` | CPIN → READ BINARY EF_ICCID | 只支持主 SIM/card1；不冒充第二槽/eUICC/ATR |
| UIM ReadTransparent `0x20` / ReadRecord `0x21` | 校验 session/path/file/范围 → FCP → 实际读取 → 原 SW1/SW2 与数据 | 不支持写/PIN/PUK、任意 AID/APDU、未知路径、加密/indication-token、多记录扩展 |
| UIM RegisterEvents `0x2e` | 仅 card/slot mask bit0/4，后台真实快照；含其他 bit 的 mask 只记录所求 bit 后整笔拒绝 | refresh/应用/PIN/eSIM事件未实现；不能 ACK 它们 |
| NAS ServingSystem `0x24` | CREG/CEREG/C5GREG、CGATT、COPS | 注册/attach 不是 WDS 会话或 iOS 路由 |
| NAS SystemInfo `0x4d/0x4e` | 实际查询结果的 LTE/NR service-status/system-info TLV；CGATT=1 且 LTE/NR SA 注册、factory IMS config 已接受（services 含 Voice）时发 voice-support TLV `0x21=1`/`0x29=1`，否则 0 | 不伪造小区/TA/RSRP/SNR；voice-support 是 VoPS 支持而非 IMS 注册（CIREG 不作门控） |
| NAS SignalStrength `0x20` | 注册/制式查询 + CSQ → RSSI | 仅默认或零 mask；未知 99 / 额外指标请求失败 |
| NAS RegisterIndications `0x03` | 仅 serving/system 的后台快照 | SignalInfo、网络选择、band/reject/time 等未支持 |
| DMS `0x21/22/23/25/2d/3c/43` | CGMI/CGMM/CGMR/CGSN/CFUN/CRSM ICCID/CIMI | 无伪造 IMEI/IMSI；CFUN0/4 映射 LOW_POWER，不是 RESET |
| WDS `0x27/c7/29/2b` | 每槽 RAM-only 非持久 profile 创建、替换、删除、读取 | 不等于 MTK CID/连接；卡 epoch 隔离，索引同 boot 不复用 |
| WDS `0xa2/4d/20/21/22/2d` | mux/family 意图；MIPC OPEN/订阅 → CID 范围 → ACT → GET + EIF/IFUP → DPMAIF bind | 显式/非持久 profile/网络默认 APN、IPv4/no-auth；失败不生成 handle，不借用外部 context |
| WDA/DPM | 明确 NOT_SUPPORTED；PLJ110 native backend 不创建内部 IPA 配置 client | 不打开假 IPA endpoint，不套 Qualcomm QMAP 映射 |

UIM 读请求仅接受 empty-AID primaryGW 的 current USIM（`3F007FFF`），或 card1 的 MF
`3F00` 下 EF_ICCID/EF_DIR。QMI 路径里的 uint16-LE 文件 ID 转为大写 hex，不能把任意输入插进 AT 字符串。
先读实际 FCP 验证 file ID、结构、大小/record 数，再验证范围与精确返回长度；无法解码明确失败。
CRSM 的扩展行为、FCP 返回格式和 DMS 扩展 AT 命令**尚未在 hn 实测**，不能用源码代替运行证据。

CardStatus 中 unknown PIN state 为 `NOT_INITIALIZED=0`，其固定 retry 字段不可用，**不代表真实剩余零次**；
没有声称 PIN disabled/verified，也没有推断真实 retry budget。完整 PIN/ACL 能力仍待原生 MD 真实接口。
显式 `+CME ERROR: 10` 可以报告卡不存在；其他错误/锁卡不猜成不存在。
文件属性 `0x24` 的 ACL 转译、非 provisioning AID 路由、SIM2 和其他控制操作仍返回未支持。

### UIM 补全分类（2026-11-27 离线复核）

按证据分三类，宁缺毋滥：不伪造 PIN 验证状态，不 ACK 未真正处理的事件。

**A 已实现（有标准/样本证据）**
- 文件属性 `0x24` 的紧凑 ACL 转译：FCP 带 ETSI TS 102 221 紧凑安全属性（tag `0x8C`）且全部条件可无歧义判定时，按卡面结果回答五项访问条件——AM bit 未置位的操作按标准缺省为 NEVer，SC=`0x00` 为 ALWays（QMI logic/mask 编码依 libqmi）。主机测试 `test_uim_acl.py` 用标准 9.2.1 的两个示例（`03/00/00`、`01/00`）及 EF_DIR 的 ADM 示例校验：含密钥引用的 SC（如 `0x90`，其 key reference 仅隐含）、专有 AM、残缺规则、单独的 DEACTIVATE/ACTIVATE bit 一律不转译，整笔退回原桥接许可回退值（read ALWAYS、其余 NEVER），并在日志注明 form 与采用来源。

**B 只读/观察（不改变对外语义）**
- FCP 扫描记录安全属性形式（`0x8B` referenced / `0x8C` compact / `0xAB` expanded / 无）到 job 状态；`0x24` 每次回答（限频）打印 file、form 与转译/回退来源，为 A 类扩展攒真实样本。
- RegisterEvents `0x2e` 含未支持 bit 时，限频打印所求 mask 与未支持 bit 后仍整笔拒绝；不部分 ACK，不生成任何事件。

**C 保持未支持（证据不足，写明缺口）**
- referenced（`0x8B`）/expanded（`0xAB`）ACL 转译：密钥引用在 ARR 文件内，本路径不读 ARR；缺本卡 ARR 内容与逐文件引用解析证据前不转译。
- refresh/应用/PIN/eSIM 事件（`0x2e` 其余 bit、`0x2a` Refresh 语义）：桥没有真实事件源（MD 侧 refresh 指示未接线），ACK 即伪造，保持拒绝/仅确认无事件。
- PIN/PUK 验证、改 PIN、PIN 状态与 retry budget：CPIN 只给 READY/PIN/PUK/其他四类，固定 retry 字段不可用；没有原生 MD PIN 接口证据前不实现、不声称 disabled/verified。
- 非 provisioning AID 路由与任意逻辑通道：读路径只接受 empty-AID 的 primary/secondary GW 与 card1/card2 MF 路由；任意 AID 属安全域扩展，缺 CommCenter 实际请求样本与 MD 通道证据。
- SIM2 的 UIM 控制类操作（PIN 类、写类、事件类）：SIM2 读与双卡 CardStatus 已有真实链；控制类与 PIN 类同样缺 MD 接口证据，与 SIM1 一并保持未支持，不因读通而推定。

总 job deadline 180 s，单次 AT 10 s；队列/邮箱满返回资源错误，离线/超时明确失败，不盲目重试。
订阅以真实查询快照发送，不宣称立即 URC 驱动：同 client 周期至少 10 s，前台忙时延迟。

## 完整 Apple 固件：现在是 external + hardlink，不是旧挂载路线

输入为原始 iPhone X / D22AP、iOS **16.7.16 / 20H392** 的 Mav17 bbfw，Apple 数据不入 git。
`baseband_firmware.py --storage external` 生成独立压缩 pack/描述，不把 34 MiB pack 塞 boot。
实际固件 extent、inode、pinned/immutable、payload 大小/hash 来自私有 manifest，不能编造 DMA/磁盘地址。
首次 provisioning 的工具、失败恢复/旧 reservation 特例见 `plj110/BUILD.md` 和旧 NOTES（`git show 27ab81a0:NOTES.md`）；
**已经 stage 的设备不执行首次创建步骤。**

PID1、native writable PLJ110 root、`plj110_bb=1` 条件下：

1. 从独立受保护 extent 只读取包，验证整包和全部解压成员摘要。
2. 在两处真实固件路径优先保留现有匹配文件，缺失时只写一份。
3. 第二路径 hardlink 并核对，避免把约 57 MiB qdsp 再复制一份。
4. 不覆盖不同文件/符号链接，不覆盖 cryptex/dyld 目录，**不挂载固件目录**。

路径：

- `/usr/standalone/firmware/Baseband/Mav17`
- `/private/preboot/<BOOT_MANIFEST_HASH>/usr/local/standalone/firmware/Baseband/Mav17`

当前包是 **11 文件**，不是旧 README 的 12 文件/空 Options.plist/eq bindfs 方案。
157 已观察 `files 11 ... written 1 linked 1 same 20 external 1 complete 1 result errno=0`，qdsp stat/open 成功；
Sahara `finished`、QMUX1/2 打开、reset=0。Sahara 是 Apple 用户态的兼容交换，**不把 Apple 固件下载进物理 MTK MD**。
`plj110_bb_firmware=0` 禁用安装；`plj110_bb_logging=0` 禁用 create-if-missing 私有 logd options。
这两者不生成 Apple ticket，也不能证明真实蜂窝已激活。

## 后续完整流程与每一步的成功门

以下明确区分已有实现与待写的硬件驱动，不能跳过中间门直接“全成功”。

### 1. hn 的真实控制面闭环

先看新日志中的 hn marker、完整 11 文件、qdsp、Sahara/QMUX；再确认一个 UIM 请求：
同 txn/id 进入 PLJ110 → MD 返回完整 final → `PLJ110 QMI AT: response ... result 0 error 0 (real AT)` →
CommCenter 接受 card/slot/file 数据。随后验证 NAS 注册/信号和 DMS 查询。
只看到日志上的 CPIN READY，或只看到本地 activation 注册响应，都不算完成。

### 2. 补齐真实 SIM 会话/PIN/ACL 与变化通知

根据 hn 实际请求和 MD 响应确认 CRSM/FCP 形状，再接非 provisioning 的真实 AID 选择、
slot 映射、文件安全属性和 PIN 状态/重试预算。需要相应的真实 MD 能力，不能猜默认 AID、PIN2 或 retry。
锁卡/PIN/PUK 写入单独确认后再实现/验证；SIM2 不能转到 SIM1。
卡插拔/失效时清身份、应用/文件缓存及旧订阅状态，通知不带旧卡数据。

### 3. MT6993 DPMAIF v3 原生 packet backend（已编码/编译，未硬件验证）

`PLJ110DPMAIF.inc` 使用实际 MT6993 DT/OPPO v3 契约，不使用 IPA/GSI/t7xx 的地址和端点。
`plj110_dpmaif=0` 默认关，`=1` 只读探针/私有 DMA 分配，hs 显式 `=2` 主动初始化。
等真实 MD/AT owner online 后使能时钟、执行 bounded SRAM init，配置 TX DRB/BAT/fragment/双 PIT，
关闭 aggregation；每阶段读回通过才 ready。失败隔离并保留全部可能在飞 DMA，不 reset/assert/free。
私有物理连续 DMA 实际分配并验证范围/对齐，不能拿 DT 的动态 reservation 编造地址。

TX/RX 在单 bridge owner 内处理 MMIO、cache/barrier、描述符发布/回收；网络线程只复制到 mailbox。
TX 接 DRB 完成索引，RX 按 PIT sequence/h_bid/channel/header_offset 重组并归还 BAT credit；
完整 cache line 消费后毒化并返 PIT credit，避免 8-bit sequence 回绕读到上一圈。
仅支持单 normal+fragments 的非聚合 RX；不声称完整 LRO/GRO 或 RX1 已成功收发。

运行成功门依次为：阶段读回通过 → ready → WDS 真实 ccmni/MTU bind → 实际 TX 完成/RX 包。
逻辑 bind 或编译通过都不是 DMA 可达/收发证据。route epoch 和 MTU 双向检查；
**同 boot 每个 channel 只 bind 一次**，停拨后 MD 复用旧 channel 会被拒绝并清理，防止迟到旧 RX 跨 bearer。

### 4. MIPC IPv4 WDS 真实会话（已编码/编译，未拨号验证）

定点只读取证证明 Android 的 `mtkfusionrild` 实际加载 `libmtkmipc-ril.so`/`libmipc.so`，
并打开 **ttyCMIPC1**：queue5、CCCI RX216/TX217。不能用未加载的 AT RIL 后端或 MIPC0 默认名替代。
MIPC 使用 16 B header、8 B padded TLV；实际库的部分 tag 已不同于旧头文件。

1. `OPEN301`（SIM mask ff，version2/USIR）→实际 `302` version 回读。
2. `REGISTER_IND307` 分别订阅 DEACT4202 和 EIF4302，等待各自真实 `308` result0；之前不拨号。
3. `CreateProfile27` 接受原生空 profile（Type0/1、Persistence0），返回实际分配的 type/index；
   `ResetAndModifyProfileSettings c7` 原子替换 RAM 配置，`29/2b` 删除/读取同槽对象。
   配置对象不是 modem CID，不假成功持久写入；未知选项只存储，Start 不支持就拒绝。
   Start20（含原生 V2）校验显式/31引用的3GPP profile APN、IPv4、no-auth、DPMAIF ready；32仅验证
   配套3GPP2引用，不替代3GPP Internet。`GET_PDP_CID219/21a` 获取真实 CID 范围。
4. `ACT201/202` 明确 IPv4/no-auth、`8106/8107`各len1/value00、`NOT_REUSE=2`、fallback0；**这些不保证fresh CID**，MD usr/CID所有权仍待资格化；ID100 是 call ID，IF125 是独立 ccmni 索引，
   ACT12a 是 transIntfId，**不是 netmask，也不使用 CID-1 映射**。
5. `GET_CALL205/206` 再核对同 CID/interface/IPv4/MTU；同时等待本次 ACT 后真实 `EIF4302/IFUP` 的
   transIntfId/IPv4/MTU 一致。只有这些通过且 `plj110d_bind` 成功才生成自有 handle/connected。
6. Settings 只返回实际 IPv4、DNS、MTU、family/APN；未知 gateway/netmask/IPv6prefix 不制造。
7. Stop 只接受该 client/generation 的自有 handle，先关 route，再 `DEACT203/204` 等真实确认；
   后台 GET 在飞时先排空再 deact。MD DEACT IND 和接口变化关闭 route；每 10 s 后台 GET 回读。

`NetAgentService::configureNetworkInterface` 的 IFUP 路径是本地 netdev/ioctl/address/回调，
EIPPORT 命令用于其他资源，未凭名字添加未知 MD 通知。当前仅接实际 EIF/IFUP 并建立本地 raw-IP route。
超时/DEL_CLIENT 不丢已发 token；当前代码把迟到 ACT 成功转清理、不迟到回复 host success。
但`owned`只是现有本地状态，不是独立MD所有权证明；下述usr/CID边界解决前不据此构建新boot候选。
partial-success/fallback cause 也清理，不冒充完整 IPv4；不明 framing/CNF 保留所有权隔离到下次 boot。
本节 profile 路径内：IPv6/SLAAC、持久/原 modem profile、auth、默认 APN 发现、autoconnect、语音/IMS 未实现；
非 Internet APN mask、未映射 profile/Start 扩展选项明确失败。此句只描述本节的原生 profile/Start20 路径
（Start20 只校验 IPv4、ACT 明确 IPv4/no-auth、Settings 不返回 IPv6 前缀），不描述 CommCenter 实际使用的
WDS 仿真路径：后者（`PLJ110WDS.inc` 的 lease/bearer）ACT 用 PDP 3（v4v6），448 已实测同一 SIM1 PDP 上
IPv4/IPv6 双 client lease 与 `0x2d` 的 IPv6 runtime settings（`plj110wr_serialize_ipv6`），发布侧还有
SLAAC 归一（`plj110w_v6_slaac`：全球地址由 host 按 RA 自行组装，桥不把 prefix::IID 误判为地址变化）。
profile 路径整体尚未硬件验证，不在此凭空补 v6；其 IPv6 化须等该路径先在实机走通 IPv4 闭环后再按
真实 ACT/GET_CALL 形状扩展。RAM profile/Start20 新接线
仅完成源码与编译，真实 profile→ACT→IP 收发和默认数据卡切换仍须实机日志确认。

#### 20H392 QoS / PCO / Start V2 核对（静态证据，不是拨号成功）

原生 `StartNetworkIfaceV2::Request` 在 `1f1a8ab18` 构造的消息号仍为 **20**。
`1f1a8ba3c` 的 **d0 是 `getTLV<HandOverIPv6Prefix>` 标签**，不是第二种 Start 消息号；
适配层已删除旧 d0 消息别名。不同消息的同号 TLV 不能混用：profile36 是 emergency，Start36 是 handover。

| 消息 / TLV | 原生宽度、触发及含义 | 当前 MTK 映射 / 边界 |
|---|---|---|
| Start31 / 32 | 各 u8，3GPP / 3GPP2 profile index | 每 SIM QMI RAM 引用，非 MTK CID；只用3GPP APN拨号 |
| Start35 CallType | u8；扩展入口总是添加；`1f1a8beb0` 的 block 写1=Embedded NAI、0=Tethering NAI | 接受1，作为普通 embedded 呼叫选择元数据；不改已有 ACT201 Internet APN/no-auth。0不支持；不是 IMS/emergency 标记 |
| Start3e / profiledd | u64 APN type mask | 仅 Internet1；MTK ACT201 的102是 **u32**，经 `getMipcApnTypeId(0)` 也为1；其余 mask 不原样截断/照搬 |
| profile29 QoS/SigInd | **34 B**：traffic class u8、多个 LE u32/u8 QoS 字段、末尾 signaling u8；新wrapper填 traffic3、priority1、signaling1，其余初始0；既有wrapper保留其他字段 | 不是 bool，也不是 IMS APN 身份。须 APN observer 的 `isImsSupported` 谓词、set3GPPParameters 扩展 bool、carrier `SupportsIMSSignalingIndication=true` 都满足；carrier 缺键默认 false，届时不添加29，不是零QoS。c7逐字段校验；任何present29（含全零）在Start明确unsupported，未绑定真实before-ACT设置事务 |
| profile1f / 36 | 各u8，PCSCF address via PCO / emergency support | 仅尺寸正确的0；非零不转普通 Internet |
| profile37 / 38 / 39 | OperatorReservedPcoId u16 / MCC u16 / MNC u16+u8；37须 context 提供非零ID；38/39来自 `PcoOptions` | 是协议配置，不是可忽略 RAM 注释；未证明 MTK 下发映射，仍拒绝 |
| profile47 PcoContainerIds | 固定 **20 B**，10个u16槽；容器列表非空且 PcoMcc/PcoMnc 均非零才追加38/39/47，超过10个截到10个 | 不把整个 QMI TLV 塞进 MTK profile-v2；未知映射仍拒绝 |
| Startc2 IDataCall | u8=1；handover 参数及 context 条件成立才添加，非普通 Start 无条件项 | 不等价 Internet type；尚无可信 MTK 对应，不放行 |
| Start36 / 3f / d0 | HandOverContext 固定21 B / ExtendedHandoffContext 变长（16 B头、长度前缀字符串列表及尾u8）/ IPv6Prefix 固定17 B（IPv6地址16 B+prefix u8）；只在相关 handover 条件成立时出现 | 需要旧会话地址、PDU session等真实状态；当前 IPv4-only dialler不支持，不能当默认0略过 |

MT6993 **已加载的** `libmtkmipc-ril.so` 中，`fillMipcApnItem@2c94c0` 填的是 **0x11c B**
`mipc_apn_profile_v2_struct4`（其中 APN/username/password 为定长数组、APN type为u32、protocol/auth为u8）。
其实际 callers 是 `onAttachApnChanged@2b5230` 和 `requestSyncApnTable@2c7f70`，后者发送 **APN113**
及 `8101` profile数组；**不是 ACT201 的 builder**。当前未在该结构的已写字段或
`requestSetupDataCall@2b6af0` 的 ACT builder 中确认上述 requested QoS / operator PCO 下发字段。
`updateEpsQos@2ccea0` 是发送 **221/GetQoS**、读回网络已分配 QoS；不能把它当作设置请求 QoS。
`onPcoInfoNotify@2a4910` 是读取 PCO count/内容的 indication 路径，也不证明 operator/container 请求已发出。

`PLJ110WDSOptions.inc` 提供值类型选项契约：29按packed offset逐字段读取，37/38各u16、
39为u16+u8、47为10个u16、4e为u8；保存presence，拒绝已知选项重复或长度错误。
c7先解析再原子替换RAM；Start重新解析并生成具名计划，不在异步调用里持有profile指针。
缺少这些选项时原普通Internet路径不变。present29全零也不是缺省不请求：
P77 `tcm_l4ctcm_set_eqos_info_req_hdlr@912c0eca` 在requested模式设置is_cgqreq、
清/填QoS并覆盖FIC+36c；不能以“值均零”为由静默略过setter。

fresh限定的`plj110o_encode_cgeqreq_candidate`只格式化候选SYS_AT3/TLV8100字符串，**不发送**：
Interactive3→AT2→MD encoded3、priority1，其他rate/SDU/delay数值零；所有参数显式，
避免MD缓存的omitted-field继承。真实ROM的`+CGEQREQ`表项92987910选择
`atp_d2at_cgeqreq_hdlr@9142ab7a`，发b116；D2表928b37e4再选
`cgeqreq_req_hdlr@90a88fee`。不是只凭DDM wrapper名字认定实际AT入口。
候选仍待相同AT/D2CID→PSCID的before-ACT归属、setup/confirm与失败归还绑定；
普通ACT201目前不携带这个选项请求，格式化成功不表示设置/无线成功。
非fresh QoS的物理单位/范围、37/38/39/47/4e转换继续unsupported，
**SET_PCO101/u32是optional APNindex，不是QMI37/u16 operator container ID**。

**默认值与查询路径不能混为一谈：**

- QoS 在 `1f1a7d440` 传入 **`kCFBooleanFalse`**，经 QMI driver → BBDataContextHelper 的
  `1002988c0` → CarrierSettings scoped key-with-default → `100534f80` 查询。
  对已存在的非字典值直接采用（显式 false 也不被默认 true 覆盖）；字典或缺键才进入
  country／Default fallback。`100b58cac` 以低优先级字典为基底、上层值覆盖同名项，
  仅两个字典递归合并，数组整体替换；上层 **`_Exclude`** 数组会删除结果中的指定键。
  该函数证明查询时的合并规则，不证明现场 carrier/override/preferences 已加载成什么值。
- PCO 的 `1f1a7db74` 调用 CarrierSettings **另一槽 `+58`**，经 `100536898` →
  `100535414/1000e1cac` 的 hierarchy 查询。它不经过上述 key-with-default 的 country／Default
  fallback；不能把 QoS 的合并路径直接套到 PCO。ContainerIds 缺键取空，PcoMcc/PcoMnc
  缺键或无法取数取0，且 `1f1a7de7c..de8c` 同时检查两者非零与列表非空。
- profile37 的 OperatorReservedPcoId 是另一来源：APN configuration 中 **`PcoContainerId`**
  经 `100a62060..620a8` 解析为 u16，缺键/非数值默认0；context getter `1003cb4d0` 返回此值。
  不等同 `PcoOptions/ContainerIds`，不能只检查后者便宣称所有 PCO 参数都不会出现。

本地官方 CBN54.1.0 carrier/D22 override，以及旧20H392 Default/Unknown/CMCC carrier 与 CMCC D22
override，定点递归读取均未见以上 capability、PcoOptions、PcoContainerId。旧根盘快照不是189现场
preferences；country domain、配置装载合并与实际 c7 参数仍须现场证据。若实机有非零29或37/38/39/47，
仍明确拒绝，不能绕过。拒绝日志只打印 tag/长度，不打印 APN、地址或认证内容。

**ACT201 两个差异参数（均为 u8，不是 QoS/PCO 字段）：**

| TLV | 已加载 RIL 普通分支 | 当前适配层 | 含义与修复边界 |
|---|---|---|---|
| 108 `IPV4V6_FALLBACK` | `2b8764..876c` 写 **0x7f** | **0=DISABLE** | 原始MDDB enum已绑定0/DISABLE、1/IPV4_FIRST、2/IPV6_FIRST、7f/MAX；receiver的u8转内部0/2/3或INT_MAX。7f继承每SIM策略，不是无条件IPv4-first；EGFB可覆盖、旧省参缓存还会清request+a4。最终family/partial结果未证明 |
| 10a `REUSE_FLAG` | 普通分支 `2b8830..8840` 写 **0=DEFAULT**；APN type2/100 特殊分支写3 | **2=NOT_REUSE** | 0允许默认复用，3为特殊REUSE_ONLY；**2既不能排除原省参缓存复用，也不保证补齐参数后fresh**。当前代码按fresh管理返回CID，但该假设尚不成立；须先补所有权资格，不能直接改0或据ACT成功自动DEACT |

以上差分不是189失败原因的实跑证据：189没有 Start20/ACT201。当前保持 fallback0、NOT_REUSE2，
也不增加未知 QoS/PCO TLV。要改复用必须先有实际 existing-call 身份、所有权和 GET/EIF 资格，
避免清理非本次创建的 PDN；fallback哨兵策略已静态定界，修改前仍须确认当前每SIM值及对应 family/partial-success处理。

**MD消费端补充（静态，不替代实跑）**：原始`modem_a.img`内置`md1_dbginfo`解出146850条
符号，版本为`MOLY.NR17.R2.MP2.TC16.PR3.SP.V2.P77`。`mipc_data_act_call_req`→
`l5mipc_ilm_send`→L5UPDN消费链已定位；两处fallback映射表均为`[0,2,3]`。
10a的u8值0..3保存在请求`+a0`；L5UPDN对3与APN type2/100有明确existing-call复用分支。
修补前builder缺8106/8107，使MD保持request+98=0，走APN缓存匹配；匹配后覆盖
protocol/auth/credentials及fallback，再按APN查旧call。`913d5b54..5b6e`可进入
`reuse_data_call_info`，**该路径不检查+a0，旧CID可作为普通ACT result0返回**。
正常DEACT只保护其他usr引用，却会把本usr引用整字节清零；MD usr是固定IO身份，
OPEN名字不产生每次ACT的独立身份。因此不把ACT/GET/EIF或NOT_REUSE2当作fresh所有权证明，
也不把正常DEACT说成必然摧毁所有其他usr的PDN。
AT EGFB→ILM daa6→`l5updn_set_egfb_req`已证实可更新相同每SIM+12f9，且更新先于AT确认；
最终现场值与family仍未知。CarrierSettings装载已追到`100535418`按domain/filename缓存，
`1005388f0`→`100611f84`通过FileSystemInterface读取并转换字典；同文件名可跳过重载，
读取失败仅在RadioPersonality为1时尝试MobileHelper。189有效配置仍未知。
证据与只读重放入口：`.local/plj110/work/cell189-md-consumer-20261110/{findings.json,md-dis.py,replay.sh}`；
该前次里程碑未改下发字段、未构建镜像或采集新runtime。
并行新增证据及主agent独立审核在
`.local/plj110/work/cell189-parallel-{fallback,reuse,carrier,mapping,explicit-params,review}-20261110/`；
三个worker已交回结果，主agent独立重读关键块；新增结论如下，均不据静态分支宣称189已执行。

**显式no-auth修正（95249a1，仅源码/单对象编译）**：已加载普通RIL在`2b8740/8750`
发送8106/8107；NULL credential由copyString归一化empty-NUL，addMipcTlvStr使用strlen+1。
因此当前builder补两项**len1/value00**，令MD presence guard的request+98=1，无需109。
保持1050/1080/10a2、不改APN或ownership/清理/拒绝门。空APN仍101=1B00，但从省参缓存
转fullparams是有意语义变化，不保证网络结果等价或network-default成功。fullparams还可能
被profile/config精确匹配guard回raw result0x140004；同APN同creator usr、当前nonURSP回0x16d7，
不增/清旧refs；不同creator usr且IPv4协议兼容仍可能reuse，creator检查不是当前usr引用检查。
隔离deecd25+本文件修正仅编译PLJ110Baseband.cpp.o，result True/exit0/32 warnings；无新boot。

**requested PCO/QoS设置面（不是已完成QMI映射）**：保存P77中SET_PCO23b→receiver→
ILMda8f→setter913dd398真正改每SIM context+828的APN缓存，dadc/23c回result0；内部IMS
builder911e6a8e真实发送。100=APN、101=u32/defaultFFFFFFFF（语义未明）、8102=88B entry数组；
ACT913d5fc2..603e将同缓存entry转39B D2CM结构，含4B hex-string ID、31B content及flags，
不是QMI47/20B直接复制。CGEQREQ→L4C requested selector0→ILMbce→TCM更新requested R99
QoS、编码/转换后写FIC+36c/32B、cnf755成功；不是QMI29/34B raw copy。仍缺QMI29/37/38/39/47
转换及最终无线PCO encoder闭环，MD默认另有SBP33/TD-SCDMA条件，**非零未知继续拒绝**。

**carrier文件来源（接口静态绑定已闭合，现场仍待确认）**：kMatchBundle响应kCarrierFilePathName→
MatchedBundle+b0/map node+d8→perSIM Carrier1/2 domain→CarrierSettings+38 reload；
kPrefFile另存+c0。原carrier.plist路径可由kOverlayBundle响应替换；设备overlay链按
RadioPersonality hardware config找文件→base/device递归merge→写生成路径；overlay+c8
等于嵌入结构+40的filename+88，10052539c..3a4→100633454复制回reply、编码新filename。
Server ctor100df35a4将sret设为this+50，Factory+20（具体vtable1015bd378）调用1009ae04c→
100516d80→100516e90，构造Manager并安装vtable101572ff0；handler读Server+50后调用+58，
确为100520ce0 Device Overlay。主agent独立重放该绑定；具体匹配/文件顺序/MVNO overlay
仍未全证，不能称189已加载D22特定override。仍须有效perSIM filename/preferences及实际c7/Start证据。

**全链路候选当前验收边界**：RX216/TX217→session26→UART42→MIPC usr1静态链已追到，
但secondary duplicate ACT分支913d789a取旧node creatorusr、写temp request+150，
reuse_data_call_info在913d4ee6..4efc按该usr增加引用；不能将ACT0一概认作本次usr1贡献。
因此ownership候选暂不采纳，normal203不是单操作减引用，也不夸大成必然摧毁foreign PDN。
单boot transport资格候选的两个真实单位编译通过，但generic201/203封门必须与已验收typed WDS
原子整合，尚未合入。DPMAIF目前used_channel同boot不重用，重连/切卡返回的release/drain屏障
仍待实现。unbind现会在关闭admission的同一lock内退休该mux未发布DMA的TX mailbox条目，
即使DRB环满也不等tx_poll释放；其它mux FIFO保留，已发布DMA/completion不动。
这只解决AP队列退休，不能授予MD release/RX drain/channel复用资格。

PDPType3的原生forceDual路径是明确要求modem IPv4v6，并非“dual-capable” metadata；
各family客户端4d=4/6只选择报告family，不允许请求前降成ACT IPv4。
ACT103/u8的RIL/MD/D2CM协议3转换静态链已追通，但dual/partial-family settings与SLAAC
仍缺闭环；typed候选尚未主线整合，当前主线PDP3→固定ACT1仍是未解决的下发缺口。
QoS/PCO非零、AlwaysOnPdu4e也仍须真实无线消费者和请求转换，不算联网完成。

**2026-11-11合并与生命周期审核补充**：Device Overlay的matcher/逐文件merge实际来自
CarrierBundleUtilities。model token精确匹配、同score unique insert保留先遇文件；目录数组
经push_front反转，匹配输出再降score，逐文件后项覆盖叶值，不能称高score最终优先或字母排序。
其local merger `1ef8312c8` 没有 `_Exclude` 指令处理；生成device字典再经
`1005250c8..d4` 的base/device **CC `100b58cac`** 合并，后者才处理 `_Exclude`。
二者都有dict递归/array整体替换，但不能混用特殊规则；MVNO和189有效文件仍未确认。

PCO已从TCM PIC追到生成与SIB/PAM输入：PIC79只贡献IPv4 DNS仲裁默认，最终仲裁0xa才生成
IDd/len0；SAT长报文分支会清PCOcount和AlwaysOnpresent。VGSM/smic EPCO生成已追到80头、
ID大端/u8len/content及MCD25e5的present/len/content输入；global optionalIE mask还可删除。
MCD25e5原始bytecode及IF/MAXBYTES已核到IEI7b＋大端16bit长度＋smic内容的静态格式。
普通路径另已核到TCM1da4→PAM成功handler→同localpara/peer relay→VGSMc6c0实际handler，
后者读取原84/count、86/entries进入同一EPCO serializer；不是仅有SAT/publicAPI调用线索。
四张原ROM BRSC表由主agent独立重取核对。PAM/VGSM的PSI、procedure、ACL、backoff、
emergency等门及optionalIE删除仍生效；实际pack输出、MIPC ACT到具体TCM事件、QMI选项转换
和网络接受仍未闭合，不提供Options encoder，不拿中间生成/relay成功冒充真实下发。

WDS正常状态机另冻结36条转移/11项发现：解绑前last_call快照及解绑后completion计数抑制
仍漏最终统计，204/4202也不能代替TX quiescent或RX/channel release，DDS只查b.used不够。
被拒owner候选未发布两个sameCID LIVE holder；已确认的无限Stop路径是另一uncertain操作
永久挡全局mutation guard，不把它描述成两个已发布holder的实跑死锁。
独立持续资格候选新增transport birth/card/DDS/client双门，完整patch及源文件与单位编译产物
对应关系已审（exit0/33 warnings）：DDS/client失格关闭数据成功但仍消费原bearer token，
MD/card失配锁context_lost，late CNF不能恢复旧资格或触发旧203。只接受隔离门设计，
**未合入、generic201/203仍封，claim不是lease、ACT0/owned仍未资格化**。
握手init_poll在hold/offline时早退、不再take已超时token的旧缺口仍待独立drain-only处理；
退休账本同时须区分TXfinal、已交付RX byte cutoff与仍可能增长的RXdrop，不能据TX排空清channel。
新的AP账本隔离候选已审三文件patch及最终单对象编译（exit0/32 warnings）：immutable TX lifetime、
4格独立WDS退休表及20格永久channel RX ledger保持晚完成归属，204/4202/DEL不抹已发布账。
unbound TX拒绝只计global；TXfinish只释放AP占位，不清channel、不提供MD/RX release。
RX bytes仅DPMAIF交void receiver计数，不能代表ifnet_input接受；本候选仍未合主线。
IPv6另核到DataContextInterface virtual-base/thunk实际偏移及保留x1的driver+128调用，
但ActivatorModel的实际对象producer、driver factory绑定和DAD/settings资格尚未闭合。
**2026-11-11 main更新**：握手/WDS/DDS先锁期限再消费原token，hold/offline仍drain；
Start/Stop host预算独立于控制token，publication入口自守。不以晚CNF恢复过期host reply。
native receiver带原route epoch并返回实际`ifnet_input`错误，RX packets/bytes仅return0后记账；
KPI接受不代表IP/应用成功。XNU input错误已消费mbuf，helper不再次free。
注意实际main仍允许generic201/203且ACT0仍置owned；上段“仍封”只指冻结候选，
MD usr-slot/secondary引用未资格化，不能说main已有正lease。新代码尚无整包/上机结果。

当前证据/候选在 `.local/plj110/work/cell-chain-review-20261111/`、
`cell-chain-protocol-20261110/`、`cell-chain-modem-options-20261110/`、
`cell-chain-state-review-20261110/`；最终验收仍以下节真实联网/重连/双卡为准。

**暗屏诊断负载（2026-11-26，源码/单对象编译）**：RRC CSCON 4409/physical-channel 4419
注册及持有承载期间的 3 秒 `1151/04c7` 查询只用于诊断，不参与 WDS 准入；现默认关闭，
仅 `plj110_cell_diag=1` 启用。正常 ACT 后查询、EIF 与统计路径不变。尚无设备温度/功耗对比，
不能据此声称降温幅度。WDS `site … why heartbeat` 是 `plj110w_probe()` 的状态日志限频，
不是 RRC 查询；历史 430 中未见 RRC 诊断命令/注册日志。

PLJ110 的 native DPMAIF PDP 对 `SIOCGIFMEDIA64`（`0xc02c6938`）仍返回
`EOPNOTSUPP`，不写输出、不宣称链路 ACTIVE。该查询的日志跨 PDP unit 聚合，
只打印前四次和之后的 2 的幂次；其他 ioctl 处理不变。该修复减少诊断打印，
不减少请求本身；未知请求进程，未做暗屏功耗 A/B。

### 4.1 24A446 蜂窝链路边界（r92 日志，离线回归）

`PLJ110WDS.inc` 的普通 ACT 不指定 host IF_ID。IFUP 可以先于 ACT 确认到达，但只按上报的
SIM、卡代次、完整 trans_id 和接口原位保存，不能用 trans_id 的百位组改写其他接口的
IFUP、IFDOWN 或 MTU。发布仍要求本次 ACT 之后的 IFUP 与对应 GET 一致。
`python3 -IB plj110/baseband/test_wds_interface_owner.py -v` 用合成输入执行实际事件处理、
GET 匹配和发布函数；外部路由、设备和时钟是替身，不代表真机连通。

`python3 -IB plj110/tools/ios27_boot_report.py <USB日志>` 的 `cellular` 字段把 PBL、数据端口、
收到的 WDS Start 日志行数和 RX 分开。计数快照不跨启动累加；缺失快照为 null。
r90–r92 末次快照均为 PBL 打开 16 次、桥内复位请求 15 次、数据端口 step 0、
端点与激活 0，未见 WDS Start。EIF 事件和默认卡确认均不等于已建会话。
本次接口归属修复位于握手之后，不能据此认定解决了更早的端口停滞。

### 5. iOS 网络最终验证

源码已有 raw-IP send/receiver 和经 WDS 证据门控制的 route；仍需实机验证 Apple traffic gate 与 PDP unit/family。
确认 iOS 接口有实际地址、路由/DNS，TX/RX 不再为零；通过该蜂窝路径验证收发、断线重连、IPv4/IPv6。
四个 PDP helper 接口存在或 `data port step3` 只是初始化尝试结束，不是通网证据。

### 6. 语音、短信和 IMS/音频

当前已有 VOICE09、带 owner/retry fencing 的 VOICE20、CallList46、CallList 去重与 RAT gating，
以及 RawSend20/MT 8601/8603/WMS37 的短信控制面。它们不等于 stock 电话或 Messages 已可用：

- MIPC OPEN 后逐 SIM 尝试订阅 `4a01` 并读取一次 `0a04/0a05`，即使 CommCenter
  未请求 IMSA 也能记录注册快照。有效的 `4a01` 会使在途旧快照失效。运营商 IMS
  配置、PDN 建立和 SIP REGISTER 仍待闭合。启动快照读超时或掉线后释放只读 token，
  不重发，迟到的结果无法更新状态。
- SIM2 拨出失败由完整、归属明确的 ECPI133 驱动 END。对于有非正常原因码的终态，
  桥可发空载 `090f` 并记录同 SIM 的 `0910` 数值。该响应没有通话 ID，仅用于同卡诊断。
  等待 10 秒超时后释放 token。
- `plj110_call_sip_diag=1` 在 CALL 基线完成后尝试逐 SIM 订阅 `4904`。固定 RIL 指示表
  包含此 ID，Android 捕获中可见四个 u32 字段。日志仅记录字段 `101–104`，每次启动
  最多 64 条。订阅和解析不参与通话状态、注册判断或 SIP 字符串处理。
- 缺独立于临时 `ims::Call` 对象的 typed provider `(clientId, UUID, native epoch/ID)` owner、
  FSM/delegate 生命周期与真实 SIP INVITE/REGISTER 证据。
- MD→DSP `3D00` 不是 AP↔DSP REG_DMA；voice producer/payload/ACK、RV32 consumer、EMI ring、
  codec/cadence/scene 与 VirtualAudio/AudioObject/IOProc provider 仍未接通。
- SMS `0606` 是 modem 接受；`0607` 诊断硬编码 index 1，只记录 shape/status/index。
  storage flag 固定 `{2,1,3,4}`；query-all/filter、混合异常 status、durable SIM storage 与
  Messages UI 持久化未验收。`0x210000` 不能当作空 inbox。
- 存储请求按 SIM 串行化 native 事务，待发送的后续阶段、未取回的 token 和不确定操作
  均保留顺序屏障；仅等待主机接收终态收执的完成事务不再阻塞后续 native 工作。
- RawSend20 在 QMUX 启用原 allocation generation 的终态收执：队列满时只重试入队，
  不重发 `0605`；超时后晚到的 `0606` 不覆盖首个终态。日志
  `RawSend … terminal host queue receipt` 只证明结果入队，不证明客户端读取或短信投递。
  活跃事务的 RawSend20/VOICE20 同 ID 重试在通用 TLV 校验前由原 owner 接管，
  不允许畸形重试抢先返回 BAD；这个保护不是跨已退休事务的永久去重。
- 新事务若显式带 GSM 重试标志 `0x14=1`，必须提供 `0x15/u32` 且可表示为 TP-MR 的一字节编号。桥在 `0605` 私有 SMS-SUBMIT 副本中设置 TP-RD、写入 TP-MR 并保留 TP-SRR。主机仍负责是否重试。参照 [WMS RawSend 字段](https://device.report/m/4c7069e926f3088f756438dce5ee45ca782a84b9dd5173d77f2c2f3903806668.pdf)和 [AOSP GSM 重试](https://android.googlesource.com/platform/frameworks/opt/telephony/+/master/src/java/com/android/internal/telephony/gsm/GsmSMSDispatcher.java)。

只能在真实请求、状态、投递/存储与双向音频闭环通过后报告可通话或短信已送达，不能用 LTE/5G
注册、VOICE20 可构造或 ACK 替代。

<a id="radio-r94"></a>

### 6.1 24A446 语音、短信和 IMS 分层验证（r94，离线）

`ios27-data-cam-r94-usb.txt` 的 57.228 秒观测窗内：

- CALL 两卡初始清单均为空（16.155 / 16.158 秒），26.176 / 26.187 秒从
  `042f` 读取到非零制式。未观察到 VOICE20 请求。注册通话事件不等于
  成功拨号、接听或双向音频。
- SMS 两卡收到 host-ready（16.802 / 24.535 秒）。未观察到 WMS20 发送请求；
  这不是收发、投递或 Messages 持久化验收。
- IMS 注册快照两卡先为 0，28.778 / 31.887 秒出现 2。首次 IMS ACT 均被拒绝
  （`0x150102`），重试于 41.186 / 41.199 秒被 modem 接受，**晚于**上述快照。
  因此不能从这个时间序列推断重试建立了已有注册。快照不具备语音能力证明，
  ACT 被接受也不是 SIP REGISTER、VoLTE 呼叫或通话媒体成功证明。

针对复位、换卡及延迟的主机回归，不把它们认定为这次设备故障的唯一原因：

1. WMS BindSubscription 只等待本代客户端的在途事务与待确认来信。旧客户端保留的
   物理令牌继续按旧归属收尾，新客户端不得确认旧短信；后台诊断不占用 0 号客户端绑定。
2. IMSA 前台与后台只读 `0a04` 在删除、过期或失效时释放，迟到响应不发布，
   同卡订阅读不再永久等待；启动快照和订阅读在可睡眠锁后复查时限。未重发任何短信或 ACK。
3. NAS 变化后废弃同卡已失效的只读 `042f`，保留 10 秒提交间隔，不再等旧响应的
   25 秒时限。超时或失去通话传输就绪证据的回复不进入通话制式缓存。
4. WMS34 的 SMSC 只读查询在客户端退出、超时、换卡或失去就绪状态时释放；
   只按已确认的查询类型回收，不碰共用 `0601` 的配置、短信发送和 ACK。旧逻辑在
   8 次客户端轮换且无返回后可占满全部 MIPC 槽，阻塞另一张卡的语音查询。
5. IMSA20、WMS34 前台已接单的只读事务保留至原 QMUX 客户端实际入队或失效。
   队列满或分配失败只重试入队，不重新提交 MIPC；已过期或被更新覆盖的快照改回
   NOT_READY。按原服务、客户端代次、事务及就绪代次校验，不把注册快照当作能力声明。
   入队不等于 CommCenter 消费，也不等于有双向音频。
6. VOICE03、21、22、31 已有事务在 QMI 通用格式检查失败时先核实原归属。
   坏 TLV 重试不会再额外发出 BAD 或改变通话目标。新事务、其他节点与已复用的端口
   仍按通用规则拒绝。测试覆盖 `plj110q_send` 的实际校验入口，而非只调 `plj110c_request`。
7. 可选 `plj110_call_probe` 仅在已发布的通话上持有独立的 USIP 诊断引用。
   换代、最后一个有效客户端退出、传输失效、END 入队失败时释放该引用，不再读取
   失效映射，不代发 END；独立的开机引用不受影响。PCM 通道仅计数，不输出载荷。
8. 显式 VOICE31 结束请求只接受同一绑定已发布的目标或其已确认拨号归属。
   CallList 的方向字节为主叫 1、被叫 2；原生通话状态则为主叫 0、被叫 1。
   两者映射后再核对 ID 与代次。未入队、反向或过期的清单不能作为依据。
   现有单通话、在途来电、状态回读及写入前检查不变。

可验证的入口从 `PLJ110Baseband.cpp:plj110bb_modem_send` 到 `PLJ110QMIAT.inc:plj110q_send`，
再分发给 `PLJ110Calls.inc` 和 `PLJ110Messages.inc`。这不是 Phone 或 Messages 已发出请求的证据。
`plj110_voice_bbdev.h` 的设备资格要求实际的上行、下行流和非媒体设备 IOProc；
`plj110_modem.inc` 的 AD50 探测只构帧，不能替代真实流或其建立、拆除回执。

验证：`python3 -IB -m unittest discover -s plj110/baseband -p 'test_*.py' -q`（146 项）及
`python3 -IB plj110/tools/test_plj110_call_bridge.py -q`（136 项）。仅主机合成用例与
r94 arm64e 编译参数下的语法检查；未操作设备、改运营商配置或发起真实呼叫、短信。

## 回读与维护

交接只写 `NOTES.md`；原始设备日志、设备标识/SIM 数据、Apple 固件、私有 manifest 保存在 `.local/`，不入 git。
最小日志检索（把 N 换成新运行）：

```sh
rg -n 'PLJ110 BBFW|qdsp6|sahara|PLJ110 QMI AT:|PLJ110 DPMAIF:|PLJ110 MIPC:|PLJ110 WDS:|COACHZ pdp:' ~/N.txt
```

失败先回到最早不确定分支：AT offline/timeout、final、CRSM/FCP/session、QMI TLV、CommCenter 消费，
MIPC OPEN/订阅、ACT/GET/EIF 与 DPMAIF ready/bind 也要按顺序核对；不要反复重stage已成功的固件、绕过断言或将所有 unsupported 改为 success。

## CommCenter 呼叫域适配（iOS 27，2026-12-21）

- 背景：MTK 基带自己跑 IMS（MIPC 0a05 注册快照），QMI VOICE 拨号进 MIPC 0901 后由基带选 IMS 或 CS。24A446 CommCenter 假定 IMS 在 AP，`IMS Reg` 恒 false，每通都按 CS 处理；运营商包 `IMSConfig.Voice.BlockCallsOverCS=true`（CBN 46015）时直接 `CallDeny`，请求不到 QMI。
- 实现：`cc_compat.c` → `build_cc_compat.py` → `plj110/kernel/generated/plj110_cc_compat.inc`；内核 `bsd/kern/plj110_cc_compat.inc` 在 PID1 安装到 `/private/var/plj110/telephony/PLJ110CCCompat-<sha16>.dylib`，exec 时只给 `/System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter` 合并 `DYLD_INSERT_LIBRARIES`。`plj110_cc_compat=0` 关闭。
- 契约：只把 `sd::IMSSubscriberConfig::carrierBlocksCallsOverCS(bool)` 的虚表项改为返回 false（按原签名值反推 PAC 判别子）。不报 IMS 注册、不改格数/服务掩码/运营商包和签名。任何一步对不上就不写，并经 `kern.plj110_cc_note` 打 `PLJ110 CC USER:`。
- 状态：落码未验。
