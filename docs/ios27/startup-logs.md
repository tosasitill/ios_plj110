# 24A446 启动日志与服务依赖

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

适用于 PLJ110 的 r31 及文中注明的历史样本。地址均为原进程 Mach-O 文件内偏移，缓存地址单独标注。原始日志、数据库、签名程序和配置仅存于本机忽略目录 `plj110/out/ios27-r31-offline/`。

## 为什么没有常规统一日志

APFS 的 `/private/var/db/diagnostics` 只有 `logd.0.log` 和 `logd_helper.0.log`。未找到 Persist、Special、Signpost、timesync、.migrated 或同级 uuidtext。目录为 272:272、0751。CrashReporter/DiagnosticLogs 和 logs/WindowServer 均空。磁盘侧车是内核输出，不能补齐用户态统一日志。r31 侧车到 14.341 s，USB 到 15.020 s，两者重叠，lsd 崩溃数不能相加。

十组 logd 日志均依次出现 osenvironment sysctl 错误 22、连接 logd_helper 中断、重启进入 sick mode。helper 的十条记录均为启动，未见迁移开始。r31 的 logd[28] 在 3.921 s SIGTRAP，早于 lsd 首次 SIGABRT。核对 24A446 签名程序得到以下路径。

| 位置 | 观察 |
| --- | --- |
| logd +0x15b30 至 +0x15b38 | 第一次调用参数为 0，栈中返回地址为 +0x15b38。+0xf098 和 +0x26884 将 0 映射到 diagnostics。 |
| +0xee54 至 +0xeeec | stat 后比较 uid、gid、权限和 .migrated。+0x3a02c 的首项为 272、272、0751，与盘上目录相符。缺失标记会走迁移路径。 |
| +0xef4c 至 +0xef90 | 发送 operation 6、directory 0，调用 +0x14950。 |
| +0x149ac 至 +0x14a54 | 同步 XPC，连接中断时有限重试。错误对象分支打印实际看到的连接错误，连接中断映射为 35。正常字典回复另取 status。 |
| +0x1e3f0 至 +0x1e50c | 迁移返回非零，转入 +0x1e4e8，设置 “BUG IN LIBTRACE: Failed to migrate directory”，最后 brk。PC、LR 及上层返回地址与实机相符。 |
| logd_helper +0x1278 至 +0x12fc | 处理 operation 之前检查调用方的 com.apple.private.logging.helper 布尔值，缺失或为假会取消连接。原厂 logd 的 XML 与 DER 都含该键，XML 为 true。没有现场的查询结果，无法认定取消连接的具体原因。 |

由此可定位直接触发 trap 的分支。较早的 sysctl 错误和连接中断是否同源仍不确定。不能通过创建 .migrated、伪造返回值或修改校验来证明迁移成功。

## 桌面启动卡点

- 原厂 com.apple.lsd.plist 以 mobile 启动，包含 com.apple.lsd.mapdb 等服务，ThrottleInterval 为 1。r31 的首个 lsd 退出时间为 5.701 s，USB 共 10 条 SIGABRT。24A446 CoreServices 去 slide 后在 0x186ecd0c8 使用类别 10，在 0x186ecd0e0 传入 primary-persona 标识。首项查询失败和结果路径为空都能到达 0x186ecd37c 的 abort。现有返回地址无法区分两者。
- r31 三轮 runningboardd[29] t1 的 0x1887074c4 减 0x1910000 为 0x186df74c4，前一条调用 getServerStoreNonBlockingWithCompletionHandler:，所在路径使用同步代理。SpringBoard 和 backboardd 的 0x18dc48208 去 slide 后落在 RunningBoardServices 重连等待位置。未获得 t1 的接收 PID，不能声称某一条 IPC 已被 lsd 接收。
- mobile 和系统的 Data/InternalDaemon、系统 Data/System 与 Shared/SystemGroup 目录都为空。mobile/Library/MobileContainerManager/references.sqlite3 连同 WAL 在独立副本以只读模式打开，quick_check 为 ok，11 页，code_signing_info、code_signing_data、child_bundles 都为零行。根用户 MCM 迁移状态记录 24A446。空表说明这份快照未保留这些注册记录，不足以断定原因。
- usermanagerd.log.0 有五次成功加载第 1 代 persona 清单的记录，最晚可读记录属于 r30。尾部有 835 个零字节，不能当作 r31 成功记录。先前用户会话清单失败不能直接外推到当前故障。

静态审计优先核对日志服务实际使用的系统接口与 24A446 返回语义，另追容器服务为何未返回用户容器。日志迁移失败与 lsd 中止尚无直接因果证据。CPU 停滞和关机只读切换仍分别待核实。

## logd_helper 拒绝原因的离线排查（r31 之后，未上机）

反汇编与脚本保存在 `plj110/out/ios27-r31-offline/audit/`。

| 项目 | 结论 |
| --- | --- |
| logd_helper +0x1228 至 +0x1330 | 对端事件为字典时调用 `xpc_connection_copy_entitlement_value(peer, "com.apple.private.logging.helper")`，结果为空或假就 `xpc_connection_cancel`。错误事件也会取消连接。其他类型触发 “Unexpected xpc object” 崩溃。 |
| operation 分派 | `__const` 0x10000c020 起每项 8 B，op 6 指向 +0x4180，op 7 为空。+0x4180 先按 `directory` 取路径并记录 `Migrating: "%s"`，路径为空时回复 EINVAL，不会导致连接中断。十次启动都没有 Migrating，说明 op 6 处理函数没有执行。 |
| 推断 | 中断由 helper 取消对端连接引起，最可能的原因是授权查询为空。尚无运行时返回值，不能定论。 |
| libxpc 取授权 | 20H392 缓存中的 libxpc 和主机 macOS 27.2 的 libxpc 都只调用 `csops_audittoken(pid, 16, buf, 0x408, token)` 取 DER，ERANGE 时扩容重试，没有 XML 回退。24A446 iOS 版本未直接反汇编。 |
| 签名 | logd、logd_helper、lsd、containermanagerd、runningboardd 都有 DER 槽（-7），哈希与数据一致。logd 的 DER 为 916 B，含 logging.helper。 |
| 12377 csops | DER 分支与 8796 PLJ110 相同。签名块保留 CS_VALID，DER 查询不限 root，PLJ110 MAC 策略不拦 get_cs_info。只有二进制缺少 DER 槽时才会走 transmuted 分支，内置 AMFI 返回 false，结果是返回 0 但内容为空。上述程序都不属于这种情况。 |
| 进程 CS_VALID 静默丢失 | 已排除。`cs_invalid_page` 清 CS_VALID 时会强制打印 `CODE SIGNING: ... allowing (remove VALID)`，r30、r31 的 USB 日志和磁盘侧车都没有这一行。 |
| 审计令牌 | csops 比对 `val[5]`、`val[7]` 与 pid、pidversion。12377 的 `proc_calc_audit_token`、`task_fill_audit_token` 为上游原样，PLJ110 补丁未改动。 |
| sandbox_check | logd_helper 只对 `getpid()` 自身调用，与对端判断无关。 |
| hw.osenvironment 22 | plj110.adt 的 `/chosen` 没有 osenvironment，sysctl 按源码返回 EINVAL。logd 只把该值与 `device-recovery` 比较，记录后继续执行。APFS 的 `boot_is_darwinos_ramdisk` 同样只记录。不是 trap 的原因。 |
| last-sync-pid | 0037 记录的是线程**最近一次**同步发送的接收进程，不是当前等待对象。各服务主线程为 1 多半来自启动时向 launchd 签到，不能据此判断 launchd 阻塞。pid 102 在日志中没有名字。 |

尚缺能区分以下三种情况的运行时证据：csops 返回 ESRCH（令牌不符）、返回 EINVAL（进程 CS_VALID 在 exec 时就未置位），或返回空内容。磁盘和现有日志都没有记录这个返回值。
