# PLJ110 iOS 27 内核与 KEXT

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

## 实测边界 · 2026-12-15

r94 真机日志使用 24A446，记录了 APFS 挂载、SpringBoard 加载渲染插件，以及 1254×2760 画布对应 1256×2760 实体面板。r94 没有覆盖壁纸点击，也未验证后续渲染修复；旧补丁编号和下面各节的离线诊断不是当前设备的功能验收。参见[仓库首页](../../../README.md)的真机记录与主机回归。最新候选 r2103 在 tzinit 时 panic（新 32 GiB 根容器的 Data 卷为空），根盘已重建但尚未启动验证，见 [NOTES.md](../../../NOTES.md) 第 1 节。

### 24A446 的画布与触摸

当前 D93 默认使用 0070 原生画布，见下文“D93 默认 1:1 全屏”。下面的 0046 是基础补丁，不是最后的画布配置。

在 r50 的补丁列表后依次追加 `0046-d93-canvas.patch` 和 `0047-disable-retention-default.patch`。0046 的 framebuffer 标记让 `plj110/tools/boot-xnu.py` 为 APFS 候选选择 D93 的 1206×2622 画布和 2622 artwork subtype。旧内核仍使用 D22。物理面板仍是 1256×2760，居中布局的左上角在 (25,69)。HID 与显示共用 `PLJ110DisplayGeometry.h`，黑边触摸钳位到最近边缘。0047 默认关闭 GPU MCU retention，以避开 r50 的唤醒失败。该设置可能增加息屏功耗。

### 24A446 触摸事件队列

在 0047 后追加 `0048-digitizer-wire.patch`。PLJ110 直接构建 IOHIDEvent 集合。保留内核中的 IOFixed 和触点生命周期，仅在出队列数据生成时转换触摸记录。按 [UniXNU 24A446 配置](https://github.com/UniXNU/UniXNU/blob/7b1237932be1c66c85b39ddb702e1473deb1cc3b/profiles/os/ipados-27.0.1-24A446/profile.toml#L83-L87) 对照 [IOHIDFamily-2238.120.5](https://github.com/apple-oss-distributions/IOHIDFamily/blob/e31e90a24c27ad6cbe981650d12a1a4124065b03/IOHIDFamily/IOHIDEvent.cpp#L1803-L1861) 和 D93 本机原厂 IOHIDFamily。相对 __TEXT_EXEC,__text 的 +0x3feb8 选择 0xa0 字节本体，+0x3ff38 写入 0x10 处的双精度坐标，+0x3fef8 的 mask 在 0x34，+0x49a8c 加 0x1c 字节头。单指为两个 188 字节记录，先集合后手指。集合深度 0，手指深度 1，计数按子节点先完成的次序写回。只支持 PLJ110HID 生成的一层、最多十指的集合。

[ShengHidInput](https://github.com/UniXNU/ShengHidInput/blob/114061452959a547aaa08f9ca5aa54033394ca2f/NativeHidInput.cpp#L51-L76) 发原始 HID 报告，经 Apple 驱动生成集合，保持手指有效和边缘标记。PLJ110 自己生成手指子事件和 FromEdgeTip，无需复用 Sheng 的驱动分派钩子。IOHIDEventServiceUserClient 打印的 enqueued 只表示共享队列接受数据，触摸和手势仍须实机验收。



这个构建入口产出主机参考内核。平台目标是 PLJ110 的 LK 直启、arm64e、16 KiB XNU 页。当前补丁集基于公开的 `xnu-12377.121.6`，沿用 UniXNU 的通用机型配置作为编译基座。PLJ110 补丁显式选择 16 KiB granule。PLJ110 的启动 ABI、驱动 overlay、密钥生命周期和设备打包尚在迁移。

原厂捐赠输入固定为 iPhone17,1 / D93AP / 24A446。原厂镜像是 Darwin 27.0.0、XNU `13432.2.10~2` 的 arm64e fileset。Apple 公开仓库已核对 `12377.121.6`；未找到 `13432` 标签。两个版本之间的符号和 KPI 需要逐项核对。 [Apple XNU](https://github.com/apple-oss-distributions/xnu/tags) · [UniXNU arm64e](https://unixnu.com/porting/arm64e)

## 24A446 的一次性启动偏好

仅适用于 32 GiB 可写 APFS 根直接承载 `/private/var` 的 PLJ110。按需在 `PLJ110_EXTRA_PATCH` 中将 `0045-24a446-setup-migration.patch` 接在 0044 之后。该补丁会写入 iOS 根盘，需获得用户授权。PID 1 在 SystemOS 只读联合挂载前，使用现有写入函数替换 mobile 用户的 migration、purplebuddy、purplebuddy.notbackedup 和 managedconfiguration.notbackedup 四份 plist。已有文件首次以同目录 `*.plj110-before-24A446.plist` 硬链接保留，其他键不会合并进新文件。新文件属主 501:501，模式 0600。

四次写入均成功才创建 `/private/var/db/.plj110-setup-migration-24A446` 标记目录。失败时保留已成功的写入并记录 errno，继续启动。标记仅表示偏好已写入，无法证明数据迁移已执行、设备已激活或桌面已启动。后续不带该补丁的内核也会沿用盘上偏好。

## 24A446 壁纸与锁屏离线检查

在 macOS 上使用同次开机保存的 USB 日志与 `Persist`、`Special` 归档分段：

```sh
python3 -IB plj110/tools/ios27_boot_report.py --poster-archive "$archive" "$usb"
```

只统计 D93AP 24A446 已匹配共享缓存的公开事件。USB 与归档时钟起点不同，
各自列出。退出 1 表示已记录到 PosterBoard 迁移、发布端初始化或设置弹页的
空对象断言失败；2 表示输入或解码错误；0 仅表示未观察到上述阻塞，
不代表壁纸已经显示。通用 setup 成功文案不能抵消同次迁移失败。
`/private/var` 缺少数据保护能力是独立线索，不是迁移失败的实证原因。
时钟外框和文本标签的居中错误分别统计，不能据此判定字体文件缺失。

## 构建主机参考

```sh
plj110/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 prepare
plj110/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 build
plj110/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 reference
plj110/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 kext-kernel
plj110/xnu/build-xnu.sh ios27 ios27-xnu-reference-r1 kext-kernel-release
```

每次准备使用新的 `plj110/out` 名称。脚本固定 UniXNU 和 Apple XNU 修订，在工作目录应用 [补丁顺序](unixnu.series) 及 PLJ110 的 16 KiB 配置。源码之外需要 Xcode 的 iPhoneOS SDK、Apple linker、可处理 `-mach_msg2` 的 MIG、Clang 和 LLVM 22 libclang。当前主机构建使用 Xcode 15 SDK 和链接器、Command Line Tools 的 Clang/MIG，并从固定 iig-port 源码构建 IIG。IIG 版本变化后应使用新输出目录，保留之前的构建记录。RELEASE 参考有独立的对象目录，可通过 `PLJ110_IOS27_REFERENCE_LTO=1` 显式选择 LTO。

## 私有输入与 KEXT

用固定修订的 XnuPrelink。下面用一次性 scratch 路径作示例。

```sh
git clone https://github.com/UniXNU/XnuPrelink.git plj110/out/ios27-prelink-tool
git -C plj110/out/ios27-prelink-tool checkout --detach 34c80648e10bb08c13c44502e165fab37342049f
python3.13 -I plj110/xnu/ios27/donor.py import --prelink plj110/out/ios27-prelink-tool
python3.13 -I plj110/build/prepare-local.py --check --ios27
python3.13 -I plj110/xnu/ios27/donor.py check --prelink plj110/out/ios27-prelink-tool
```

导入器按 D93AP 的 Customer Erase Install identity 从 Apple CDN 按 ZIP 范围下载 BuildManifest、KernelCache、DeviceTree、StaticTrustCache 和 SystemTrustCache。核对 BuildManifest SHA-384，解压后检查 pinned arm64e fileset 的 SHA-256。输入收在 `.local/apple/ios27-24A446/`。KEXT 迁移首批选择 APFS、IOStorageFamily、corecrypto。依赖闭包直接从手机 fileset 读取；目前是 20 项，包含 7 个 KPI 元数据项。iPad 映射用于研究匹配方法，手机映射以原厂文件和新内核的实际内容生成。

`donor.py prelink --prelink TOOL --kernel NATIVE --reference RELEASE --name NAME` 将严格匹配交给固定的 XnuPrelink。输入需要 `kext-kernel/kernel.macho`（含 split-segment relocations 和 authenticated fixups）及 `reference` 生成的带符号 RELEASE 内核。 `--storage-only` 检查 IOStorageFamily 与原厂 corecrypto 的依赖闭包；输出目录中的 map 与报告记录失败。存在未解析引用时工具保留报告，退出失败。随后仍需验证 authenticated fixups、16 KiB 映射及 PLJ110 载入约定，才能制作设备镜像。

## 首轮主机结果

DEVELOPMENT、用于匹配的 RELEASE 和独立的 KEXT 输入内核均已链接。生成的 XNU `assym.s` 写明 `PGSHIFT=14`。RELEASE 参考保留已定义符号，省去生产导出清单，避免把通用配置缺少的 67 个 Apple 专用导出当成未解析的代码调用。

- 完整 APFS/存储/crypto 闭包完成静态配对（9,753 个函数、1,193 个数据），在布局阶段失败。新内核的 `__DATA_CONST` 超过 donor fileset 前部空间，碰到 AppleARMPlatform 的只读常量。该映射需要按 PLJ110 的 16 KiB 内核重新布局。
- IOStorageFamily 最小闭包在带 chained fixups 的输入上通过前面的布局及重定位步骤，随后在 corecrypto 所需的内核 HMAC 字段检查停止。加回 corecrypto KEXT 仍遇到同一检查。需要核对启动内核的预期校验字段及生成顺序，保持校验有效。

### RELEASE 配对

先用默认的 `reference` 生成非 LTO 对象，再用 `kext-kernel-release` 生成 `kext-kernel-release/kernel.macho`。设置 `PLJ110_IOS27_REFERENCE_LTO=1` 运行 `reference` 会另写 `release-reference-lto`，其中带符号的内核仅供匹配。比较两轮时固定原厂输入、native 和根组件，每轮用新名称。报告 `kernel.json` 的 `missing` 按组件和目标地址记录引用次数，同一地址可跨组件重复。

预链接在新输出目录复制固定版本工具并应用 `xnuprelink-stock-post.patch`。当 native 缺少完整性字段时，补丁要求原厂内核也无该字段、native 无源版 bootstrap 符号且报告已记录原厂 corecrypto 的组件 HMAC。该路径仍需在设备上确认 POST。

可选 `--secondary-reference FILE` 使用非 LTO 符号内核补充 LTO 主参考。只补空缺且目标未被占用的函数，要求引用字符串集合一致、已配对调用均能对应且至少有一项字符串或调用证据。映射记录两份参考的摘要。补配结果仍属静态推断。

### 保留 KEXT 使用的导出

当生产导出表含有当前源码缺失的定义时，直接省略导出表会让 LTO 链接裁掉仅由外部组件使用的函数。完成 LTO reference 后运行以下命令，第二个参数使用新目录。

```sh
d=plj110/out/ios27-xnu-kext-r1
python3.13 -I plj110/xnu/ios27/link-references.py "$d" "$d/references-r1"
```

工具先保留全部函数生成 `full.macho`，再取该图像全局定义与 `all-kpi.exp` 的交集生成 `kpi.macho`。预链接主参考选后者。目录中 `available.exp` 和 `omitted.exp` 记录取舍。这两个文件只控制命名参考的链接，缺失的接口仍须在实际内核中解决。

### 24A446 的五个新增接口

`prepare` 用 `port-kpi.py` 从固定 UniXNU 的 macOS 27.3 补丁中选择 IOService IIG、OSObject 注解、IOUserServer 和 Image4 v2 接口。D93AP 调用记录见 `fileset-D93AP-24A446-symbols.json`。DriverKit 生成的 `IOService_CallPlatformFunction_ID` 应为 `0xbf66f4287c60ef85`。它与已有小写开头的两个 C++ 重载具有不同的调用约定。

此配置没有用户平台函数处理器，调用返回 unsupported。四个 Image4 v2 接口缺少对应的监控器，返回失败，策略加载还会拒绝无效输入。预链接只能验证符号绑定，不能据此认定策略加载、nonce 操作或平台功能可用。

### PLJ110 设备候选

`link-kext-kernel.py OUT release LABEL` 用 `board-objects.py` 把 PLJ110 存储、供电、日志和根选择对象加入 RELEASE 链接，输出 `OUT/plj110-LABEL/kernel.macho`。预链接在放置 native 前调用 `compact_fileset.py`，清零只属于被替换组件的整页，使 lz4 后的 boot.img 低于 20 MiB 上限。`plj110/tools/base/mkpayload.py` 识别 arm64e fileset 时不改写 chained fixups，交由 XNU 处理。完整日志缓冲须在 VM 可用后分配，避免 `__DATA` 超出原厂前部空间。

### PLJ110 平台层

`plj110-prepare` 把已准备的 12377 树复制到 `OUT/plj110-<identity>/work`，原样复制 `plj110-overlay.list` 中的 `plj110/kernel/src` 文件，再应用 `0004-plj110.patch`（12377 合并结果与其余 PLJ110 文件）。identity 覆盖 prepare 输入、覆盖层、补丁和 `plj110/kernel/generated`，输入一变就得到新目录，旧产物不被覆盖。`generated` 复制到同级目录，`.incbin` 固件改放 `__DATA,__plj110fw`。`plj110` 在同一 fakeroot 上构建 `MACHINE_CONFIGS=PLJ110` RELEASE，输出 `OUT/plj110-<identity>/reference`。

```sh
plj110/xnu/build-xnu.sh ios27 NAME plj110-prepare
plj110/xnu/build-xnu.sh ios27 NAME plj110
python3 -I plj110/xnu/ios27/link-kext-kernel.py plj110/out/NAME plj110 plj110-<identity> LABEL
python3.13 -I plj110/xnu/ios27/donor.py prelink --prelink TOOL --kernel plj110/out/NAME/plj110-<identity>/kext-kernel-LABEL/kernel.macho \
    --reference KPI --secondary-reference plj110/out/NAME/plj110-<identity>/reference/obj/RELEASE_ARM64_PLJ110/mach.release.plj110.unstripped.noctf --name NEW
```

预链接始终应用 `xnuprelink-plj110.patch`：原生 `__DATA` 放不进原厂 `__DATA` 前部时移到 collection 末尾（根段 `__PLJ110DATA`，zerofill 写成零）；子类 `superClass` 与父类 `metaClass` 同指一个 gMetaClass 时取 `metaClass`；collection 中只保留原生外部符号，以便 lz4 后的 boot.img 低于 20 MiB。

首次构建先执行 `build`，由固定的准备脚本恢复 TrustCache 头文件和 Firehose 等 SDK 输入，再运行 `reference`。直接调用 reference 需要上述文件已就绪。

### PLJ110 首次放行中断前的 SError 定位

diag14 在 0004 上按以下顺序应用补丁。diag13 的内联汇编被分号截断，必须弃用其 prev/pending。链接入口会检查 startup.o 中的 DSB、ISB 和 ISR_EL1 读取序列。省去 0005 的临时显示寄存器映射、阶段条和异常入口画屏，沿用 PLJ110 的正常 LK 控制台。shim 无需改动。

```sh
p=$PWD/plj110/xnu/ios27
export PLJ110_EXTRA_PATCH=$p/0006-12377-fixes-r5.patch:$p/0007-platform-fault.patch:$p/0008-early-boot-serror.patch
plj110/xnu/build-xnu.sh ios27 ios27-xnu-ram-r1 plj110-prepare
JOBS=12 plj110/xnu/build-xnu.sh ios27 ios27-xnu-ram-r1 plj110
```

平台错误 panic 保留 PC、ESR、FAR、LR，并显示 `boot prev=编号/参数 pending=编号/参数`。
prev 是最后一次观察到 ISR_EL1.A 为零的检查点，pending 是首次观察到置位的检查点。
编号按执行顺序如下。

| 编号 | 采样位置 |
| --- | --- |
| 10、11 | vm_mem_bootstrap、machine_init 前 |
| 12、13、14 | idle_thread_create、thread_daemon_init、mapping_adjust 前 |
| 1、2 | PE_init_iokit 调用前、返回后 |
| 3、4 | EARLY_BOOT 初始化循环中每个回调前、返回后，参数为回调指针 |
| 5、6 | EARLY_BOOT 初始化结束、spllo 前 |

编号 0 表示无该类样本。屏障会改变时序，异步错误可能延迟送达。不能仅凭采样区间、PC 或 FAR 断定出错访问。回调指针可能带 PAC，结合实际 fileset 的映射及对应 kext-kernel 内核核对，避免直接使用 reference 的符号布局。

### diag15 在 VM 启动之前采样

diag14 实机第一个样本已挂起（pending=10）。diag15 在上面的 diag14 命令中，
导出变量后、plj110-prepare 前追加以下一行。所有检查点共用同一个读取函数，
通过首次 spllo 前的最后一个检查点后停止采样。

```sh
export PLJ110_EXTRA_PATCH="$PLJ110_EXTRA_PATCH:$p/0009-pre-vm-serror.patch"
```

| 编号 | 采样位置或参数 |
| --- | --- |
| 100 + stage | plj110_diag_checkpoint 入口，101 为 arm_init 首次检查，107/115 为 arm_vm_init 前后，154–156 为 kernel_bootstrap 入口、版本输出后、scale_setup 后 |
| 200 + stage | plj110_early_mark 入口，210–214 覆盖 TTBR0 停用至早期 I/O 页表就绪 |
| 301、302 | 看门狗写后、pstore 映射后，参数为物理地址 |
| 310–312 | 内核重定位签名、static_if、BootCpuData 初始化后 |
| 313–315 | 早期调试、PE_init_cpu、apt_msg_init_cpu 后 |
| 320、321 | GICR、GICD 写后，参数为相对各自映射基址的偏移 |
| 330、331 | plj110_lk_prepare 调用前、成功返回后 |

若 pending=101，只能确定进入 arm_init 第一个检查点时已挂起。不得将其归因于后续驱动。

### ramoops-map-r1 保留 DRAM 页属性修复

沿用 diag15 的补丁顺序，在 plj110-prepare 前继续追加以下一行。

```sh
export PLJ110_EXTRA_PATCH="$PLJ110_EXTRA_PATCH:$p/0010-reserved-dram-wcomb.patch"
```

仅修改 XNU pmap 对 PLJ110 ramoops 保留区的 WCOMB 映射，保留原有持久化格式。详见[故障路径及映射依据](../../../docs/ios27/diag15-serror.md)。

### ramoops-map-r2 原子访问修正

在 r1 的补丁列表末尾追加 `:$p/0011-ramoops-atomic-publish.patch`。复用已有 console 的发布方式，在内核内存中维护 pmsg 已发布长度。保留原 pmsg 地址、头格式、CRC 记录、容量及读取工具。未新增采样点。

## Legacy fullscreen (0049)

With `PLJ110_D93_DISPLAY=legacy`, `0049-d93-fullscreen.patch` stretches the
D93 1206x2622 canvas, so the whole 1256x2760 panel is used. `plj110_fill_layout=1`
(boot) or `debug.plj110_fill_layout=1` (runtime) restores the bordered centre copy.
HID uses the matching stretch inverse map. This was the r87 layout.

## D93 默认 1:1 全屏（0070，主机验证）

r87 的串口记录为 1206×2622、layout 0。最终一遍 CPU 最近邻放大到
1256×2760 时会在图像内部重复 50 列和 138 行，可能改变字体笔画粗细。
保留原有 `PLJ110_EXTRA_PATCH` 列表。iOS 27 的 `plj110-prepare` 与 `plj110`
识别 0046 后会在计算构建标识前补齐 0049 和 0070（已显式提供则不重复）。
不含 0046 的旧参考构建不变。请使用同版本的 `plj110/tools/boot-xnu.py`，旧打包器不认识新标记。

在**已有 D93 补丁列表**的环境里可离线预览，不需要准备内核或接手机：

```sh
bash plj110/xnu/build-xnu.sh ios27 preview plj110-patches
PLJ110_D93_DISPLAY=legacy bash plj110/xnu/build-xnu.sh ios27 preview plj110-patches
```

- 默认 `PLJ110_D93_DISPLAY=native`（1254×2760，418×920pt@3x 精确 1:1，边列复制）。
  拉伸方案已否决：402×874pt 凑 1254×2760 非整数倍必然失真。状态栏/灵动岛
  布局不改画布 pt 尺寸，靠状态栏 provider 种子使用 iOS 27 的 STUI 类名
  （旧 _UIStatusBarVisualProvider_* 是 20H392 名，27 上不存在会落 Fallback
  信号靠左）；artwork subtype 保持 2622。`PLJ110_D93_DISPLAY=legacy` 仅作 A/B 对照。
- 新档要求 `plj110_fill=1`（默认），布局默认 1。ADT 的 `disp0`、AppleCLCD 和 HID
  统一为 1254×2760，即 418×920 pt @3。面板 1256×2760、stride 5120、
  产品和 artwork 2622 均不变。居中路径逐行从 x=1 起做 1:1 呈现，只有
  x=0、1255 复制最外列。HID 用同一原点，边列触摸落在最近的内容列。
- `plj110_fill_layout=0` 只在同一张新画布上改为拉伸，仍会在内部重复两列；
  它不是回退。旧画布上的布局 1 仅适合清晰度对照，四边仍有黑边。
- 只改变几何，不覆写 UIKit 布局或安全区。实机应核对 backboardd 新建的
  IOSurface、主层 src/dst 和 logical 均为 1254×2760、physical 为 1256×2760、
  centre=1,0、HID layout=1。若源仍是 1206×2622，不能判定清晰度已修复。
  对照小字、状态栏与开孔、底部手势、左右侧滑、拨号键盘、横竖屏和多指。
  逻辑像素增加约 9.45%，需同场景比较拷贝时间、丢帧和功耗，不能由主机推断。

主机回归（不连接设备）：

```sh
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
export CXX="$DEVELOPER_DIR/usr/bin/clang++" SDKROOT="$DEVELOPER_DIR/SDKs/MacOSX.sdk"
python3 -IB plj110/display/test_fill.py -v
CXXFLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' python3 -IB plj110/display/test_d93_fill.py -v
```

## 蓝牙根载荷在 SystemOS 之前安装（0050）

`0050-bt-before-systemos.patch` 接在 0049 之后。仅在 APFS 根且启动参数 `plj110_bt_root` 非 0 时，PID 1 在 SystemOS 只读联合挂载前调用 plj110_bluetooth_root，联合挂载后只核对最终视图。日志：`PLJ110 BT ROOT: before SystemOS install result errno=`，随后 `PLJ110 BT ROOT: SystemOS view N/M files match errno=`。载荷由 plj110/bluetooth/root_header.py 嵌入，24A446 载荷尚未构建，见 docs/ios27/bt-port.md。

## 0051 电话/音频载荷在 SystemOS 联合之前安装（补丁已删除）

`0051-radio-audio-before-systemos.patch` 已在 2026-12-15 的仓库整理中删除（plj110 的补丁表不含它，见 git 历史），下面只保留当时的设计说明。历史实验曾在 0049 之后追加该补丁。联合后根为只读上层，CBN、MIC/HAPTIC/SPEAKER HAL、UI bridge、BBFW 的写入全部 EROFS；0051 把这些既有安装器移到联合挂载之前，联合后只读核对合并视图（`PLJ110 RADIO PRE:`），`plj110_preunion=0` 回到旧顺序。载荷须用 `--arch arm64e` 重新生成。清单、证据和未知项见 [docs/ios27/radio-audio-port.md](../../../docs/ios27/radio-audio-port.md)。


## r58 的设备验证范围

r58 在 0049 后使用 `0052-bga-layer-and-early-fastboot.patch`，配套 NativeV2 r2069。设备已从 iOS 经 USB 回到 bootloader fastboot。0050 与 0051（0051 已删除）是后续独立移植，已在 r58 源码副本按顺序应用通过，尚未构建和上机验证。图标渲染任务已完成，但桌面图标仍缺失。

## 0053 上海时区与 D93 原生文件保留

当前路线在 0049、0052 之后应用 `0053-shanghai-radio-scope.patch`，**不要叠加 0051**（该补丁已删除）。boot-ios27.json 设置 `plj110_ui=0`。0053 在 APFS 路线跳过 D22 的 CBN、BBFW、音频和触觉 HAL、UI 插件安装与旧版蜂窝缓存修改。保留磁盘已有文件，不改变 Metal 安装流程。内核的基带桥、DPMAIF、音频和麦克风服务仍按板级配置启动。该版仅通过内核单文件编译。

`plj110_shanghai=1` 默认关闭。打开时只接受原厂 US/Pacific 或已设置的 Asia/Shanghai。核实上海时区文件后用 RENAME_SWAP 切换，原链接留在同目录 localtime.plj110-before-shanghai。其他时区和已有备份不会被覆盖。关闭选项不会撤销已完成的交换。RTC 继续使用 UTC。首次变更需要授权与私有清单预检。

历史 r62a 使用 c8c4970a 的 0052、0051、旧版 0053 与 r2072。用户确认时间已正常。原厂 D93 运营商文件和设备已有的两个音频二进制与旧安装器输入不一致，安装器报告 EEXIST，未覆盖。该实验不作为当前安装指引。

## 0054 D93 HAL 插件 arm64e 刷新

接在 0053 之后。r62a 磁盘统一日志（.local/plj110/logs/ios27-r62a-disk）显示 audiomxd 加载 PLJ110Microphone、PLJ110Haptic、PLJ110Audio 三个 HAL 插件全部失败：`incompatible architecture (have 'arm64', need 'arm64e')`。根盘上的三个包是 2026-12-12 10:29 UTC 写入的 arm64 旧版，安装器遇到不同文件只报 EEXIST、不覆盖；0053 又在 APFS 根上跳过安装，所以旧包会一直留着。

0054 在 SystemOS 联合挂载之前（PID1、APFS 根、`plj110_hal_arm64e` 默认 1）逐个检查三个 PLJ110 包：
- 可执行文件是 thin arm64 Mach-O（cpusubtype 不是 2）时，把整个包 `RENAME_EXCL` 移到 `/System/Library/Audio/Plug-Ins/.plj110-arm64-<name>.driver`（移出 HAL 扫描目录，保留不删；已有同名备份则停止）。
- 然后调用原有安装器（plj110_hal_direct）写入内核内嵌的包；内嵌可执行文件不是 arm64e 时拒绝替换。
- 已是 arm64e、不存在、或不是 arm64 Mach-O 的一律不动；Apple 自带插件不在处理范围。
- 日志：`PLJ110 <MIC|HAPTIC|SPEAKER> HAL: D93 arm64e before SystemOS moved=N errno=N`。

构建前必须用 `--arch arm64e` 重新生成三个载荷（`plj110/audio/build-microphone.py`、`plj110/audio/build.py --embed`、`plj110/haptic/build.py`），否则内核拒绝替换。主机验证：在 0053 之后的 kern_exec.c 副本上生成补丁，按 kern_exec.o.json 原命令单文件 arm64e 编译 rc=0，新增代码无告警。未整包构建、未上机。


## 0055 D93 Mav24 telephony

iOS 27 BBUpdater maps D22AP to radio vendor 0 and has no Mav17 (EUR13) loader any more.
With `plj110_bb=1` on the APFS root (`plj110_bb_d93`, default 1), `hw.model` reads `D93AP` for
CommCenter and abm-helper only, so they take the Mav24 (EUR20) path; the coachz emulator answers
the Mav24 chip id 0x002AF0E1. Before SystemOS, launchd installs a sparse Mav24-3.02.02 view
(`plj110/tools/baseband_firmware_mav24.py`, generated inc not committed) into
`/usr/standalone/firmware/Baseband/Mav24` and `/usr/local/standalone/firmware/Baseband/Mav24`:
real sizes, real ELF headers, program headers and hash segments, large load segments as holes,
bbcfg.mbn first MiB. A pinned firmware file holding an `PLJ110BBF024` pack can supply the original
bbcfg.mbn; the current 34 MiB Mav17 file is too small, so the sparse copy is used.

## 0056 D93 identity and MobileGestalt epoch

r64 disk log: audiomxd `PlatformUtilities_Aspen` reads product ID 16 (D22), so the
Actuator, Routing and Speaker settings factories throw ("Invalid Product Type",
"Unknown product ID (16)") and every route falls back to Null_Device. 24A446 has no D22
entry. The APFS/D93 boot now publishes the stock D93AP root identity from
`DeviceTree.d93ap` (EmbeddedDeviceTrees-12661.2.20): compatible `D93AP iPhone17,1`,
model `iPhone17,1`, target-type `D93`, D93 product-id, `unique-model`,
`sub-product-type`, `fdr-product-type` and `baseband-chipset mav24` (mkadt
`d93=True`). Chip-id and board-id stay as they were, so the UDID does not change.

The MobileGestalt cache wipe returned EROFS on every APFS boot (`MGWIPE errno=30`),
because it only checked the old UFS-root write flag, so the D22 cache from r62a was never
rebuilt. The wipe now also runs on the writable APFS root. The epoch tuple
gains `id=D93AP|D22AP`, which forces one rebuild when the identity changes.

## 0057 MobileGestalt wipe after the Data volume mounts

r65 still logged `PLJ110 MGWIPE: cache not removed errno=30`: at 2.4 s only the sealed
D93OS root and the SystemCryptex are mounted, and the cache lives on the Data
volume that launchd mounts on /private/var later. The early pass now forms the
epoch string and defers; each exec of a launchd child checks whether
/private/var/db sits on a different mount than the root and, the first time it
does, removes the cache with unlink1(UIO_SYSSPACE) in kernel context and writes
the epoch to /private/var/db/plj110-mg-epoch-20261213. This runs before
MobileGestaltHelper (about 5.3 s).

## D93 privacy indicator resources

With D93AP identity, r65 through r67 recorded SpringBoard terminating with
`CASecureIndicatorLayerInvalidName` for Camera. In the 24A446 cache, QuartzCore
0x18456fe48 dispatches name resolution to SILManager 0x29ea24c38 when available.
The manager refers to SILManagerAssets.framework on the separate ExclaveOS
volume. PLJ110 currently mounts only SystemOS alongside the root and Data volumes.

Use the 24A446 iPhone17,1 manifest entry Ap,ExclaveOS (043-69773-753.dmg.aea).
With its decrypted volume mounted read-only, run
`python3 -I plj110/tools/sil_assets.py "$volume" plj110/out/sil-root` and then
`python3 -I plj110/build/scripts/package-plugins.py --base-package "$plugin/plugin-package" --extra-root plj110/out/sil-root --out plj110/out/plugins-sil`
before plj110-prepare (through 0058). Keep this private package together with its
matching kernel. Never put these assets in boot.img (r72 exceeded 20 MiB). PID 1 installs the four pinned files
under /private/preboot/Cryptexes/ExclaveOS before the union, preserving conflicts
and publishing cam_mic.plist last. Requires authorization for root installation.
This supplies data only. It does not implement an Exclave, SEP or a trusted
display path. Verify PLJ110 SIL status, visible indicators, SpringBoard stability
and desktop icons separately.

## 0058 D93 boot preferences

After 0057, use 0058-d93-boot-preferences.patch. A failed Data cache
invalidation leaves the MobileGestalt epoch unchanged for the next boot.
The 20H392 Siri byte editor skips the 24A446 launchd cache, whose layout
differs. This does not establish a Siri preference on D93.

## 0059 D93 icon service and Mav24

Apply after 0058. r75 reported 21,529,896 bytes of process footprint when
iconservicesagent crossed its 15 MiB high watermark. Give only that PLJ110
NativeMetal process a 32 MiB minimum positive inactive limit. Keep active
limits and pressure eviction unchanged. This does not grow Metal heaps.

CommCenter saw ENOENT twice at the personalized Mav24 path on r75.
Reuse the existing D93 firmware view under the uppercase 48-byte chosen
manifest hash before the SystemOS union. Preserve conflicting files there.
Check the directory from CommCenter after union and follow PCIControl,
data port and actual cellular TX/RX independently.

## 0059–0062 Data 卷挂载

`0059-data-after-systemos.patch`：`plj110_mount_systemos` 在 SystemOS 联合挂载成功时即返回 true，原先在窗口打开路径上把 Data 挂到 `/private/var` 的步骤因此没有执行，keybagd 找不到 `/private/var/keybags`，keybag、迁移和 Data 种子阶段都被跳过。该补丁在联合挂载前记录原厂根设备，联合挂载成功后把它的 s2 挂到 `/private/var`。`0060-data-mount-diagnostics.patch` 在 r2097 的 Data 挂载返回 ENOENT 后补充设备与挂载点查找、原厂根名称及 `/private/var` 是否为目录的打印。`0061-data-device-probe.patch`（不是 `0061-local-baseband.patch`）在同一次启动里查找 `/dev/disk0-3` 的 s1–s4 并逐项打印，因为 `/dev/disk1s2` 不在 devfs 中。`0062-data-volume-under-container.patch` 依据 r2099 探测（devfs 只有 disk1s1 和 disk3s1），把 Data 卷作为原厂根容器的 `<root>s2` 挂到 `/private/var`，并在同次启动打印 `<root>s1`–`s4` 的查找结果。以上四个补丁都在 `plj110/build/plj110-boot.sh` 的补丁表里（0059 在 0058 之后，0062 在 `0059-icon-budget-mav24-preboot.patch` 之前）。设备侧结果见 [NOTES.md](../../../NOTES.md)：r2103 因新根容器的 Data 卷为空在 tzinit panic，修复后的根盘尚未启动验证。

## 0042: APFS capacity on a SystemOS union

The r94 USB trace distinguishes the 32 GiB writable window (disk1 spaceman:
5,423,140 free of 8,388,608 4 KiB blocks at boot) from the 5,744 MiB
read-only SystemOS window. After the latter was union-mounted on /, the
old ROOTGROW line sampled the top root vnode only. Its 175 MiB figure
did not measure /private/var. An independent Data volume was not required
by either mount phase. A different mount under the root alone does not
demonstrate a Data role. Do not infer Settings success, missing applications,
or bytes available to a particular user from the allocator.

0042 now reports device size and resize status separately. On either side of
the existing resize call, PLJ110 STORAGE samples root, var and db (/, /private/var
and /private/var/db) using independent, fresh VFS attributes. Each line has
same_root, read-only status, total bytes, free bytes, and bytes available
to non-root callers; lookup/attribute errors have **no fallback numbers**.
Do not sum these views. This is a boot snapshot, not a Settings request or
a change to user space, the disk layout, or the capacity policy.

Host regression:
```
mkdir -p plj110/out/storage-r94-test
DEVELOPER_DIR=/Library/Developer/CommandLineTools SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk xcrun clang -std=c11 -Werror -Wall -Wextra -fsanitize=address,undefined plj110/tools/test_plj110_storage_capacity.c -o plj110/out/storage-r94-test/test
plj110/out/storage-r94-test/test
```

## 0061: snapshot QcomBaseband with the selected source tree

The build applies `0061-local-baseband.patch` (not
`0061-data-device-probe.patch`) after optional patches. Do not add it to
`PLJ110_EXTRA_PATCH`. A prepared board-specific source snapshot carries
the selected QcomBaseband sources; a shared output symlink must not choose a
different checkout's header. A compiled bridge is not proof of a live modem.
