# HEVC / HEIF 应用内首次接入（iOS 17+）

只处理调用方有权读取的本地、无保护媒体。新入口直接调用系统框架，不链接老版
20H392 注册库，不访问设备节点，不在系统中注册解码器。旧的专用硬解接口仍要求
原有能力，不能把新入口的成功记为 VCP、系统相册或全局播放验收。
相机旧日志中的 software HEVC registration 是编码器注册，不是解码证据。

## 接入自有应用

```sh
export DEVELOPER_DIR="$HOME/Downloads/Xcode.app/Contents/Developer"
python3 -I x9/hevc/build.py --developer-dir "$DEVELOPER_DIR" --system-client --out "$out"
```

使用新的输出目录。静态链接 libX9SystemDecode.a，包含 system_decode.h；
链接 Foundation、CoreMedia、CoreVideo、CoreGraphics、VideoToolbox、ImageIO。
这个目标只交叉编译 arm64；另生成使用 AVFoundation 读取文件的 sysdecode 诊断客户端。
不部署或安装。不能与 --embed 混用。

- HEVC：传入 AVAssetReaderTrackOutput（outputSettings 为 nil）给出的压缩 hvc1，
  略过零样本标记。在串行后台队列以首帧格式调用 X9SystemCreateHEVC 一次。
  每个单样本包调用 X9SystemCopyHEVCFrame。保留原 PTS，输出按解码顺序返回；
  含 B 帧时不能按回调到达顺序直接播放。只读使用结果后 CVPixelBufferRelease。
  换流、改变格式或出错先 VTDecompressionSessionInvalidate，再 CFRelease。
  只接收各边不超过 4096 的画面，允许普通双平面 8/10 位、全/视频范围。
  不把 10 位强制变成 8 位，也不承诺每个平台的输出位深。以实际 FourCC 为准。
- 默认模式让系统选择；明确禁用硬件时 [EnableHardwareAcceleratedVideoDecoder](https://developer.apple.com/documentation/videotoolbox/kvtvideodecoderspecification_enablehardwareacceleratedvideodecoder)
  为 false，不自行注册或包含软解实现。系统仍须提供可用解码器。要换策略时，
  从独立随机访问点重新开始，不在已有帧链中偷换解码器。
- HEIF：X9SystemCopyHEIFPreview 接收文件 URL，X9SystemCopyHEIFDataPreview
  接收调用期间不可变的 CFData。按 [ImageIO 主图索引](https://developer.apple.com/documentation/imageio/cgimagesourcegetprimaryimageindex(_:))
  解码 HEIC/HEIF 主图预览，应用方向，最长边上限由调用者指定（1–4096）。
  结果由调用方 CGImageRelease。不是深度、增益图、动图、HDR 或无损导出接口。

## 主机检验与计时

macOS Command Line Tools，仓库根目录，d 为新的 x9/out 子目录。
只有可选的测试素材生成依赖本机 ffmpeg（含 libx265）及 sips；不读取用户媒体。
```sh
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
export SDKROOT="$DEVELOPER_DIR/SDKs/MacOSX.sdk"
mkdir -p "$d"
xcrun clang -O3 -fblocks -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework AVFoundation -framework CoreGraphics -framework ImageIO x9/hevc/system_decode{,_ctl}.m -o "$d/sysdecode"
python3 -I x9/hevc/test_system_decode.py "$d/sysdecode" "$d/test"
```

sysdecode 的 hevc、hevc-software、heif 子命令各接一个本地路径。测试检查两类视频
每条各 60 帧、每帧两平面可读、首帧尺寸/格式/亮度采样、HEIC 主图抽样和 PNG 拒绝。
硬件状态来自会话查询；查询失败显示 unknown 并输出错误码，不从速度倒推。
first_ms 从打开资源到首帧可读；through_eof_ms 到读完流；warm_mean_ms、
warm_max_ms 仅为首帧之后同步取帧耗时，不计解封装、CPU 锁、显示或调度。
draw_ms 从打开 HEIC 到主图预览画到 32×32 灰度上下文。进程启动不在上述窗口内。
只对照同一素材和执行环境，切勿把 Mac 单次计时换算为 X9 播放帧率。
