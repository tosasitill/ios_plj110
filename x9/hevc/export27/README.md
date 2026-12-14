# Capture27 → HEIC / HEVC QuickTime → ordinary media consumers

App-side export, not a system codec registration. Requires the app to already
own a valid camera session and have consent to capture. No camera startup,
automatic PhotoKit save or global hook is installed by this library.

* On a serial background queue, take a borrowed 420f sample returned by
  `X9Capture27CopySample`. For a still, call `X9WriteHEIC27` with quality
  0…1 and a **new** local .heic file URL in the app's own private directory.
* For video, create an `X9Movie27` with a fresh .mov URL and nominal FPS.
  Pass `X9Movie27Receive` and `(__bridge void *)movie` to `X9HEVC27Create`.
  Retain the movie through drain and finish. Submit each capture sample to
  `X9HEVC27Encode`, then release the caller's sample. Drain with
  `X9HEVC27Finish` even on submission failure. Pass the first nonzero status
  (or zero on success) to `finishWithStatus:completion:` exactly once.
  Only use the file on a successful completion. Do not race another writer.
  A rejected/dropped sample or writer backpressure fails the whole recording;
  discard partial output. The file is video-only, preserves relative SOF PTS
  and adds one nominal frame duration at the tail. No audio, edit, HDR or
  orientation metadata is inferred.
* iOS only: after a successful export, **only on explicit Save to Photos**,
  an app with `NSPhotoLibraryAddUsageDescription` and existing authorized
  `PHAccessLevelAddOnly` can call `X9AddExportToPhotos27` with that new file.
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
x9/hevc/export27/run.sh
x9/hevc/export27/run.sh --timing
x9/hevc/export27/run.sh --timing-uhd
x9/hevc/export27/run.sh --work
DEVELOPER_DIR="$HOME/Downloads/Xcode.app/Contents/Developer" x9/hevc/export27/run.sh --ios
```

Host: macOS CLT with macOS 14.4+ SDK. The test reuses only the existing
Capture27 test transport (synthetic two-tone RAW10 and clocks); real ISP,
CoreVideo, VT, Core Image, AVAssetWriter, ImageIO and AVAssetReader. No
personal content or hardware device. New gitignored output directory on each
run. It checks file type and still pixels, 12 decoded 1080p video frames,
timestamps and luma, plus rejection of wrong suffix, overwrite, repeated
finish and frame loss. This is not a performance or real sensor test.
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
