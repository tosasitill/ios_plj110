# HEVC / HEIF 应用内首次接入（iOS 17+）

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

只处理调用方有权读取的本地、无保护媒体。新入口直接调用系统框架，不链接老版
20H392 注册库，不访问设备节点，不在系统中注册解码器。旧的专用硬解接口仍要求
原有能力，不能把新入口的成功记为 VCP、系统相册或全局播放验收。
相机旧日志中的 software HEVC registration 是编码器注册，不是解码证据。

## 接入自有应用

```sh
export DEVELOPER_DIR="$HOME/Downloads/Xcode.app/Contents/Developer"
python3 -I plj110/hevc/build.py --developer-dir "$DEVELOPER_DIR" --system-client --out "$out"
```

使用新的输出目录。静态链接 libPLJ110SystemDecode.a，包含 system_decode.h；
链接 Foundation、CoreMedia、CoreVideo、CoreGraphics、VideoToolbox、ImageIO。
使用渲染模块还需 system_render.h、CoreImage、Metal。这个目标只交叉编译 arm64；另生成使用 AVFoundation 读取文件的 sysdecode 诊断客户端。
不部署或安装。不能与 --embed 混用。

- HEVC：传入 AVAssetReaderTrackOutput（outputSettings 为 nil）给出的压缩 hvc1，
  略过零样本标记。在串行后台队列以首帧格式调用 PLJ110SystemCreateHEVC 一次。
  每个单样本包调用 PLJ110SystemCopyHEVCFrame。保留原 PTS，输出按解码顺序返回；
  含 B 帧时不能按回调到达顺序直接播放。只读使用结果后 CVPixelBufferRelease。
  换流、改变格式或出错先 VTDecompressionSessionInvalidate，再 CFRelease。
  只接收各边不超过 4096 的画面，允许普通双平面 8/10 位、全/视频范围。
  不把 10 位强制变成 8 位，也不承诺每个平台的输出位深。以实际 FourCC 为准。
- 默认模式让系统选择；明确禁用硬件时 [EnableHardwareAcceleratedVideoDecoder](https://developer.apple.com/documentation/videotoolbox/kvtvideodecoderspecification_enablehardwareacceleratedvideodecoder)
  为 false，不自行注册或包含软解实现。系统仍须提供可用解码器。要换策略时，
  从独立随机访问点重新开始，不在已有帧链中偷换解码器。
- HEIF：PLJ110SystemCopyHEIFPreview 接收文件 URL，PLJ110SystemCopyHEIFDataPreview
  接收调用期间不可变的 CFData。按 [ImageIO 主图索引](https://developer.apple.com/documentation/imageio/cgimagesourcegetprimaryimageindex(_:))
  解码 HEIC/HEIF 主图预览，应用方向，最长边上限由调用者指定（1–4096）。
  结果由调用方 CGImageRelease。不是深度、增益图、动图、HDR 或无损导出接口。

## 主机检验与计时

macOS Command Line Tools，仓库根目录，d 为新的 plj110/out 子目录。
只有可选的测试素材生成依赖本机 ffmpeg（含 libx265）及 sips；不读取用户媒体。
```sh
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
export SDKROOT="$DEVELOPER_DIR/SDKs/MacOSX.sdk"
mkdir -p "$d"
xcrun clang -O3 -fblocks -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework AVFoundation -framework CoreGraphics -framework ImageIO -framework Metal -framework CoreImage plj110/hevc/system_{decode,decode_ctl,render,render_probe}.m -o "$d/sysdecode"
python3 -I plj110/hevc/test_system_decode.py "$d/sysdecode" "$d/test"
```

sysdecode 的 hevc、hevc-software、heif 子命令各接一个本地路径。测试检查两类视频
每条各 60 帧、每帧两平面可读、首帧尺寸/格式/亮度采样、HEIC 主图抽样和 PNG 拒绝。
硬件状态来自会话查询；查询失败显示 unknown 并输出错误码，不从速度倒推。
first_ms 从打开资源到首帧可读；through_eof_ms 到读完流；warm_mean_ms、
warm_max_ms 仅为首帧之后同步取帧耗时，不计解封装、CPU 锁、显示或调度。
draw_ms 从打开 HEIC 到主图预览画到 32×32 灰度上下文。进程启动不在上述窗口内。
只对照同一素材和执行环境，切勿把 Mac 单次计时换算为 PLJ110 播放帧率。

## 公开应用内渲染：Core Image → Metal

调用方创建一个 PLJ110SystemRenderer，在后台串行队列复用。目标为同一 Metal 设备、
同尺寸、非 framebufferOnly、可读写的 BGRA8Unorm 二维纹理（建议 usage 同时包含
shaderRead、shaderWrite、renderTarget）。renderPixel 接收已解码的 NV12/P010，
renderImage 接收已解码的 CGImage。上层可直接采样生成的纹理；它是 sRGB SDR
预览，不是 HDR 输出。视频样本按解码顺序到达，应用仍须根据 PTS 排序和显示，
在下游完成读取前不得复写目标。诊断端同步等待，不排队播放，不代表屏幕显示。

使用同一 MTLCommandQueue 创建 CIContext，关闭中间图缓存。渲染入口不锁定视频
CPU 平面、不自行拷贝像素；Core Image 内部是否另行转换或复制未知。仅当
[CIRenderTask 完成](https://developer.apple.com/documentation/coreimage/cirendertask/waituntilcompleted%28%29)
才同步回调 PLJ110RenderedTexture，报告本次尺寸、实际输入 FourCC（CGImage 为 0）、
纹理格式、CI 核函数时间。首次成功前不发布；渲染失败撤回，恢复后可再发布。
解码失败、终止或释放前调用方必须调用 close 撤回并结束。回调期间不可重入，
快照不可跨会话缓存。不是机器级、系统级或硬解能力；没有宿主时不宣告支持。

sysdecode 原有三个子命令在文件名后追加 --metal 可选渲染。--metal-rebuild
仅用于同后端逐帧重建的对照，不是旧版本实测。首个目标纹理抽样绿色通道，
其余按任务完成和回调核对，不读取整帧。配合上文生成的 test 目录运行：

```sh
xcrun clang -O2 -fblocks -fobjc-arc -Wall -Wextra -Werror -fsanitize=address,undefined -framework Metal -framework CoreImage -framework Foundation -framework CoreVideo -framework CoreGraphics plj110/hevc/{system_render,test_system_render}.m -o "$d/render-test" && "$d/render-test"
python3 -I plj110/hevc/test_render_probe.py "$d/sysdecode" "$d/test" --compare
```

--compare 以 60 帧素材交替顺序各跑 3 次，报告各次统计量的中位数。warm_render_ms
是首帧后 59 次渲染调用的平均墙钟耗时，含必要创建和等待，不含解码、读回与销毁；
ci_kernel_ms 仅为 CI 报告的同区间平均核函数时间，不代表整机 GPU 利用率。
through_eof_ms 包括打开文件到读完及渲染等待。cpu_ms 是同一进程从探针就绪到
结束的用户和系统 CPU 毫秒数，不计独立系统服务；peak_rss_MiB 是该进程峰值，
不是设备总内存或 GPU 占用。无功耗、热稳态或手机计时结论。
