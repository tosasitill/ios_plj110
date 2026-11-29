# Native Metal fast path — Phase 0 measurement (2026-11-29)

Go/no-go gate for the native UIKit/CoreAnimation fast path. No driver code was
written. Labels: **DEVICE** = boot 484 log (`~/484.txt`, `apfs-lockup-r1`,
plugins r289, source `bd6e676c`), **CODE** = read from the tree,
**UPSTREAM** = public pages/repos.

## Verdict

**No-go for now.** In the measured part of the per-frame chain, the
translation layer accounts for about 14% (2.0 of 14.1 ms). The largest items
are elsewhere: the wait for GPU completion, CPU cache maintenance and the CPU
copy on the display path. GPU memory exhaustion and a CPU governor parked at
500 MHz sit on top of that.

The verdict is not final. Encode time before commit (metal2vulkan command
recording) has never been measured. Translation becomes the majority only if
encode exceeds about 10 ms per command buffer; see "Gaps".

## Method

DEVICE, boot 484, 0–348 s, typical user operation, with no scene labels.
Every 2-second window from 20 s on was split by touch input: windows with
an `X9 TOUCH` report in the previous 2.1 s count as **interactive**, the rest
as **non-interactive**. The non-interactive windows still contain animation.
Three counter sets already exist on device, all default-on:

- Frontend: `X9 FRONTEND commit->submit`, per command buffer, from commit to
  the return of `vkQueueSubmit` (metal2vulkan submit plus PanVK).
- Kernel: `X9 RENDER timing`, 7 phase means per job.
- Display: `X9 DISPLAY cadence` / `X9 METRICS`, the CPU copy per presented
  frame, fps and drops.

Script: `python3 -I p0.py ~/484.txt`. It is a one-off and was not committed.

## Numbers (job-weighted means)

| Stage | Interactive | Non-interactive | Owner |
|---|---|---|---|
| Frontend commit→vkQueueSubmit | 2,019 µs / cb (29.3 cb/s) | 1,847 µs | translation layer |
| Kernel pre_cache (CPU clean) | 3,089 µs / job | 2,071 µs | cache maintenance |
| Kernel post_cache | 170 µs | 246 µs | cache maintenance |
| Kernel wait (GPU execution + completion poll) | 5,022 µs | 2,999 µs | GPU / fence |
| Kernel owner+storage+start+retire | 200 µs | 308 µs | kernel |
| Kernel per job total | 8,480 µs (32.8 jobs/s) | 5,624 µs | |
| Display CPU copy per presented frame | 3,552 µs (32.1/s) | 3,686 µs | present path |
| Presented fps, median / p10 | 32.5 / 13.4 | 54.7 / 10.9 | |

Shares of the measured serial chain (interactive, 2.0 + 8.5 + 3.6 = 14.1 ms):

| Item | ms | Share |
|---|---|---|
| Translation layer (commit→submit) | 2.0 | 14% |
| CPU cache maintenance | 3.3 | 23% |
| GPU completion wait | 5.0 | 36% |
| Display CPU copy | 3.6 | 25% |
| Other kernel phases | 0.2 | 1% |

The kernel worker is busy 32.8 × 8.5 ms ≈ 28% of the time, so it is not
saturated. Pre-phase cleans average 41–58 MB per job (`X9 RENDER cache
pre_bytes_avg`).

## Larger problems found along the way (not in scope; recorded only)

1. **GPU memory exhaustion in backboardd** (DEVICE). From about 88 s on, the
   process sits at the 7/8 soft budget, 880–944 MiB.

   `old30s` grows from 457 MiB at 61 s to 868 MiB at 321 s, so the retained
   set is never released. Over the session 3,256 texture creations were
   refused with `OutOfMemory(Device)`:

   - 1,877 planar surface textures
   - 912 ordinary textures
   - 352 linear textures
   - 115 texture-over-buffer

   15 command buffers also failed at `endEncoding`. Every refused texture
   is content CoreAnimation cannot draw through the GPU, so the user sees
   it as stutter. A native path would hit the same allocator and budget.
2. **CPU governor** (DEVICE). In interactive windows 43 of 120 requests are
   500/500/500 MHz. The big and prime clusters stay at 500 MHz in nearly
   every window, against maxima of 2700/3500/4210 MHz.

   This slows the frontend, cache maintenance and the display copy alike.
   Scheduler policy v2 (`x9sched`) exists but defaults to 0.
3. **Upstream drift** (UPSTREAM). Our tree is steelbrain/metal2vulkan at
   `963f0e64` (2026-11-05). Upstream master `89fb4207` (2026-11-27) is 7,961
   commits ahead.

## metal2vulkan lineage (CODE, targeted reads)

`.local/x9/work/x9-metal-render/metal2vulkan-963f-gpu-m3` has
`origin = https://github.com/steelbrain/metal2vulkan.git`, HEAD `963f0e64`.
It is the same project, not a fork with a separate history. On top, the
stamp `.x9-patches-applied` records 35 patches, as defined by
`x9/build/scripts/build-general-metal.py`:

- AdrenoMetal `ce63701`: 25 patches (`x9/build/third_party/metal2vulkan-963f/adrenometal-ce63701/SERIES`).
- AdrenoMetal `20be9f9`: 4 patches.
- Ours, `0100`–`0105`: local changes, the UniXNU compute shadow fast path,
  shared zero buffers, the render heap cache, test fixtures and heap aging.

The working tree differs from HEAD by 124 files, +4,442/−695. By files
changed, runtime is 52%, `lower` 15% and `pipeline` 11%. Three further
patches from `third_party/metal2vulkan-pan205` (0023/0025/0026) are applied
at build time.

## Upstream checks (what was read)

- `github.com/brunostjohn/ios-on-switch-lmao` README, `gpu/` listing and
  `gpu/no_fallback_test.py`.
- `ios-on-switch.brunostjohn.com`: the landing page, `how-it-works.md` and
  `what-works.md`.

Findings:

- **No native Tegra Metal driver is described in the docs.** They describe
  metal2vulkan → NVK → a nouveau-derived kernel driver.
- **The repo contradicts the docs on the fallback.**
  `gpu/no_fallback_test.py` states that the Metal-to-Vulkan fallback was
  deleted, but no page says what replaced it.
- **No fps, frame-time or profiling numbers are published.** Nothing is said
  about cache coherency either.
- **Not read:** `gpu/BUILD.bazel`, `defs.bzl`, `deps.bzl`, `seed/`,
  `docs/`, `drivers/`.

The premise "native path measured faster, 60 fps" therefore has no public
source in what was read.

- **Shader cache prewarm at image build time.** Their image builder
  translates and compiles every shader found in the iPadOS image on the Mac.
  Relevance to us: moderate. On-device priming already works in 484:
  backboardd made 72 pipelines in 25.6 s at boot, failed=0. Moving that
  work to image build would shorten the post-boot window and first-open
  stutter, not steady-state frame time.
- **Zero-copy present** ("Core Animation's frames directly, with no extra
  copy", video on its own plane). Relevance to us: high. Our display copy
  costs 3.6 ms per presented frame (25% of the measured chain), plus the CPU
  1242→1256 stretch.

## Gaps before the verdict can be final

1. **Encode time** (command buffer creation → commit) is not measured. The
   decision threshold: translation becomes the majority only if
   (2.0 + E)/(14.1 + E) > 0.5, that is E > 10.1 ms per command buffer.
   Measuring it needs a minimal frontend counter, default off, which means a
   plugin rebuild (r290) and a mailbox write.
2. **wait = GPU execution vs completion poll.** The split needs the kernel
   per-job GPU timestamps `x9gt=1`. Boot-arg only: 578 → 589/607 B with
   `x9t x9gt=1`. `x9t` adds the frontend's pipeline/library/function/ctc/queue
   histograms.
3. **Scenes were not labelled.** The brief's three scenes (static desktop,
   desktop scroll, app-open animation) need a session where the user performs
   each at announced times. The touch split above is only an approximation.
