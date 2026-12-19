# Capture27 → HEIC / HEVC QuickTime → ordinary media consumers

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

## Mac 文件回读 · 2026-12-15

[离线测试](run.sh) 以合成 RAW10 输入 [Capture27](../../camera/README.md)。
1080p HEIC 的八色条回读最大通道误差为 **2/255**（测试上限 5/255）。
仅含视频的 HEVC MOV **12/12 帧**通过像素、时间戳和色彩标记检查。
已失效的采集请求不生成文件；调用方已保留的样本在停止和重开会话后仍可导出。

r94 的真机相机流没有启动。这些结果不验证镜头色彩、手机编解码、系统相册写入
或壁纸显示。[编码器](../encode27/README.md) 的独立测试与这里的文件回读分开计数。

## App-side export API

App-side export, not a system codec registration. Requires the app to already
own a valid camera session and have consent to capture. No camera startup,
automatic PhotoKit save or global hook is installed by this library.

* For photo mode only, include `photo_capture27.h` and link the standalone
  Capture27 and export libraries. Open the authorized session normally;
  use `PLJ110EnqueuePhotoPreview27` or `PLJ110CopyPhotoPreview27` for its preview.
  After a successful preview, they asynchronously prepare one shared,
  evictable Core Image context. This does not capture a photo, retain frames,
  change the pool limit or delay Stop. For a shot, take a **fresh** sample.
  A shot without preview still works synchronously. A shot racing preparation
  waits for the same context. Leave preview-only or movie clients unchanged.
* On a serial background queue, take a borrowed 420f sample returned by
  `PLJ110Capture27CopySample`. For a still, call `PLJ110WriteHEIC27` with quality
  0…1 and a **new** local .heic file URL in the app's own private directory.
* For video, create an `PLJ110Movie27` with a fresh .mov URL and nominal FPS.
  Pass `PLJ110Movie27Receive` and `(__bridge void *)movie` to `PLJ110HEVC27Create`.
  Retain the movie through drain and finish. Submit each capture sample to
  `PLJ110HEVC27Encode`, then release the caller's sample. Drain with
  `PLJ110HEVC27Finish` even on submission failure. Pass the first nonzero status
  (or zero on success) to `finishWithStatus:completion:` exactly once.
  Only use the file on a successful completion. Do not race another writer.
  A rejected/dropped sample or writer backpressure fails the whole recording;
  discard partial output. The default file is video-only, preserves relative SOF PTS
  and adds one nominal frame duration at the tail. No audio, edit, HDR or
  orientation metadata is inferred.
* For explicitly authorized audio, use the separate `withAudio:YES` initializer.
  Call `beginAtVideoPTS:` before the first video submission. Append packed
  PCM16 or Float32 (mono/stereo, 44.1/48 kHz) on the same clock via `appendAudio:`. AAC
  encoding is handled by AVAssetWriter. Invalid or missing audio, a gap
  beyond one sample, a mid-recording input format change, or missing
  tail audio beyond one video period fails the recording. Audio that extends
  beyond the video's end is accepted only within 250 ms and trimmed to
  the video time range. AAC output is mono at 48 kHz. A separate host check
  using a synthesized tone verified 19,200 decoded PCM samples and the
  video/audio timestamps, and rejected missing audio and an eight-sample gap.
  The default `run.sh` checks the video-only path. For per-mode offline codec and
  lifecycle checks, see [the camera matrix](../../camera/README.md).
* iOS only: after a successful export, **only on explicit Save to Photos**,
  an app with `NSPhotoLibraryAddUsageDescription` and existing authorized
  `PHAccessLevelAddOnly` can call `PLJ110AddExportToPhotos27` with that new file.
  Keep the file stable through completion. No read access or library search,
  authorization request, automatic retries, deletion or moving the original.
  The completion may run off main. An app must handle user authorization
  itself. This opt-in call was **linked only**, never run against any library.
  A successful PhotoKit change would not prove the system can display it.
* A system reader still has to supply a functioning HEVC / HEIF decoder.
  Custom Camera, Photos or Wallpaper services do not automatically discover
  this library. Neither signed app deployment nor PLJ110 playback was tested.

From the repository root:

```sh
plj110/hevc/export27/run.sh
plj110/hevc/export27/run.sh --timing
plj110/hevc/export27/run.sh --timing-uhd
plj110/hevc/export27/run.sh --work
plj110/hevc/export27/run.sh --first-photo
DEVELOPER_DIR=/path/to/Xcode.app/Contents/Developer plj110/hevc/export27/run.sh --ios
```

Host: macOS CLT with macOS 14.4+ SDK. The test reuses only the existing
Capture27 test transport (synthetic two-tone RAW10 and clocks); real ISP,
CoreVideo, VT, Core Image, AVAssetWriter, ImageIO and AVAssetReader. No
personal content or hardware device. New gitignored output directory on each
run. It checks file type and still pixels, 12 decoded 1080p video frames,
timestamps and luma, plus rejection of wrong suffix, overwrite, repeated
finish and frame loss. A simulated RAW wait racing sensor retirement also
checks that a failed request produces no file, while an explicitly retained
1080p sample still exports and decodes after Stop and a 720p front-camera
reopen. This is not a performance or real sensor test.
The 420f input carries BT.601 matrix coefficients, BT.709 primaries and sRGB
transfer. These are also set on the HEVC compression session: input tags alone
left HD MOV decoding as BT.709 matrix and transfer on the test Mac. All decoded
samples must retain the three tags. A separate synthetic eight-bar BGGR RAW10
test checks HEIC patch centres after ImageIO decode to sRGB at quality 0.9
(maximum absolute error ≤5 per 8-bit channel). It tests the colour pipeline,
not physical sensor calibration, white balance under real light or visual quality.
The iOS 17+ target links an independent arm64 library, not a plugin install.

`--timing` is an independent macOS host benchmark (-O3). It uses the same
prebuilt 4096×3072 chart, memory transport, 1080p output and quality 0.9.
`--timing-uhd` changes only the output to 3840×2160 (full demosaic).
After three warm-ups, 21 new sessions report p50/p95 wall time: StartFormat
alone; StartFormat through the first CopySample; the next CopySample through
HEIC data; and just that HEIC encode. Colour and timestamp checks, fixture
construction, decode and teardown are outside the intervals. These are warm
process timings, not sensor start, visible preview, storage or PhotoKit latency.

`--work` drives the public preview entry point with the memory camera and a
test-only demand probe. At 1080p with nominal 30 Hz timestamps (unpaced), it
counts RAW reads, ISP renders and submissions for 30 requests with demand,
no demand and demand withdrawn during a read. Wall and process CPU time are
means per request, not measurements of device power, sensor or display cost.

`--first-photo` starts a separate process per trial: no-preview immediate,
one-preview unpaced overlap, then three-preview lazy/prepared/prepared/lazy.
The latter target a first request at 100 ms from StartFormat, with 30 Hz
synthetic SOFs, 1080p and quality 0.9. Compare both request→HEIC and
StartFormat→HEIC to see work moved into preview. Each trial logs the first
sample, the median of five subsequent unpaced shots, and the decoded RGBA
checksum for same-host comparisons. No process launch, chart creation, decode,
file or Photos save is charged to the request. These are not device timings.
