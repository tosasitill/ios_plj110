# PLJ110 / iOS 27

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

在仓库根运行 `./plj110` 看帮助。每次运行先打印本次目录，详细输出见其中各步骤的 .log。失败即停，保留旧产物。不要并行运行其他构建或 USB logger。

| 命令 | 用途 |
| --- | --- |
| `./plj110 status` | 查看当前允许列表对应的包和本机操作记录，不访问手机 |
| `./plj110 build` | 仅构建，等同于依次执行 mailbox、boot |
| `./plj110 mailbox` | 重编 arm64e 编译器和插件，分配新版本，合并 SIL，更新受 Git 跟踪的允许列表 |
| `./plj110 boot` | 用当前包和最新源码构建镜像，可单独重建内核 |
| `./plj110 update` | 唯一匹配 Android 下预检并写 mailbox，逐段回读 |
| `./plj110 fb` | 从 Android 或 PLJ110 iOS 返回 bootloader 并核验，已在则只核验 |
| `./plj110 android` | 已在 Android 时只核验，否则恢复 /Users/tosasitill/boot.img 到 boot_b 并等待启动完成 |
| `./plj110 test` | 使用脚本已成功 build 和 update 的配套产物，刷 boot_b，采集约 110 秒，再返回 fastboot |
| `./plj110 cycle` | 从 Android 编译插件，并行执行 update 和 boot，均成功后 test |
| `./plj110 full` | 恢复 Android 与编译插件并行，之后同 cycle |

只有得到对应写入授权时才运行 update、cycle、full 或 android 恢复。任一并行步骤失败即停止后续操作，已启动的另一项会执行到结束。若 update 成功但内核构建失败，留在 Android 修复后用 boot、test 续跑。脚本不切槽。原始日志在 .local/plj110/logs/plj110-*-usb.txt。启动、功能验收和主机构建分别记录。

本机 plj110/out/plj110.json 只记录脚本成功操作，不读取设备安装版本。首次使用或外部改过 mailbox 时，先在 Android 执行 update。首次使用需用 boot 生成配套记录。脚本不自动提交或推送。

本地输入清单见 NOTES.md 第 2.2 节。除 prepare-local.py --check --ios27 外，还需 .local/plj110/work/plj110-metal-render 下的 mesa-nmv2-src、build-nmv2-ios-arm64e，local.json 的 camera_vendor_root，plj110/out 下的 sil-root、ios27-xnu-ram-r1（UniXNU、prepare.identity、iig）、ios27-xnu-kext-r1（XnuPrelink、references-r1/kpi.macho），以及 .local/plj110/ios27/baseband 的三个外置基带文件（Mav17-external.pack、baseband-firmware.json、baseband_firmware.h；boot 步骤把它们复制进每轮目录）。plj110/kernel/generated 中缺少的私有生成头（*.inc）由 plj110 从 .local/plj110/ios27/generated 补齐，不覆盖已有文件；其中 plj110_baseband_mav24.inc 必须存在且 PLJ110_BBFW24_PRESENT 为 1。独立 Capture27 不随此流程安装。

## D93 音频资源：根盘准备

`plj110 boot` 在每轮先重编自有扬声器、麦克风、振动 HAL（arm64e），再回填其他私有生成头。
这些是内核镜像的输入，不会补齐 System 根盘的原厂调校资源，也不代表真机已安装。

`apfs_userdata.py check-d93-audio --apple-input .local/apple/ios27-24A446` 从 D93AP
（iPhone17,1）24A446 原厂 BuildManifest 选择 OS、SystemOS、AppOS，分别核对其 SHA-384：
`043-70165-666.dmg.aea`、`043-69419-713.dmg.aea`、`043-69297-793.dmg`。
报缺失时只能使用用户已有的同版同机型官方输入，不能拿 D421/D431 或其他构建改名代替。

如已有从同组原厂输入准备好的只读 System 源挂载，可加 `--source <挂载根>` 核对
`Library/Audio/Tunings/D93/VAD`、Haptics 和系统请求的 D93 AU preset。布局检查不验证
解包来源或实际图解析；源挂载和包装文件必须来自同一组输入。确认准备新本机容器时，
原有 `seed-system` 流程可加 `--d93-audio-input <官方输入目录>`，在挂载目标前先拒绝缺包、
摘要不匹配或布局不完整的源，复制后复查。它不支持就地修补现用根盘，不往 Data 伪装覆盖，
也不写设备。验收需另行取得虚拟设备、扬声器/Actuator 端口、StartIO 和实际输出的证据。

## 构建耗时

终端显示各命令耗时。kernel 的 +秒数从内核步骤开始累计，依次进入 prepare、xnu、link、prelink、boot。每次仍使用新目录。Metal 编译器让 make 检查所有对象，通过 ccache 复用相同编译输入。XNU 使用原生 CCACHE 接口，调试路径映射到 /plj110/plj110，保留 .d 依赖文件，省略 -MJ 及 compile_commands.json。可在该次目录执行 `CCACHE_STATSLOG="$PWD/ccache.stats" ccache --show-log-stats` 查看统计。

需要编译数据库时用 `PLJ110_CCACHE=0 ./plj110 boot`。预链接默认串行。实验选项 `PLJ110_PARALLEL_MATCH=1 ./plj110 boot` 并行计算第二份参考匹配，仍按原顺序合并并执行闭包校验。与其他编译争用资源时可能更慢。只改内核且本机已记录匹配的 update 时，直接运行 boot、test 即可。
