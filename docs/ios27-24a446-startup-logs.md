# 24A446 启动日志与服务依赖

适用于 PLJ110 的 r31 及文中注明的历史样本。地址均为原进程 Mach-O 文件内偏移，缓存地址单独标注。原始日志、数据库、签名程序和配置仅存于本机忽略目录 `x9/out/ios27-r31-offline/`。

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
