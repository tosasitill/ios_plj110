# 24A446：区分已卸载占位项、待装包和实际应用

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

## 如何判断“已卸载”（2026-12-15）

- **安装状态**：r93 有 23 个可识别的系统 App 既订阅了安装进度，又被标记为已卸载。早期 r47 已把这批应用识别为不完整。不能只靠重绘图标解决，也不能推断用户删除了它们。
- **存储容量**：r94 启动时，32 GiB 可写 APFS 容器约有 20.69 GiB 空闲。这个数不能解释另一轮安装时的空间情况，也不等于设置页显示的可用容量。[容量诊断](../../plj110/kernel/src/bsd/kern/plj110_storage_capacity.inc)分别查询根目录、`/private/var` 和 `/private/var/db`，区分空闲块和可用块；[主机测试](../../plj110/tools/test_plj110_storage_capacity.c)还覆盖只读上层和查询失败。
- **壁纸与桌面**：壁纸库迁移失败和页面初始化断言由独立的 [PosterBoard 报告](../../plj110/tools/ios27_poster_report.py)检查，不计入 App 卸载数量。r94 没有覆盖壁纸点击，无法据此判定页面已恢复。

## 离线复核

以下只读检查不连接手机，不读账号或应用数据，不修改安装登记、签名、缓存及权限。主机运行：

```sh
python3 -IB plj110/tools/ios27_app_inventory.py \
  --archive plj110/out/ios27-r93-extract/r93.logarchive \
  --earlier-d22-archive plj110/out/ios27-r47-offline/r47.logarchive \
  --usb .local/plj110/logs/ios27-nmv2-perf-r93-usb.txt \
  --usb .local/plj110/logs/ios27-data-cam-r94-usb.txt
python3 -IB -m unittest discover -s plj110/tools -p 'test_ios27*.py' -q
```

**实际记录。** r93 归档（同一启动，5 个文件、2,617 个 ZBM 块）在归档时间 24.217–24.219 秒依次出现 250 次加入应用、24 次加入占位项。随后有 24 次订阅安装进度，36.267–36.270 秒有 24 次被最近使用列表忽略为 offloaded。后两组各有 23 个不同的、完整可读的 Apple 命名空间标识，交集 23。这两组各限于已知的单参数公开布局，每组余下一条不计入。没有把小组件占位、渲染计数、普通路径查找失败等同于卸载。另有 9 次应用记录没有 bundleExecutable；不能据此说有 9 个应用的可执行文件已删除，或把它们归给那 23 项。

**同一批标识何时出现？** 新增参数只接受 24A446 的早期 D22AP 记录（当时的板型标签，不是另一台手机）。r47、r93 必须分别通过整批单次启动与固定共享缓存校验。只在内存里比较完整公开标识，不拼接两轮时间轴。r47 归档有 5 个文件、3,601 个 ZBM 块，时间均为该归档自己的连续秒：

|r47 时间|实际信号|在 r93 同时被标记 offloaded 的条目|
|---|---|---|
|34.589–35.063 秒起|开始枚举 MobileInstallation，应用库收到占位项并订阅安装进度|首次“将卸载”通知（36.447 秒）和因恢复文件而新建空库（38.063 秒）前已有 22 个不同标识订阅进度|
|38.063 至 69.565 秒|新建空库后，首次观察到数据库重建通知前，LaunchServices 明确把占位包判为不完整|23 个不同标识全部出现。20 条观察者通知不等于重建 20 次，82 条“不完整”记录也不等于 82 个 App|
|71.012–86.104 秒|另出现一次由完整登记降为占位的日志；存在一个可核对的进度订阅后报安装失败的条目|1 个标识。降级日志本身无可核对标识，不能用时间相邻证明它和失败条目是同一笔交易|

因此，多数条目**在这轮重建和卸载预告以前**已有安装进度订阅，重建期间又被识别为不完整。更换板型标签后同一组标识仍被过滤。不能据此断言某人卸载过应用，也不应建议反复清 LaunchServices 缓存。没有与每个标识对应的安装器终态或实物包核对结果。

**迁移证据。** r47 已留存的迁移偏好把 LastSystemVersion 和处置版本都记为 24A446；它们是项目 0045 预置的偏好，不是 SystemAppMigrator 完成回执。r93、r94 各有一次启动 datamigrator、installcoordinationd 和 installd 的记录。只见偏好助手返回零也可能是此前已有标记，不代表当轮执行了迁移。应区分“调用过守护进程”和“每个包已完成安装”。

**范围。** 能说明系统把部分条目视作未完整安装，而非仅图标画错。不能由此确定谁曾删除过应用、为何发生转变或当时是否空间不足。记录不包含逐项发起安装和成功回执。r94 只核对了 USB 证据，没有用 r93 的应用数量冒充 r94 的实测值。

**卷不是应用清单。** 两轮 USB 都有 OS、SystemCryptex 完成挂载，也都各有一次 App cryptex 下 webinspectord、webbookmarksd 的缺执行文件报告。D93AP BuildManifest 的 Cryptex1,AppOS 与 Cryptex1,SystemOS 是两个不同组件；当前 plj110/tools/ios27_root_manifest.py 只配置 OS 和 SystemOS。App 层缺口需单独核对，不能外推它包含所有被标记的应用。不要把只读上层的容量当作可写目录的容量。

**应优先核对的分叉。** 项目记录 r34 的 /private/var/staged_system_apps 约有 408 MiB，随后根容器扩至 32 GiB；没有同一批待装包迁移成功的证明。UniXNU 固定版本 7b12379 的 staged-system-apps 说明描述的是较早版本 21H461 的首次迁移，不能当成 24A446 适配或本机故障结论。其同版本号 iPadOS profile 只给出 OS 和可选 SystemOS 两只窗口。

如果已有同次启动的独立离线目录副本，可加 `--snapshot /path/to/copied-tree` 按以下层分别统计与 offloaded 标识匹配的 Info.plist 以及指向非空普通文件的 CFBundleExecutable 数。只看直接的 .app 子目录，容器另外接受一级 UUID 目录；不解析安装包和符号链接，不输出应用名、标识或路径。

- System/Library/AppPlaceholders 是图标/占位候选，不算安装完成。
- private/var/staged_system_apps 若有包且可执行文件存在，但实际应用目录无匹配，先查系统首次迁移和安装协调服务的完成/失败回执。复制完根卷不等于完成安装。
- Applications、private/var/containers/Bundle/Application 或 System/Cryptexes/App/Applications 有对应包且文件非空时，仍需核实系统可见路径、官方校验与安装提交/登记是否完成。不能据此直接改标记。
- 目录缺失、符号链接、未收集或其他格式均属未核实。没有可用载荷时需要匹配的完整官方组件或受支持的重新安装；重画图标不能补回程序。

本次没有这样的完整目录副本，未做迁移或恢复操作，也未证明 App Store 下载恢复。报告只产生聚合计数，安装状态及根因保留 unverified。
