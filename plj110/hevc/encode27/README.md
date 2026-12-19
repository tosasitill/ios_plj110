# 420f camera samples → HEVC / HEIC

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

## Mac 回读结果 · 2026-12-15

在 1080p 和 4K 两种尺寸下，[合成图案测试](run.sh) 每种都通过了 **120 帧 HEVC**
和 **11 张 HEIC** 的像素检查。VideoToolbox 报告两组 HEVC 均使用 Mac 的硬件编码器。
视频不按实时速率送入，吞吐量不能当成手机录像帧率。下面的轮询对照是另一次实验；
其中 4K 的进程总 CPU 时间反而增加，不能据此宣称省电。

文件封装与读取见 [export27](../export27/README.md)。r94 未采集到手机相机帧，
没有 PLJ110 镜头到文件的实测结果。

## App-side encoder API

Opt-in app-side public APIs, not a global registration, installer, camera session
or muxer. Link `encode27.m` with ARC and the frameworks in `build-ios.sh`.
Call on a serial capture queue with an autorelease pool per iteration:

* Call `PLJ110HEVC27Create` once per format. For each successful
  `PLJ110Capture27CopySample`, submit that sample directly to `PLJ110HEVC27Encode`,
  then release the caller's reference. No RGB staging or synthetic duration.
  Keep timestamps increasing. Handle capture backpressure rather than spinning;
  VT may hold input frames. The potentially asynchronous callback owns neither
  its context nor its compressed sample. Retain output if needed after return.
  Submit to a muxer in callback order; check callback errors and dropped frames.
  Drain with `PLJ110HEVC27Finish` before releasing any callback state.
* In an explicitly selected photo mode, the [photo preview adapters](../export27/README.md)
  call `PLJ110HEIC27Prepare` after success. Preparation is submitted only once per
  process. The cache holds at most one context; after eviction, the next real
  export lazily recreates it. No dummy images or background capture.
* For an individual still, pass the same capture sample to
  `PLJ110HEIC27CopyData` and release the returned bytes when done. The cached CI
  context exports 8-bit sRGB HEIC, not HDR/auxiliary tracks or camera metadata.
  A failed export returns NULL. Availability depends on the host system.
* Errors are not a reason to silently substitute a different codec. This code
  doesn't patch a system process, provide an MT6993 codec driver, write to
  Photos or claim that Camera already calls it.

From repository root:

```sh
plj110/hevc/encode27/run.sh
plj110/hevc/encode27/run.sh --no-hw   # macOS: request hardware-disabled HEVC, 1080p
DEVELOPER_DIR=/path/to/Xcode.app/Contents/Developer plj110/hevc/encode27/build-ios.sh
```

Each host case runs in a new process. Three-buffer 420f IOSurface pool, moving
luma boundary and red stripe, nominal 30 Hz timestamps, submitted **unpaced**.
HEVC measures 120 frames including generation, pool waits and final drain, but
not session startup or decoding. First and nearest-rank latency are submit to
callback, not capture to display. Peak RSS is the process high-water mark before
decoding, including retained compressed samples, not system-wide codec memory.
After timing, the public system decoder checks dimensions, timestamps, luma
and chroma of every sample. No frame-count-only passes. Hardware field comes
from VT's readback (1 yes, 0 no, -1 unknown); requesting no hardware does not
prove a software path if readback is unknown.

HEIC measures synchronous encode only (quality 0.9); report first call and
nearest-rank median and maximum of the next ten. Decode all eleven at full
size, draw and check colors. Peak RSS here includes image readback. This is a
simple synthetic workload, not a quality, sustained thermal or device test.

## Bounded producer and CPU comparison

Apps that **own** a CVPixelBufferPool may link `pool27.m` (ARC) and create
one `PLJ110InputPool27` with a fixed limit before allocating. Use one producer,
keep the same limit and don't preallocate more buffers than that limit. Call
`acquire:until:` off the UI thread with a finite dispatch deadline and release
the returned pixel normally. A threshold timeout returns
`kCVReturnWouldExceedAllocationThreshold`; drop or defer work, don't busy
retry. Buffer availability is a notification, not ownership. There is no
need for a second pool when the camera already owns the samples; this is
not wired into its private pool or a system service.

`plj110/hevc/encode27/run.sh --compare` runs three interleaved pairs per size
with identical VT settings, synthetic images, timestamp checks and 3-buffer
limit. Only the baseline waits by polling at 100 µs. `polls` counts manual
backoffs, **not** OS wakeups. Process CPU from after VT startup through drain
includes callbacks and sample preparation. `nonfill_cpu_ms` subtracts the
producer thread's input fill, lock/unlock and sample construction, leaving
pool acquisition, waiting overhead and encoder-side process work; this is
not codec-only CPU, system CPU, GPU load or energy. HEIC warm CPU averages
the ten synchronous export calls, excluding input creation and readback.

M4 macOS 27.2.1, 120 frames per process, medians over three runs, polling →
events. These synthetic results report tradeoffs rather than a speedup:

| Metric | 1920×1080 | 3840×2160 |
|---|---:|---:|
| Manual backoffs | 4,997 → 0 | 14,361 → 0 |
| Non-fill process CPU (ms) | 43.37 → 28.59 | 70.67 → 47.72 |
| Total process CPU (ms) | 66.84 → 54.72 | 146.29 → 165.75 |
| Throughput (fps) | 159.49 → 157.39 | 58.13 → 57.92 |
| Callback P95 (ms) | 30.35 → 30.54 | 51.42 → 51.75 |
| Peak RSS before decoding (MiB) | 40.78 → 40.97 | 67.58 → 67.73 |

All 1,440 frames passed the pattern checks. The 4K process CPU including
generation **rose**, despite lower non-fill CPU. The comparison does not
establish a power reduction. An experimental 8-bit sRGB intermediate for
4K HEIC did not produce a clear gain (warm medians 55.49 vs 55.34 ms,
CPU per image 14.68 vs 14.60 ms, three runs each); not adopted.
