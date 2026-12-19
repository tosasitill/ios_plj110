# Stock IOSurface SharedEvent 通知路径：20H392 静态切片

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

固定输入为 `.local/plj110/usb/native-20H392/kernelcache.macho`，原版 IOSurface 336.60.1；地址均为未滑动 VA。以下是二进制控制流与调用约定观察，不是 PLJ110 实现或设备证据。与 [dispatch 合同](shared-event-native-kernel-20H392.md) 一起阅读。

## 参数与发送

Selector 39 的 wrapper `0xfffffff005a5d8f0` 取 5 个 scalar，依次为 event port、listener 标识、event 对象、block 标识、目标值；后四项与匹配版 IOSurface.framework `_IOSurfaceSharedEventNotifyEventListener` 的用户态构造一致。wrapper 和 `0xfffffff005a601dc..02cc` 传递后三项至 `0xfffffff005a453a4`；此后 `0xfffffff005a45424` 和 `0xfffffff005a459e0` 将值、event、block 分别存到 notifier 的 `+0x10/+0x18/+0x20`。这些是用户空间不透明标识，不是允许内核解引用的指针。

`0xfffffff005a444d4..451c` 构造 4 个 64-bit async 参数 `[block, event, target_value, target_value >> 32]`，调用经 GOT 解析的 `IOUserClient::sendAsyncResult64(reference, 0, args, 4)`。匹配的用户态 callback `__ioSurfaceEventNotificationCallback2` 读取前三项并在用户态调用 block。第四项的用途尚未独立证明，不能仅按猜测删减。XNU `sendAsyncResult64` 负责封装 Mach 消息；内核并不调用传入的用户态函数指针。该 stock 发送点未观察到返回结果检查，不能把排队视为用户回调已执行。

## 生命周期及队列的已知边界

- selector 40 创建 listener 对象；`0xfffffff005a447f8..4830` 从 async reference 拿 wake port 和两个引用值，调用 `setAsyncReference64` 保存到对象内 `+0x38`。`0xfffffff005a4484c..4864` 在非空 reference 时调用 `releaseAsyncReference64`。要实现此路径，必须让成功的 MIG 调用把该 send right 的所有权转给 listener 对象，而非按当前 PLJ110 丢弃策略立即释放；错误路径仍由 MIG 清理。
- 通知对象构造 `0xfffffff005a459e0..5a98` 存 listener 引用并经其 vtable `+0x20` 保留，故不能仅保留裸的用户 callback/port 值。具体任务退出、listener 移除及未完成通知的完整跨对象释放顺序尚待逐条验证。
- `0xfffffff005a453a4` 先比较 event 当前值与目标值；不足时进入 `0xfffffff005a4532c`，在锁下重新比较，再登记 pending 或转入发送队列。这一二次比较是防止 signal/register 竞争丢失的关键，不能以先无锁检查、后插入替代。
- `0xfffffff005a44250..42a4` 分配 lock 与 `thread_call_allocate`；`0xfffffff005a44458..44c0` 在锁下链接并保留队列项、按调度标志调用 `thread_call_enter`；`0xfffffff005a442bc..43a4` 分批取链、在解锁后发送并释放，处理新入队后才清标志；`0xfffffff005a44400..4430` 对空队列对象释放 thread call 与 lock。通过 GOT 符号确认实际调用；这不证明进程退出时所有 pending 条目的撤销策略。

## 未闭合事项 / 不能实现的原因

要从局部协议升级为可用实现，还须固定 `0xfffffff005a44d80` 的 event/reference 关联和映射生命周期、`0xfffffff005a6005c` signal 与 `0xfffffff005a4532c` 锁顺序/内存可见性、`0xfffffff005a60448` selector 41 移除后对 pending listener/notifier 的影响、`0xfffffff005a600e4` 跨任务 Mach right 与同一 event 身份的解析、客户端 close/task death 和并发发送的最终所有权。不能只实现计数器和 callback 消息便报告完整 SharedEvent；也不能假造值或成功通知。

## 可复现静态检查

在仓库根目录运行：

```sh
python3 -I plj110/tools/tests/inspect_shared_event_delivery.py
```

该脚本读取固定原版 kernelcache，使用 `plj110/usb/prepare_native.py:MachO`、Python capstone 检查指定指令及 GOT 符号，输出地址和 PASS；是静态 ABI 断言，不运行内核或模拟收发。2026-11-26 在分支 `feat/shared-event-delivery` 基线 `16cc7c53` 执行 exit 0，输出 `plj110/out/shared-delivery-20261126/check.log`（gitignored）。对 stock 代码范围的可重查切片可用既有 `plj110/out/native-event-abi-20261126/inspect.py <VA> <hex-length>`；关键入口分别为 `fffffff005a5d8f0`、`fffffff005a601c0`、`fffffff005a453a4`、`fffffff005a459e0`、`fffffff005a444d4`、`fffffff005a447f8`、`fffffff005a4484c`、`fffffff005a442bc`、`fffffff005a44400`。

本次未修改驱动、构建候选、操作设备或验证收发。上面脚本需要现有 capstone；不属于构建依赖。

## 未接线 listener 基础设施（2026-11-26）

`PLJ110SurfaceEventListeners.inc` 为每个 `IOSurfaceRootUserClient` 加入最多 64 个 listener 槽，以客户端 `fLock` 保护注册、按 opaque refcon 查找/移除与 close；重复 refcon 拒绝。`eventListenerAdd` 只有在成功占槽时接管 MIG 成功回复所转移的 send right；失败不释放，由 MIG 清理。`eventListenerCopy` 返回 retained 对象：即使从表移除，只要 pending notifier 仍保留对象，发送使用的 right 仍有效；最后一次 release 才释放。close 先关闭新注册并摘除全部槽，再在锁外 release。`eventListenerDeliver` 用 retained 对象与专用发送锁调用原生 `sendAsyncResult64`，传入前述四个 opaque 值；不解析或调用用户地址，不在客户端表锁中发送。该调用可能等待 Mach 队列，不能在事件锁或其他不能阻塞的锁内使用。

**这些方法尚未接到 selector 40/41/39，也未连接 counter/事件或 pending/worker，因此不改变现有 selector 行为，不能声称已支持通知。** 将来接线须在调用 `eventListenerAdd` 前实施原生 selector 40 完整参数形状校验，保证错误回复没有提前释放；待证明 selector 41 移除、队列在 close/task death 期间的取消与释放顺序、事件 lock 和发送锁的顺序，以及排队失败/死端口的处理。移除表项不会撤销其他对象已持有的 retained 引用。单事件通知仍必须在 signal/subscribe 锁下完成两次比较与 ownership 交接，不能在 event lock 发送。仅用于规划的 API：`eventListenerAdd(args)`、`eventListenerCopy(refcon)`（返回 retained）、`eventListenerRemove(refcon)`、`eventListenerDeliver(listener, block, event, value)`、`eventListenersClose()`。

Host 检查（不是内核/Mach 运行时证明）：`PLJ110Surface.o` 按 `Builder.compile_one` exit 0、445312 B、12 warnings；在 Xcode 15 设置 `DEVELOPER_DIR=/Users/tosasitill/Downloads/Xcode.app/Contents/Developer`、`SDKROOT=$(xcrun --sdk macosx --show-sdk-path)` 后，`xcrun clang++ -std=c++17 -Wall -Wextra -pthread plj110/tools/tests/shared_event_listeners_host.cpp -o plj110/out/event-listener-host-20261126/listeners-test && plj110/out/event-listener-host-20261126/listeners-test` exit 0。host harness 编译生产 `.inc` 并以 stub 模拟 right，覆盖重复/容量、移除后 retained 发送、四项 payload、close 与注册竞争；不模拟真实 MIG、Mach、设备。首次使用系统默认 SDK 编译失败（旧 clang 与新 SDK 的 builtin 不匹配）；切换上述固定 Xcode 后通过。

## 未接线 pending 状态机（2026-11-26）

`PLJ110SharedEventPending` 为一个 counter 持有 64 项上限的待发记录，每项 retain listener。队列自己的 lock 使 `subscribe`、`advance`、`cancelListener`、`close` 和 `drainOne` 的索引变化串行；`drainOne` 在锁内检查真实 counter、原子取出达到目标值的记录，锁外发送并释放 listener。已 claim 的记录不能取消；`cancelListener` 只移除当前队列中该 listener 的条目；`close` 禁止新操作并释放未 claim 项。四项消息中的 value 使用订阅 target，匹配 stock 通知对象保存值的静态切片。queue retain counter，counter 不 retain queue，无环；方法调用者须在整个调用期间 retain queue。

**该状态机未接 selector，也没有 worker 或自动调度。** 每个 event 必须由外部保证唯一 queue，并让所有 counter advance 经此 queue，否则调度和取消的完整性不成立。`subscribe` 即使目标已达到也仅入队；调用方必须安排 drain。未来 worker 必须在注册和 advance 后可恢复地安排 drain，处理关闭/claim 竞争、持有 queue 的权属以及 Mach 发送可能阻塞的退出策略。listener registry remove 必须先取得 retained listener，对所属所有 event queue 撤销，且定义已 claim 消息能否在 remove 后发送；当前尚无跨 queue registry 或原版语义证明。故不可直接接线，不声称通知可用或资源自动清理。

Host：在固定 Xcode 15/SDKROOT 环境编译运行 `plj110/tools/tests/shared_event_pending_host.cpp`，exit 0，模拟 counter/listener/Mach，编译真实 queue `.inc`；覆盖阈值、先 signal、满 64、取消、关闭、注册/advance 竞争。recipe 单对象编译 `PLJ110Surface.o` exit 0、502488 B、12 warnings，完整日志 `plj110/out/event-pending-host-20261126/compile.log`（gitignored）。未验证真实 Mach/线程调度、设备或功能。

## 未接线 thread_call 投递候选（2026-11-26）

以上“没有 worker”仅指上一版。当前 pending 对象创建 `THREAD_CALL_PRIORITY_KERNEL | THREAD_CALL_OPTIONS_ONCE` thread call：达到目标的 subscribe 和 counter advance 均安排执行，线程逐条在 queue 锁外以 `sendAsyncResult64WithOptions(..., kIOUserNotifyOptionCanDrop)` 发送；只有 `MACH_SEND_TIMED_OUT`（消息未排入）保留条目并延迟 10 ms 重试，其他错误记录错误码并释放该条，不报告成功。取消可移除未 claim 项，也可标记发送中的项禁止超时重试；已发出消息无法撤回。持有 right 和数据的 listener 引用在发送结束前保留。

`close` 设置关闭标志后 `thread_call_cancel_wait`，再清理条目；要求外部先阻止新调用且串行化 close/free，绝不从该 worker 中 close。XNU `thread_call.c` 中普通 call 的 cancel_wait 在同时取消 pending 时不保证等待在途调用；本实现刻意使用 ONCE，源码该分支同时取消 pending 并等待在途；不能退回普通 allocate。Mach 发送使用 timeout 0 以避免等待满队列，但仍会等待 listener `sendLock`；未来取消/关闭实现不得在持有该锁时等待 worker。队列容量 64 是有界资源上限，不是消息耗尽保证；长期满端口会持续 10 ms 重试直到取消/关闭。该 worker 仍未连接 selector：每 counter 唯一 queue、跨 client 的 listener 取消、task death、事件锁顺序与真实 Mach timeout/死端口行为均待集成验证。

Xcode 15 单对象编译 exit 0，`PLJ110Surface.o` 545488 B、12 warnings，日志 `plj110/out/event-worker-host-20261126/compile-final.log`。`shared_event_pending_host.cpp` 和 `shared_event_listeners_host.cpp` 的 host stub 测试 exit 0；包含 timeout→延期→成功的脚本化 worker 测试，stub 不证明真实线程/Mach 行为。未做设备操作或构建整机。

## 实验接线（r3）

显式 `plj110_surf_events=1` 才把 36–41、45 接到事件实现；默认路径保持原行为。每个 Mach reference 独占一个 pending queue。36/38 通过任务内能力和只读映射返回实际 counter；37 经唯一队列推进，45 按实际 counter 等待；39 以本连接的 listener 注册，40/41 接管/撤销对应异步引用。撤销在 send lock 中标记 listener 后，跨活跃队列取消；已成功进入 Mach 队列的消息不能撤回。零超时发送遇队列满保留条目并延迟尝试，不能当成已投递。退役先从全局队列索引摘出，再关闭 worker，后释放映射与 counter。

这是供设备复证的实验兼容层。未证明真实任务退出/no-senders、拥塞多 listener 公平性、42–44 特殊用途、Metal 前端自己的跨进程 handle 或 AegirPoster 止崩；不能从 host stub 推断这些结论。测试和候选见当时的 NOTES §6.24（NOTES 已于 2026-12-15 改写，旧章节用 `git log -S'<关键字>' -- NOTES.md` 追溯）。

## 多 listener 背压公平性修复（2026-11-26）

此前一个 listener 的 Mach 队列持续满会使 worker 遇到首个 timeout 即退出，阻塞其他 ready listener。本版每轮最多发送 64 次；一次 timeout 后在该轮保留 listener 引用并跳过该 listener，继续处理其他已就绪 listener；轮末对仍在队列中的 timeout 安排 10 ms 重试。订阅序号用于在物理槽重用时保持**同一 event queue、同一 listener 的已就绪通知**订阅顺序；未达到阈值的旧订阅不阻挡达到阈值的新订阅。跨 event queue 的全局排序未实现。序号耗尽时拒绝新订阅，不静默回绕。cancel 的在途和已发送边界、close 的 ONCE/cancel_wait 权属不变；这不是设备通知验收。

固定 Xcode 15 host 测试 `xcrun clang++ -std=c++17 -Wall -Wextra -pthread plj110/tools/tests/shared_event_pending_host.cpp -o plj110/out/event-fair-20261126/pending && plj110/out/event-fair-20261126/pending` exit 0：模拟 A 满、B 仍收到、A 恢复后按序、复用物理槽的先后顺序、满队列后取消，以及既有容量/close；Mach/线程调用由 stub 模拟。recipe 单对象编译 exit 0、`PLJ110Surface.o` 560904 B、12 warnings，日志 `plj110/out/event-fair-20261126/compile-final.log`。未构建整包或操作设备。
