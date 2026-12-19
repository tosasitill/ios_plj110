# iOS 27 候选 ramoops-map-r2：AppleImage4 与根电源域静态审计

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

只读审计，未做任何设备操作。对象是 `.local/apple/ios27-24A446/kernelcache.macho`（原厂 fileset）、
`plj110/out/ios27-24A446-fileset-ramoops-map-r2/`（r2 预链接产物）和
`plj110/out/ios27-xnu-ram-r1/plj110-ff89d10b3672/work`（12377 PLJ110 源码树）。
反汇编工具：`python3 -I plj110/xnu/ios27/img4-audit.py <地址>`。

## 1. 实机观察（r2）

r2 已越过首次 `spllo()` 的异步 SError。屏幕末段为：

```
calling mpo_policy_init for AppleImage4
Security policy loaded: AppleImage4 hooks
AppleImage4: no legacy blob present
AppleImage4: magazine[<name>]: failed to read nonce slot data: 2   （多本）
AppleImage4: root power domain not yet available: 19
```

之后无输出，设备停在该行。

## 2. 两类报错的代码位置

`root power domain not yet available: %d` 位于原厂 AppleImage4 `__TEXT,__cstring`
`0xfffffff007532b44`，唯一引用在函数 `0xfffffff008fe2b54`（取 BootSessionUUID）：

1. `IORegistryEntry::fromPath("/IOPowerConnection/IOPMrootDomain", gIOPowerPlane, 0, 0, 0)`
   （stub `0xfffffff008ff98b8`，`__got+0x98` = `gIOPowerPlane`）。
2. 返回 NULL 时置错误码 `0x13`（十进制 19），打印该行后返回，**不等待、不重试**。
3. 成功路径继续 `getProperty("BootSessionUUID")`、`safeMetaCast(OSString::metaClass)`、
   `uuid_parse`、拷贝 16 字节；失败分别报 2 和 `panic: failed to parse uuid string`。

调用方 `0xfffffff008fe28e0`（magazine 初始化）和 `0xfffffff008fe47e8` 只记录并继续，
没有循环。因此 19 不是卡死点本身，而是“根电源域不存在”的确证。

`magazine[%s]: failed to read nonce slot data: %d` 位于 `0xfffffff007534509`，
引用在 `0xfffffff008fea840`。它对应 README 已记录的四个 Image4 v2 监控器接口缺失，
返回失败，属预期。

## 3. 根电源域由谁创建

- `IOPlatformExpert::PMInstantiatePowerDomains()`（`iokit/Kernel/IOPlatformExpert.cpp:538`）
  是 12377 源码中唯一创建者：`new IOPMrootDomain; init; attach(this); start(this)`。
  它在 `IOPlatformExpert::start()` 的 `configure(provider)` 之前调用。
- `IOPMrootDomain::start()` 内没有提前 `return false`，一定走到 `publishPMRootDomain()`、
  `gPatriarch = new IORootParent; … gPatriarch->addPowerChild(this)`、`registerService()`。
- `IOPMrootDomain::construct()` 在 24A446 原厂 KC 中**没有任何引用**：对 305 个 image 的
  全部 section 做过 8 字节扫描（绝对值与 chained 低 32 位两种编码）、`__auth_got`/`__got`
  解码、以及全部 `b`/`bl` 与 adrp/add 引用，结果为 0。8796 与 12377 的
  `IORootParent::start` 和 `addPowerChild` 连接挂接代码逐行相同。

## 4. 根 nub 的两个候选平台专家

`IODTCompareNubName` 比较 nub 的 `name`/`compatible`/`device_type`/`model`。
`plj110/out/ios27-fileset-ramoops-map-r2-boot-r1/plj110.adt` 根 compatible 依次为
`D22AP`、`iPhone10,3`、`mediatek,MT6993`、`oppo,plj110`、`xiaomi,plj110`、`AppleARM`。

| 候选 | 来源 | IONameMatch | IOProbeScore |
| --- | --- | --- | --- |
| `PLJ110PlatformExpert` | 内核 `KernelConfigTables.cpp` | `xiaomi,plj110` | 10000 |
| `AppleARMPE` | 原厂 `com.apple.driver.AppleARMPlatform`（r2 闭包保留） | `AppleARM` | 1000 |

两者都没有 `IOMatchCategory`，同属默认类别；`IOService::doServiceMatch` 按
`IOProbeScore` 排序后“每类取最优直到成功”。因此我们的平台专家先被尝试，
失败时 `AppleARMPE` 接管。`AppleARMPlatform` 引用 `IODTPlatformExpert` 元类与 vtable，
并引用 `IOPMrootDomain::metaClass`、`registerPMSettingController`，即它自带
`PMInstantiatePowerDomains` 覆盖实现。

AppleImage4 的 personality 是 `IOProviderClass=IOPlatformDevice`、`IONameMatch=defaults`，
说明确实有一个设备树平台专家启动并建了 nubs。r2 上启动的到底是哪一个，现有屏幕文本无法判定。

## 5. 符号绑定核对（r2 fileset）

把 r2 fileset 中 AppleImage4 的 `__auth_got`/`__got` 逐槽与原厂对比，并用
`kernel.json` 的 `segment_layout` 换算回原生地址、`nm -n` 取符号名：

- `fromPath`、`gIOPowerPlane`、`gIODTPlane`、`OSString::metaClass`、`safeMetaCast`
  等 100 个槽位与原厂同名，绑定正确。
- 14 个差异均为别名（`bzero`、`memmove`/`memcpy`、`secure_memset`、`lck_mtx_lock`、
  `kalloc_data_external`、`sysctlbyname` 等）。
- 29 个未命名槽位指向其它 kext 区间，属跨 image 引用。

结论：这次不是符号绑错。

## 6. 对照与判别

20H392 PLJ110 实机日志（`.local/usb-log-451.out`、`-453.out`）中，
`PLJ110: starting device-tree platform expert` 与 `PLJ110: platform expert registered`
都在 0.11–0.96 s 出现，随后用户态能解析 `IOPower:/IOPowerConnection/IOPMrootDomain`。
说明同一套 vanilla 路径在 8796 上可用。

判别 r2 属于哪种情况只需屏幕上的两行：

| 屏幕 | 含义 |
| --- | --- |
| 有 `PLJ110: starting device-tree platform expert` 且有 `PLJ110: platform expert registered` | 我们的平台专家已启动，根电源域应已创建，需转向电源平面/PM 工作循环 |
| 只有 `PLJ110: starting …`，没有 `registered` | 我们的 `start` 失败，`AppleARMPE` 接管 |
| 两行都没有 | 我们的 personality 未匹配，`AppleARMPE` 直接启动 |

## 7. 候选修复方向（未实现、未构建）

1. ADT 根 `compatible` 去掉 `AppleARM`，使原厂 `AppleARMPE` 不再匹配，只剩
   `PLJ110PlatformExpert` 与会显式 panic 的 `IOPanicPlatform`。
2. 内核侧兜底：IOKit 匹配启动后若 `IOService::getPMRootDomain()` 为空，
   由内核按 vanilla 方式创建并启动根电源域。
3. 若确认我们的平台专家已启动，则转向 `gPatriarch->addPowerChild()` 的
   PM 请求链与 `gIOPMWorkLoop`。

## 8. 结论更正（2026-12-12，r2 之后）

第 1–7 节的推理前提是“AppleImage4 的驱动已启动”，**该前提不成立**，因此“根电源域缺失是卡死原因”
的结论作废。证据：

1. r2 预链接产物的 `kernel.json` 中 `personalities_dropped` 含 `com.apple.security.AppleImage4`
   与 `com.apple.driver.AppleARMPlatform`。`fileset_emit.py` 对不在 `roots` 内的组件执行
   `entry.pop('IOKitPersonalities', None)`。
2. 解析 r2 输出的 `__PRELINK_INFO,__info`：AppleImage4 只剩 `IOKitPersonalities_x86_64`
   （`IOProviderClass=IOResources / IOResourceMatch=IOBSD`），原厂 arm64e 的
   `IOProviderClass=IOPlatformDevice / IONameMatch=defaults` 已被删除。AppleARMPlatform 的
   全部 personality 同样被删除，所以 `AppleARMPE` 在 r2 上**不可能**匹配，
   “原厂平台专家接管”这一假设也随之作废。
3. `libsa/bootstrap.cpp` 的 `KLDBootstrap::loadSecurityExtensions()` 遍历
   `OSKext::copyKexts()`，对每个 `AppleSecurityExtension = true` 的 kext 无条件
   `OSKext::loadKextWithIdentifier()`，而 `OSKext::load()` 的 `loaded:` 分支直接调用
   `start()`，进而执行 `kmod_info->start` 模块启动函数。这条路径与 personality 无关，
   且调用点在 `StartIOKitMatching()` 之前。
4. r2 闭包中 `AppleSecurityExtension = true` 的只有三项：`com.apple.security.AppleImage4`、
   `com.apple.kext.CoreTrust`、`com.apple.security.Image4`。`loadKernelExternalComponents()`
   另会加载 `com.apple.kec.*`（含 corecrypto）。

因此屏幕上的 `calling mpo_policy_init for AppleImage4` → `Security policy loaded` →
`no legacy blob present` → `magazine[...]` → `root power domain not yet available: 19`
全部发生在 **AppleImage4 的模块启动函数**内，此时 IOKit 尚未开始匹配，平台专家与根电源域
都还不存在。该错误是代码里明写的“尚未就绪”分支，返回后调用方只记录并继续，属预期行为。

**r2 的卡死点在 AppleImage4 之后，而 r2 对这一段没有任何日志。** 原计划的 r3
（ADT 去掉 `AppleARM`、内核兜底创建根电源域）因此不再需要：AppleARMPE 本来就匹配不上，
根电源域由 `PLJ110PlatformExpert` 正常创建。

## 9. r3：启动路径进度日志（已构建，未上机）

`plj110/xnu/ios27/0012-boot-trace.patch` 只加 `IOLog`，不改行为：

| 位置 | 输出 |
| --- | --- |
| `KLDBootstrap::readStartupExtensions` | `PLJ110 BOOT: readStartupExtensions begin`、各阶段完成行、`... done` |
| `KLDBootstrap::loadSecurityExtensions` | `PLJ110 BOOT: loadSecurityExtensions begin`、每个扩展 `PLJ110 SECEXT: begin/end <id>`、`... done` |
| `KLDBootstrap::loadKernelExternalComponents` | 每个 `com.apple.kec.*` 的 `PLJ110 KEC: begin/end <id>`、`... done` |
| `OSKext::start` | `PLJ110 KEXT: begin <id>` / `PLJ110 KEXT: end <id> rc=<n>` |
| `StartIOKitMatching` | `PLJ110 BOOT: StartIOKitMatching begin` / `... returned` |
| `IOPlatformExpert::start` / `PMInstantiatePowerDomains` | `PLJ110 PE: start <name>`、`PLJ110 PE: super::start failed`、`PLJ110 PE: PMInstantiatePowerDomains done` |
| `IOService::doServiceMatch` | `PLJ110 MATCH: <nub name>` |

屏幕最后一行即可直接定位停点：停在 `PLJ110 SECEXT: begin X` 之后说明该安全扩展的模块启动挂住，
停在 `PLJ110 KEXT: begin X` 之后同理，停在 `PLJ110 BOOT: StartIOKitMatching begin` 说明 IOKit 匹配
未返回，停在 `PLJ110 MATCH: <nub>` 说明该 nub 的匹配循环未结束。
