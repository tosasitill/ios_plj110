# PLJ110 / iOS 27

在仓库根运行 `./plj` 看帮助。每次运行先打印本次目录，详细输出见其中各步骤的 .log。失败即停，保留旧产物。不要并行运行其他构建或 USB logger。

| 命令 | 用途 |
| --- | --- |
| `./plj status` | 查看当前允许列表对应的包和本机操作记录，不访问手机 |
| `./plj build` | 仅构建，等同于依次执行 mailbox、boot |
| `./plj mailbox` | 重编 arm64e 编译器和插件，分配新版本，合并 SIL，更新受 Git 跟踪的允许列表 |
| `./plj boot` | 用当前包和最新源码构建镜像，可单独重建内核 |
| `./plj update` | 唯一匹配 Android 下预检并写 mailbox，逐段回读 |
| `./plj fb` | 从 Android 或 X9 iOS 返回 bootloader 并核验，已在则只核验 |
| `./plj android` | 已在 Android 时只核验，否则恢复 /Users/tosasitill/boot.img 到 boot_b 并等待启动完成 |
| `./plj test` | 使用脚本已成功 build 和 update 的配套产物，刷 boot_b，采集约 110 秒，再返回 fastboot |
| `./plj cycle` | 从 Android 执行 mailbox → update → boot → test |
| `./plj full` | android → cycle，从 fastboot 或 X9 iOS 开始会先恢复 Android |

只有得到对应写入授权时才运行 update、cycle、full 或 android 恢复。cycle 在编译内核前写入插件，若内核构建失败，留在 Android 修复后用 boot、test 续跑。脚本不切槽。原始日志在 .local/x9/logs/plj-*-usb.txt。启动、功能验收和主机构建分别记录。

本机 x9/out/plj.json 只记录脚本成功操作，不读取设备安装版本。首次使用或外部改过 mailbox 时，先在 Android 执行 update。首次使用需用 boot 生成配套记录。脚本不自动提交或推送。

沿用 r96 的本地输入。除 prepare-local.py --check --ios27 外，还需 .local/x9/work/x9-metal-render 下的 mesa-nmv2-src、build-nmv2-ios-arm64e，local.json 的 camera_vendor_root，x9/out 下的 sil-root、ios27-xnu-ram-r1（UniXNU、prepare.identity、iig）、ios27-xnu-kext-r1（XnuPrelink、references-r1/kpi.macho）和 ios27-x9-fileset-sweet-data-cam-r94-boot-r1 的三个外置基带打包文件。保留 x9/kernel/generated 的已有固件输入，Mav24 缺失时使用 x9/out/r67/private-build 的对应输入。独立 Capture27 不随此流程安装。
