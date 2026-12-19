# PLJ110（MT6993）实现说明

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

当前方向：**iOS 27（24A446，D93）+ NativeMetal V2 直达架构**（AIR → NIR → IR3 → PM4，
零 metal2vulkan / Vulkan）。画布 1254×2760 原生 1:1，不拉伸。
最新实测状态见 [../README.md](../README.md)（2026-12-18 r2156 分级口径）；
当前交接见 [../NOTES.md](../NOTES.md)，长期规则见 [../AGENTS.md](../AGENTS.md)，
构建见 [build/PLJ110.md](build/PLJ110.md)（iOS 27）和 [BUILD.md](BUILD.md)（构建契约与 iOS 16 旧流程）。

## 启动链 · iOS 27（24A446，D93）

```text
MediaTek LK
  -> boot.img v4（legacy LZ4 arm64 Image）
  -> plj110 shim（MMU/FDT/UFS、LK 控制台、USB 日志、payload 装载）
  -> PLJ110 XNU 12377 arm64e fileset（16 KiB 页，D93 ADT + boot-args）
  -> 原生 UFS -> userdata 内 pinned 的 32 GiB APFS 容器（System + Data 卷）+ SystemOS cryptex 联合挂载
  -> launchd -> daemons -> backboardd / SpringBoard（NativeMetal V2 插件经 mailbox 安装）
```

## 目录

| 路径 | 内容 |
| --- | --- |
| `build/` | 构建入口：`build.py`、`plj110-boot.sh`、`boot-ios27.json`（iOS 27）、`boot-device.json`/`boot.json`（iOS 16）、`prepare-local.py` |
| `xnu/` | XNU 补丁：`ios27/`（当前）、`ios16/`（旧）；见 [xnu/README.md](xnu/README.md) |
| `kernel/` | XNU overlay 源码、`recipe.json`、`link-order.txt`、生成头与 prebuilt；见 [kernel/README.md](kernel/README.md) |
| `shim/` | 裸机入口、FDT、UFS、显示/USB 日志、payload 装载 |
| `tools/` | ADT、payload、boot.img、日志采集、根盘与主机测试；`tools/base/` 为共享底层（adt、mkpayload、bootctl_block、remotezip） |
| `metal/` | NativeMetal V2（当前渲染后端）与 General 插件壳；见 [metal/README.md](metal/README.md) |
| `mailbox/` | 插件包 staging 与安装；见 [mailbox/README.md](mailbox/README.md) |
| `baseband/` | Mav17/Mav24、MIPC/QMI 蜂窝桥；`qcom/` 仅上游参考 |
| `bluetooth/` | MT6653 H4、初始化、诊断与 root payload |
| `camera/`、`hevc/` | 相机与 HEIC/MOV 编码桥 |
| `audio/`、`haptic/`、`torch/` | 扬声器/麦克风 HAL、ADSP、振动、闪光灯 |
| `display/`、`sched/`、`cpuoff/`、`motion/`、`proximity/`、`lockup/` | 显示节拍、调度与充电、CPU 下线、传感器、卡死诊断 |
| `usb/`、`appsync/`、`sileo/` | USB 后端、AppSync、Sileo 包 |
| `apple-auth/`、`nfc/` | Apple 账号/APNs 兼容套件（未真机通，见其 README）、NFC 读卡（未通） |
| `re/` | 逆向笔记 |
| `out/` | gitignored 构建/分析产物；固定输入见 NOTES |

## 操作边界

- 设备不支持临时 `fastboot boot`，**只写 `boot_b`**；不改 slot A、GPT、bootloader、
  modem、persist，不 set_active。刷机/重启前核对镜像身份与槽位。
- 在主树直接修改，不新建 worktree/分支（明确要求并行隔离时除外）。
- 插件 staging、iOS 根盘写入、设备重启是独立操作，构建工具不会自动执行。
- 构建成功、主机回归通过、设备启动、功能验收分别记录；主机测试过不等于真机修好。
- 被 patch 携带的文件改源码必须同步 patch；普通构建前检查
  `kernel/generated/plj110_bt_root.inc` 不存在；内核变体用 radio boot-device 配置，
  默认 `build/boot.json` 会丢 radio 配置。
- APNs p12 及含私钥的生成文件/镜像绝不提交或外传。
- 全面 PLJ110 命名重写进行中，规范见 [../NAMING.md](../NAMING.md)；B1 文档已先行，代码按 B2–B13 分批迁移，批次外不擅自批量改名。

## 加载契约（稳定部分）

- Linux arm64 入口：MMU 关闭，EL1 或 EL2，`x0` 为物理 FDT。EL2 归一化到 EL1 后再进入 XNU。
- Image 的 `+4` 分支与 PE 兼容入口指向 shim `+0x1000`。
- boot header v4：1584 B 头、4096 B 页；legacy LZ4 单 magic、8 MiB 块与 EOF；无 AVB footer/vbmeta。
- XNU 使用 16 KiB 页；shim 提供 revision/version 2 boot-args 和指向内核虚拟地址的 `deviceTreeP`。
  boot-args 上限约 607 B。

| 板级项 | 值 |
| --- | --- |
| 根 compatible | `mediatek,MT6993` |
| GICD / GICR | `0x06800000`（`0x40000`）/ `0x06880000`（`0x200000`）；虚拟定时器 INTID 27 |
| 看门狗 | TOPRGU `0x1c010008`，key `0x1971` |
| LK framebuffer | `0xfc910000`，1256×2760，stride 5120 |
| 显示 carveout | `0xfc910000..0xfff6ffff` |
| UFS HC | `0x16810000` |
| 面板 | `panel_ac287_p_7_a0020_dsi_cmd`（DSC v1.2 + SPR，命令模式） |
| pstore | `0xaec00000..0xaef10000` |

不要复用 MT6789 的显示、GPU、PMIC 或时钟序列。

## 日志与测试

- 统一日志：手机切 Android + adb 授权后，Mac 上
  `.local/plj110/tools/extract_unified_logs.py --list` / `--since <UTC>` 只读拉取并解码。
- `./plj110 test` 的 USB 日志写在 `.local/plj110/logs/<plj110 目录名>-usb.txt`；
  pstore 与磁盘统一日志是辅助来源。没有日志不等于没启动。
- USB EP0 只读采集见 [tools/usb-live/README.md](tools/usb-live/README.md)。
- Mac 构建环境：裸 `python3`（系统 3.9、缺 lz4）不要用，用 python3.15 或框架版 3.13；
  PATH 含 LLVM；主机单测需 MacOSX26.5.sdk 的 c++ shim。
- 主机回归入口：

```bash
python3 -I -m unittest discover -s plj110/tools -p 'test_*.py' -v
```

这些测试检查 ADT、FDT、镜像边界、入口与打包等主机夹具，不模拟手机。日常构建后不自动追加测试。

iOS 16（20H392，D22）时期的启动链、外设状态表和 HFSX 根盘说明已删除，见 `git show 27ab81a0:plj110/README.md`。
