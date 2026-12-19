# PLJ110 · HEVC 视频与 HEIF 图像

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

> **状态更新 · 2026-12-18 r2156：** 真机 HEVC/HEIF 硬解 ready=0，缺 MM-SMMU authority，不用 stub 伪造授权。下文 Mac 编码/回读结果与真机解码无关。

这里的 iOS 27 接口供应用显式调用。**Mac 能编码、封装并读回测试文件，不表示
PLJ110 已有系统级编解码。** 真机 r94 的[相机流](../camera/README.md)在启动前释放，
这一轮没有来自手机镜头的媒体样本，也未验证系统相册或壁纸使用这些接口。

| 需要做什么 | 从哪里开始 | 已验证的范围 |
| --- | --- | --- |
| 编码 420f 样本 | [encode27](encode27/README.md) | Mac 合成图案，1080p、4K 各回读 120 帧 HEVC 和 11 张 HEIC。 |
| 输出 HEIC 或无声 MOV | [export27](export27/README.md) | Mac 合成 RAW10，1080p 色条最大通道误差 2/255，MOV 的 12 帧均通过校验；未写入相册。 |
| 在自有应用读取、显示媒体 | [系统解码与渲染接口](SYSTEM_DECODE.md) | HEVC 依赖 VideoToolbox，HEIF 主图依赖 ImageIO；调用方可将解码结果送到自己的 Metal 纹理。接口本身不提供全局解码器。 |

前两行是 2026-12-15 的两项独立回归。在仓库根目录用 macOS Command Line Tools
和 macOS 14.4 或更新的 SDK 运行，不需要连接手机或提供个人照片：

```sh
plj110/hevc/encode27/run.sh
plj110/hevc/export27/run.sh
```
