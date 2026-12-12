# iOS 27 候选 ramoops-map-r2：AppleImage4 与根电源域静态审计

只读审计，未做任何设备操作。对象是 `.local/apple/ios27-24A446/kernelcache.macho`（原厂 fileset）、
`x9/out/ios27-24A446-fileset-sweet-ramoops-map-r2/`（r2 预链接产物）和
`x9/out/ios27-xnu-ram-r1/sweet-ff89d10b3672/work`（12377 SWEET 源码树）。
反汇编工具：`python3 -I x9/xnu/ios27/img4-audit.py <地址>`。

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
`x9/out/ios27-x9-fileset-sweet-ramoops-map-r2-boot-r1/x9.adt` 根 compatible 依次为
`D22AP`、`iPhone10,3`、`mediatek,MT6993`、`oppo,x9`、`xiaomi,sweet`、`AppleARM`。

| 候选 | 来源 | IONameMatch | IOProbeScore |
| --- | --- | --- | --- |
| `SweetPlatformExpert` | 内核 `KernelConfigTables.cpp` | `xiaomi,sweet` | 10000 |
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

20H392 X9 实机日志（`.local/usb-log-451.out`、`-453.out`）中，
`SWEET: starting device-tree platform expert` 与 `SWEET: platform expert registered`
都在 0.11–0.96 s 出现，随后用户态能解析 `IOPower:/IOPowerConnection/IOPMrootDomain`。
说明同一套 vanilla 路径在 8796 上可用。

判别 r2 属于哪种情况只需屏幕上的两行：

| 屏幕 | 含义 |
| --- | --- |
| 有 `SWEET: starting device-tree platform expert` 且有 `SWEET: platform expert registered` | 我们的平台专家已启动，根电源域应已创建，需转向电源平面/PM 工作循环 |
| 只有 `SWEET: starting …`，没有 `registered` | 我们的 `start` 失败，`AppleARMPE` 接管 |
| 两行都没有 | 我们的 personality 未匹配，`AppleARMPE` 直接启动 |

## 7. 候选修复方向（未实现、未构建）

1. ADT 根 `compatible` 去掉 `AppleARM`，使原厂 `AppleARMPE` 不再匹配，只剩
   `SweetPlatformExpert` 与会显式 panic 的 `IOPanicPlatform`。
2. 内核侧兜底：IOKit 匹配启动后若 `IOService::getPMRootDomain()` 为空，
   由内核按 vanilla 方式创建并启动根电源域。
3. 若确认我们的平台专家已启动，则转向 `gPatriarch->addPowerChild()` 的
   PM 请求链与 `gIOPMWorkLoop`。
