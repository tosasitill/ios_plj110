# ios_plj110 工作约定

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

PLJ110（MT6993，16 KiB 页）上的 iOS 27（24A446，D93）移植。本文件是给所有
agent 的长期规则；当前状态和下一步在 [NOTES.md](NOTES.md)。用户经常切换 agent，开始前先读
本文件和 NOTES.md，停止前更新 NOTES.md。

## 1. 入口

| 要做什么 | 看哪里 |
| --- | --- |
| 当前状态、候选、下一步 | [NOTES.md](NOTES.md) |
| 构建并测试一轮 | `./plj110`，说明见 [plj110/build/PLJ110.md](plj110/build/PLJ110.md) |
| 构建契约、iOS 16 旧流程 | [plj110/BUILD.md](plj110/BUILD.md) |
| XNU 补丁（iOS 16 / iOS 27） | [plj110/xnu/README.md](plj110/xnu/README.md) |
| 子系统契约 | 各 `plj110/<子系统>/README.md` |
| 研究报告 | [docs/README.md](docs/README.md) |

## 2. 仓库布局

```text
plj110                 iOS 27 构建/测试入口（Mac）
plj110/build/           build.py、plj110-boot.sh、boot-*.json、prepare-local.py
plj110/xnu/ios27/       iOS 27 XNU 补丁序列与 fileset/prelink 工具（当前）
plj110/xnu/ios16/       iOS 16 / xnu-8796 补丁（旧流程，仍可构建）
plj110/kernel/          XNU overlay 源码、recipe、生成头
plj110/shim/            裸机入口、FDT、UFS、显示/USB 日志
plj110/tools/           ADT、payload、boot.img、日志与主机测试；tools/base/ 为共享底层库
plj110/metal/           NativeMetal V2（当前）与 General 插件壳
plj110/<子系统>/        audio、baseband、bluetooth、camera、haptic、hevc、torch、usb、sched …
docs/               按主题归档的研究与设计
.local/             私有输入（gitignored，固定布局见 NOTES §2.3）
plj110/out/             构建产物（gitignored）
```

## 3. 构建

- 构建和设备工具都在 Mac 上跑：`ssh mac`，仓库 `~/ios_plj110`。非登录 shell 的 PATH 很短：
  追加 `/opt/homebrew/bin`（adb/fastboot），不要放在最前，它的 python3 缺 lz4。构建用
  `/Library/Frameworks/Python.framework/Versions/3.13/bin/python3`（`python3.13`）。Mac 登录
  shell 是 zsh，复杂命令包进 `bash -c`；长脚本用 base64 传过去再执行。
- iOS 27 一轮：`./plj110 build`（只编译）、`./plj110 cycle`（Android 下编译、更新 mailbox、刷写并测试）。
  `./plj110 status` 查看配对状态。每次产物进新的 `plj110/out/plj110-*` 目录。
- `./plj110` 依赖这些**固定输入**，清理 `plj110/out` 时不能删：
  - `plj110/out/ios27-xnu-ram-r1`、`plj110/out/ios27-xnu-kext-r1`（UniXNU、iig、XnuPrelink、donor 参考）
  - `plj110/out/plugins-sil-<当前 revision>`、`plj110/out/sil-root`、`plj110/out/plj110.json`
  - `.local/plj110/ios27/baseband/`（Mav17 外置包）、`.local/plj110/ios27/generated/`（私有生成头快照）
  `python3 -I plj110/build/prepare-local.py --check --ios27` 会检查它们。清理时只删旧的
  `plj110-*`、`ios27-*-fileset-*`、`nmv2-plugins-r*`、`plugins-sil-*`，并保留最新和最后一次实测的版本。
- iOS 27 内核 = `plj110/kernel/src` 中 `plj110-overlay.list` 列出的文件原样拷入，再依次打
  `0004` 和 `plj110/build/plj110-boot.sh` 里的补丁表。改 overlay 文件可能让后面的补丁失配，改完要重新生成
  受影响的补丁并用 `plj110/xnu/build-xnu.sh ios27 NAME plj110-patches` 核对补丁表。新补丁加进
  `plj110-boot.sh` 的列表才会生效。
- 插件 revision 或 hash 变化会改写内核 allowlist（`plj110/kernel/generated/plj110_render_external_manifest.h`），
  必须与 mailbox 包配对；allowlist 不变的纯内核构建不需要 mailbox。
- SDK：CLT 的 MacOSX27.2 SDK 会让主机链接器出错（tapi arm64e.x1），需要时
  `export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)`。`llvm-objcopy` 用 `/opt/homebrew/opt/llvm@22/bin`，追加到 PATH。
- 构建成功后不额外解包、重算 hash、反汇编或跑测试套件，除非用户要求；内置检查保留。
- 修好/接近修好的功能默认开启，不靠堆 boot 参数启用；打包测试镜像时参数从简（用户长期要求）。
- 不在 `.local/` 下建实验目录，不把构建指向仓库外的源码树（例如 `~/HelioDarwin`）。

## 4. 分支与工作树

- 默认在主树（本 checkout）直接修改，不新建 worktree、不新建分支（用户 2026-12-17 明确）。
  只有用户明确要求并行隔离时才建工作树：`git worktree add .worktrees/<topic> -b <branch>`，
  再 `ln -s ../../.local .local`；在工作树里构建 iOS 27 还需要复制 `plj110/build/local.json`，
  并把第 3 节的固定 `plj110/out` 输入用软链接接到工作树的 `plj110/out/`，私有生成头由 `./plj110`
  从 `.local/plj110/ios27/generated` 自动补齐。
- 完成的工作按用户要求提交/合入；若建过工作树，只删除本任务建的工作树和分支。用户要求时才 push。
- 不覆盖、提交或删除其他窗口未提交的工作、`issues.jsonl`、旧候选、私有清单或备份。

## 5. 设备操作

- 用户已长期授权候选实测全流程：编译 → 从已核验的 Android 或 iOS 进入 bootloader → 核对唯一设备、
  `is-userspace: no`、槽 b、64 MiB boot_b → 先启动新的 USB 日志 → 只刷 `boot_b` → 重启采集日志 →
  回到 fastboot。任何一步失败就停。已经授权的步骤直接做，不要再问；只在需要 sudo、或用户说过由
  他自己操作的步骤上停下。reset、root/mailbox 写入、live sysfs 探测和流程外的破坏性操作需要单独授权。
- 不支持临时 `fastboot boot`。只写 `boot_b`；不改 GPT、bootloader、recovery、modem、persist、备份，
  不动 pinned iOS 容器之外的 userdata。
- 拿到需要的日志后立即 `python3 -u plj110/tools/ios-reboot-bootloader-usb` 回 fastboot 停住，不让候选
  自己循环重启。成功的标准是 `fastboot devices` 真的出现设备，工具打印 PASS 不算。新启动的 uptime
  至少 10 s 才能发请求，更早会 panic。失败不自动重试，不运行 `set_active`。
- 回 Android：`./plj110 android`（刷 `/Users/tosasitill/boot.img` 到 boot_b 并重启，核验 PLJ110、
  `_b`、`sys.boot_completed=1`）。从 Android 回 bootloader：`adb reboot bootloader`。
- 等待设备只用 Mac 上的一个脚本，检查间隔 5 s 以上，不要每秒从这边轮询。检查点到了没进展
  （刷 Android 后 60–90 s 没有 adb，30 s 没有 fastboot），马上告诉用户去看手机，不要等脚本超时。
- 改了重启或 reset 路径的镜像，不能拿它自己当回 fastboot 的保险：先备好可回退的镜像，并告诉用户
  停住步骤本身未经测试。
- iOS 27 根盘是 userdata 内 pinned 的 32 GiB APFS 容器文件（`ios27-24a446-new32g.img`，System +
  Data 卷），按私有 root manifest 的 extent 访问，写入用 `pinfile rawwriteat`（先探测当前块 hash，
  再带 hash 写入）。动手前先读工具源码和用法，核对文件大小与容器块数、文件系统视图与 raw 视图，
  并用只读列表确认启动要用的每个卷都有内容（空 Data 卷会让 tzinit panic）。
- Android root 上只读已证实安全的 debugfs：SPMI PMIC `0-03`..`0-0d`、`12-0035`、pinctrl pins、
  clk_summary、regulator_summary。不要 glob 读取全部 regmap（曾让手机重启），不要读 aw_haptic sysfs。
- 通过 Android 读 iOS 卷时只拉事先确定的精确路径，带时间和文件数上限；不要遍历目录，尤其不要遍历
  SystemOS cryptex 卷。日常轮次不拉磁盘日志，确有需要先问用户。

## 6. 日志

- 用户说「看 NNN」指 Mac 上的 `~/NNN.txt`。开始分析前先把它复制到 `.local/plj110/logs/`，用户会删旧日志。
  `./plj110 test` 的日志直接写在 `.local/plj110/logs/<plj110 目录名>-usb.txt`。
- 不要从 Mac scp 日志到 Linux 服务器；用户会把日志传到服务器 `/home/ubuntu`，否则在 Mac 上 ssh + grep。
- 先读这次的确切日志再下结论。没有日志不等于没启动；看到桌面不等于 GPU 出帧；进程存活不等于蓝牙或音频成功。
- PLJ110 上的 panic 看起来像无声卡死：USB/UFS 日志线程在 panic 后不再运行。遇到「卡死」先查 panic 类原因
  （例如 `io_submap` 耗尽，看 `PLJ110 IOMAP` 余量行），把最后一行日志对到下一段要执行的代码。
  整机复位会丢掉最后约 1 KiB USB 输出。
- 串口长行会在折行处丢字节；十六进制行只在长度对得上时可信，优先用设备上算好的聚合值（fnv、均值、计数）。
- 串口说不清或 USB 日志提前中断时，在 Android 下只读提取 iOS 27 硬盘日志（详见 [NOTES.md](NOTES.md) §3.1）：
  1. **UFS 内核盘日志（`PLJ110UFSLOG` / `console.bin`）**：
     `python3.13 plj110/tools/pull_disk_log.py --manifest .local/plj110/stage-new32g/root-manifest.json --serial <serial> --out <prefix>`
     只读核验并解出 `<prefix>.log`。
  2. **APFS Data 卷统一日志（`db/diagnostics`，按需加 `mobile/Library/Logs/CrashReporter`）**：
     用 `plj110/tools/apfs_pull.py`（配合 `pull_ios_logs.Raw`）。**注意两点**：
     ① 32 GiB APFS 容器在 `.local/plj110/stage-new32g/root-manifest.json` 顶层的 `device_file`/`bytes`
     （`ios27-24a446-new32g.img`），**不要**读 `apfs_policy`（那是只读 `cryptex-os.img`）；
     ② 设备侧 `pinfile` 路径需显式设为 `/data/local/tmp/plj110-bootlog-20261027-012658/pinfile`。
     先非递归列出时间戳，再只拉目标启动窗口的精确文件。现成封装（2026-12-17）：
     `.local/plj110/tools/extract_unified_logs.py --list` 列时间戳，`--since <UTC>` 拉取并自动解码
     （手机须切 Android 且 adb 已授权；`--crashreporter` 附带拉 CrashReporter）。
  3. **离线解码（持久位于 `.local/`，不依赖 `/tmp`）**：macOS 自带 `/usr/bin/log show` 对这类局部
     `.logarchive` 会报 metadata 缺失并空输出。统一用持久化工具与 24A446 格式串基座：
     - 工具：`.local/plj110/tools/unifiedlog/decode_dir.py`（调用同目录 release 编译的 `unifiedlog-decode`，
       基于 `macos-unifiedlogs = 0.8.0`，源码在 `crate/`）；格式串基座：`.local/plj110/ios27/logarchive-base/`
       （`Info.plist`、`dsc/`、`uuidtext/`）。
     - 命令：`python3.13 .local/plj110/tools/unifiedlog/decode_dir.py <pull_dir> --out <pull_dir>/decoded.tsv`
       （默认过滤 `rapportd` 的 `"After pruning 0 records, 0 records remain cached"` 刷屏行，加 `--keep-rapportd-prune` 保留）。
     - 若需补缺格式串，用 `.local/plj110/tools/unifiedlog/formats.py <mach-o...>` 从本地 24A446 Mach-O 抽取写入 `.local/plj110/ios27/logarchive-base/uuidtext/` 后重跑。
  4. 旧 HFSX（iOS 16）根盘仍用 `plj110/tools/pull_ios_logs.py`。

## 7. 调试方法

- 先读源码和已有日志，想清楚再动手。答案通常已在串口日志、磁盘日志、本仓库源码和 OPPO/MediaTek
  Android 源码里。探针镜像是最后手段。
- 出镜像前对照 Android（`.local/references/oppo-modules-dt-mt6993/`）静态审计整条路径，修掉所有
  肯定会失败的点，让每个拒绝都打印真实的寄存器和值。所有调试信息一次加全，一轮构建。
- 只加防护、回退或没有新信息的轮次不要上机。拿到根因签名后回到离线分析，修好再上机，
  并和其他已就绪的修复合并成一轮。
- 严格按 Android 做：相同寄存器、相同顺序，不加 Android 没有的检查。上电后失败时，列出链上每个设备的
  每个 probe（传感器、稳压器、I2C、pinctrl 默认/状态组），逐个引脚对比；两个独立设备同样失败时先查共用部分。
  （相机 ID NACK 曾因少拉 WL28681C reset_high 组里的 GPIO187 白费 20 轮。）
- 先找上游参考：UniXNU 补丁、配置与验证记录（含 `.local/references/UniXNU`）、hackios-xnu-kernel、
  HakiOS（umi 音频 HAL：Speaker+Hawking+Codec；MTK Helio iOS 27 移植，但其 GPU 后端只支持 JM Mali，
  不适用于 CSF）。记录可复用部分和差异，不把别的 SoC 的寄存器、页大小、ABI 搬过来。
- 已知陷阱：
  - MobileGestalt 磁盘缓存只按构建号校验，ADT 新增能力节点后需要新的 `plj110_mgwipe` epoch 名。
  - GIC 从 NS 侧读 `GICD_CTLR` 为 0x12，group 位读 0；SPI 归属检查用 `ctlr & 0x12` 并回读 route/priority/enable。
  - MM SMMU 的 NS bank 全零，ATF 走 secure bank。CMDQ 复位时不要回读游标（曾导致首次开相机卡死）。
  - 相机在 uptime 约 60 s 之后再开，太早会让启动写阻塞约 20 s，mediaserverd 被杀。
  - iOS 27 蜂窝依赖 D93 身份与 Mav24 固件，见 [docs/ios27/cellular-mav24-plan.md](docs/ios27/cellular-mav24-plan.md)。
  - 24A446 首次启动：跳过 setup，**不**跳过数据迁移（不要写 migration 完成标记）。

## 8. 证据与文档

- 分开记录**观察**、**推断**、**主机验证**、**候选就绪**、**设备启动**和**功能验收**。编译通过不证明硬件行为。
  不伪造采样、ACK、帧时间、安装成功或性能提升。
- NOTES.md 只放当前状态、固定输入、下一步；不要把逐轮构建流水账写进去，历史用
  `git log -S'<关键字>' -- NOTES.md` 找。长期契约写进对应子系统 README，研究写进 `docs/<主题>/`。
- 不新增过程报告或 timeline。不要对 Mac 上的仓库或 `.local` 做全目录 grep/find：
  只查已知文件，或用 `git ls-files` / `git grep`。
- 日志、设备转储、序列号、Apple 二进制、IPSW 内容和私有 manifest 不入 Git。
