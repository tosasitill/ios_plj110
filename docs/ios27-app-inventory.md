# 24A446：区分已卸载占位项、待装包和实际应用

以下只读检查不连接手机，不读账号或应用数据，不修改安装登记、签名、缓存及权限。主机运行：

```sh
python3 -IB x9/tools/ios27_app_inventory.py \
  --archive x9/out/ios27-r93-extract/r93.logarchive \
  --usb .local/x9/logs/ios27-nmv2-perf-r93-usb.txt \
  --usb .local/x9/logs/ios27-data-cam-r94-usb.txt
python3 -IB -m unittest discover -s x9/tools -p 'test_ios27*.py' -q
```

**实际记录。** r93 归档（同一启动，5 个文件、2,617 个 ZBM 块）在归档时间 24.217–24.219 秒依次出现 250 次加入应用、24 次加入占位项。随后有 24 次订阅安装进度，36.267–36.270 秒有 24 次被最近使用列表忽略为 offloaded。后两组各有 23 个不同的、完整可读的 Apple 命名空间标识，交集 23。只有这两种单参数公开布局参与去重，每组余下一条不计入。没有把小组件占位、渲染计数、普通路径查找失败等同于卸载。另有 9 次应用记录没有 bundleExecutable；不能据此说有 9 个应用的可执行文件已删除，或把它们归给那 23 项。

**范围。** 能说明系统把部分条目视作未完整安装，而非仅图标画错。不能由此确定谁曾删除过应用、为何发生转变或当时是否空间不足。记录不包含逐项发起安装和成功回执。r94 只核对了 USB 证据，没有用 r93 的应用数量冒充 r94 的实测值。

**卷不是应用清单。** 两轮 USB 都有 OS、SystemCryptex 完成挂载，也都各有一次 App cryptex 下 webinspectord、webbookmarksd 的缺执行文件报告。D93AP BuildManifest 的 Cryptex1,AppOS 与 Cryptex1,SystemOS 是两个不同组件；当前 x9/tools/ios27_root_manifest.py 只配置 OS 和 SystemOS。App 层缺口需单独核对，不能外推它包含所有被标记的应用。不要把只读上层的容量当作可写目录的容量。

**应优先核对的分叉。** 项目记录 r34 的 /private/var/staged_system_apps 约有 408 MiB，随后根容器扩至 32 GiB；没有同一批待装包迁移成功的证明。UniXNU 固定版本 7b12379 的 staged-system-apps 说明描述的是较早版本 21H461 的首次迁移，不能当成 24A446 适配或本机故障结论。其同版本号 iPadOS profile 只给出 OS 和可选 SystemOS 两只窗口。

如果已有同次启动的独立离线目录副本，可加 `--snapshot /path/to/copied-tree` 按以下层分别统计与 offloaded 标识匹配的 Info.plist 以及指向非空普通文件的 CFBundleExecutable 数。只看直接的 .app 子目录，容器另外接受一级 UUID 目录；不解析安装包和符号链接，不输出应用名、标识或路径。

- System/Library/AppPlaceholders 是图标/占位候选，不算安装完成。
- private/var/staged_system_apps 若有包且可执行文件存在，但实际应用目录无匹配，先查系统首次迁移和安装协调服务的完成/失败回执。复制完根卷不等于完成安装。
- Applications、private/var/containers/Bundle/Application 或 System/Cryptexes/App/Applications 有对应包且文件非空时，仍需核实系统可见路径、官方校验与安装提交/登记是否完成。不能据此直接改标记。
- 目录缺失、符号链接、未收集或其他格式均属未核实。没有可用载荷时需要匹配的完整官方组件或受支持的重新安装；重画图标不能补回程序。

本次没有这样的完整目录副本，未做迁移或恢复操作，也未证明 App Store 下载恢复。报告只产生聚合计数，安装状态及根因保留 unverified。
