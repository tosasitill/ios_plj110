# iOS 27 硬盘日志提取与离线解码

设备操作限制见 [AGENTS.md](../../AGENTS.md) 第 5、6 节。

- 串口说不清或 USB 日志提前中断时，在 Android 下只读提取 iOS 27 硬盘日志（详见 [NOTES.md](../../NOTES.md) §3.1）：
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
