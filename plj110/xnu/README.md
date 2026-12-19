# XNU 补丁

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

两条内核线并排放在这里，入口都是 `plj110/xnu/build-xnu.sh`。

| 目录 | 内核 | 状态 | 构建入口 |
| --- | --- | --- | --- |
| [ios27/](ios27/) | xnu-12377.121.6（UniXNU 基座），arm64e fileset，捐赠 iPhone17,1 D93AP 24A446 | **当前** | `./plj110` → `plj110/build/plj110-boot.sh` → `build-xnu.sh ios27 NAME plj110-prepare|plj110` |
| [ios16/](ios16/) | xnu-8796.141.3，iOS 16.7.16（20H392，D22） | 旧流程，仍可构建 | `build-xnu.sh macos|ios` → `plj110/build/build.py` |

## iOS 27

- `0001`–`0003`：UniXNU 基座上的 16 KiB、分段 RAM、根设备补丁（`prepare` 阶段）。
- `0004-plj110.patch`：把 `plj110/kernel/src` 中 `plj110-overlay.list` 列出的 overlay 合进 12377。
- `0005` 起：按 `plj110/build/plj110-boot.sh` 里 `PLJ110_EXTRA_PATCH` 的顺序依次应用。**只有列在那里的补丁才进入构建**；
  `0005-bootdiag`、`0050-bt-before-systemos`、`0061-local-baseband`、`0070-d93-native-display`
  由 `build.sh` 按需加入。
- 改 overlay 文件后，用 `build-xnu.sh ios27 NAME plj110-patches` 核对补丁表并重新生成失配的补丁。
- 其他工具：`donor.py`（原厂输入校验与 prelink）、`link-kext-kernel.py`、`compact_fileset.py`、
  `board-objects.py`、`port-kpi.py`、`xnuprelink-*.patch`。详细说明见 [ios27/README.md](ios27/README.md)。

## iOS 16（旧）

- `ios16/0001-xnu-8796.141.3.patch` 是完整的 PLJ110 源码增量；`0002` iOS kext C++ ABI，`0003` 稀疏 prelink kext 内存，
  `0004`/`0005` 诊断，`0006` 蓝牙 UART IRQ；`dxb-build.sh.patch` 用于 blacktop/darwin-xnu-build。
- `build-xnu.sh macos` 维护 `.local/dxb`，`build-xnu.sh ios` 维护 `.local/dxb-iosabi`；并行工作用
  `--isolated plj110/out/<name>/dxb`。完整契约见 [../BUILD.md](../BUILD.md)。
