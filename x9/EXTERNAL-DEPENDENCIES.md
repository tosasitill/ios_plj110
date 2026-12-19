# PLJ110 外部输入

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

构建只依赖本仓库 + 编译工具（Xcode 15、KDK_13.5_22G74、Homebrew LLVM/lld 22、ccache、python3.13）。
所有不能进 git 的输入（Apple 原件、设备转储/固件、根盘 extent 表、第三方构建树、参考仓库）放在固定的 gitignored
`.local/` 布局里，完整列表与来源见 `../NOTES.md` §2.2（iOS 27 固定输入）和 §2.3（其余固定布局，含 iOS 16 的 `dxb`），`python3 plj110/build/prepare-local.py --check`（iOS 27 加 `--ios27`）校验。

- XNU：iOS 27（当前）的源码改动在 `xnu/ios27/`（xnu-12377.121.6，UniXNU 基座），输入见 NOTES §2.2；iOS 16（旧流程）的改动在 `xnu/ios16/`（相对 apple-oss `xnu-8796.141.3` 的补丁），`xnu/build-xnu.sh macos|ios` 生成 `.local/dxb`、`.local/dxb-iosabi`。
- 第三方树补丁：`PANVK-PATCHES.md`、`build/third_party/`（General Metal 旧线；NativeMetal V2 不含 PanVK/metal2vulkan）；Meson 缓存不可跨目录拷贝，`.local/plj110/work/plj110-metal-render` 路径固定。
- `build/local-source-lock.json` 记录第三方源码快照哈希。
- 设备转储、序列号、Apple 镜像始终留在 git 外。新增输入时同时更新 NOTES §2.2/§2.3 与 `prepare-local.py`。
