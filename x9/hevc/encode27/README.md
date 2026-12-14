# 420f camera samples → HEVC / HEIC

Opt-in app-side public APIs, not a global registration, installer, camera session
or muxer. Link `encode27.m` with ARC and the frameworks in `build-ios.sh`.
Call on a serial capture queue with an autorelease pool per iteration:

* Call `X9HEVC27Create` once per format. For each successful
  `X9Capture27CopySample`, submit that sample directly to `X9HEVC27Encode`,
  then release the caller's reference. No RGB staging or synthetic duration.
  Keep timestamps increasing. Handle capture backpressure rather than spinning;
  VT may hold input frames. The potentially asynchronous callback owns neither
  its context nor its compressed sample. Retain output if needed after return.
  Submit to a muxer in callback order; check callback errors and dropped frames.
  Drain with `X9HEVC27Finish` before releasing any callback state.
* For an individual still, pass the same capture sample to
  `X9HEIC27CopyData` and release the returned bytes when done. The cached CI
  context exports 8-bit sRGB HEIC, not HDR/auxiliary tracks or camera metadata.
  A failed export returns NULL. Availability depends on the host system.
* Errors are not a reason to silently substitute a different codec. This code
  doesn't patch a system process, provide an MT6993 codec driver, write to
  Photos or claim that Camera already calls it.

From repository root:

```sh
x9/hevc/encode27/run.sh
x9/hevc/encode27/run.sh --no-hw   # macOS: request hardware-disabled HEVC, 1080p
DEVELOPER_DIR=/path/to/Xcode.app/Contents/Developer x9/hevc/encode27/build-ios.sh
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
