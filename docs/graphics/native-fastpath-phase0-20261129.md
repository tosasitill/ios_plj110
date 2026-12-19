# Native Metal fast path — Phase 0 measurement (2026-11-29)

> 命名横幅（2026-12-19，B1）：本文为历史记录，结论与时点不变；命名 token 已按 [NAMING.md](../../NAMING.md) 机械更新为 PLJ110（引用的日志/符号/路径名同步改名），原文见 git 历史，旧名反查见 NAMING.md §2。功能状态口径以根 README 的 2026-12-18 r2156 三级分级为准，不因改名升级。

Go/no-go gate for the native UIKit/CoreAnimation fast path. No driver code was
written. Labels: **DEVICE** = boot 484 log (`~/484.txt`, `apfs-lockup-r1`,
plugins r289, source `bd6e676c`), **CODE** = read from the tree,
**UPSTREAM** = public pages/repos.

## Verdict

**Final (486 control): no-go for now.** With scheduler policy v2 on
(`plj110sched=7`), translation falls to 41% (scroll) and 47% (app open) of the
measured serial chain. That is no longer the majority. In scroll it is tied
with GPU execution (40%).

The same single boot-arg change cut encode per command buffer by about 35–40%
and raised scroll fps more than a native path could be expected to:

| Scene | Encode per cb | Median fps | Min fps |
|---|---|---|---|
| scroll | 15.5 → 10.2 ms | 32.8 → 43.7 | 20.4 → 29.4 |
| app open | 11.1 → 6.5 ms | 29.2 → 36.3 | — |

Cheaper levers come first, and the native path is re-measured after them:

1. **CPU policy.** Make `plj110sched=7` the default after a stability run.
2. **GPU clock.** During interaction the GPU stays at 858 MHz (ceiling
   1716 MHz): util ~55% is below the governor's 80% target, so it never
   ramps. GPU execution is 12.3 ms per job in scroll, on the frame's
   critical path.
3. **Memory.** backboardd's GPU memory retention: 1,454 texture refusals
   during 25 s of app open/close in 486.

If translation is still the largest item after these, Phase 1 starts from
the 486 numbers.

### Intermediate verdict (485, superseded by 486)

Go by the pre-registered criterion. Translation was 49% in scroll and 55% in
app open, with encode per cb 15.5 and 11.1 ms. That run had the big and
prime CPU clusters parked at 500 MHz.

### First verdict (484, superseded)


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
an `PLJ110 TOUCH` report in the previous 2.1 s count as **interactive**, the rest
as **non-interactive**. The non-interactive windows still contain animation.
Three counter sets already exist on device, all default-on:

- Frontend: `PLJ110 FRONTEND commit->submit`, per command buffer, from commit to
  the return of `vkQueueSubmit` (metal2vulkan submit plus PanVK).
- Kernel: `PLJ110 RENDER timing`, 7 phase means per job.
- Display: `PLJ110 DISPLAY cadence` / `PLJ110 METRICS`, the CPU copy per presented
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
saturated. Pre-phase cleans average 41–58 MB per job (`PLJ110 RENDER cache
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
   Scheduler policy v2 (`plj110sched`) exists but defaults to 0.
3. **Upstream drift** (UPSTREAM). Our tree is steelbrain/metal2vulkan at
   `963f0e64` (2026-11-05). Upstream master `89fb4207` (2026-11-27) is 7,961
   commits ahead.

## metal2vulkan lineage (CODE, targeted reads)

`.local/plj110/work/plj110-metal-render/metal2vulkan-963f-gpu-m3` has
`origin = https://github.com/steelbrain/metal2vulkan.git`, HEAD `963f0e64`.
It is the same project, not a fork with a separate history. On top, the
stamp `.plj110-patches-applied` records 35 patches, as defined by
`plj110/build/scripts/build-general-metal.py`:

- AdrenoMetal `ce63701`: 25 patches (`plj110/build/third_party/metal2vulkan-963f/adrenometal-ce63701/SERIES`).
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
   per-job GPU timestamps `plj110gt=1`. Boot-arg only: 578 → 589/607 B with
   `plj110t plj110gt=1`. `plj110t` adds the frontend's pipeline/library/function/ctc/queue
   histograms.
3. **Scenes were not labelled.** The brief's three scenes (static desktop,
   desktop scroll, app-open animation) need a session where the user performs
   each at announced times. The touch split above is only an approximation.

## Remeasurement, boot 485 (2026-11-29)

**Setup.** DEVICE `~/485.txt`, candidate `apfs-phase0-r290-r1` (plugins r290,
source `0e400275`). Boot-args were 484's plus `plj110t plj110gt=1`.

- New counter `PLJ110 FRONTEND encode`: wall time inside the frontend's 42
  runtime encode call sites, plus command buffer creation→commit.
- `plj110gt=1` splits kernel `wait` into GPU pickup / execution / notice.

**Scenes.** The user announced each scene in chat. Device time was read from
the live log at each message:

| Scene | Device time |
|---|---|
| static | 180.3–226.0 s |
| scroll | 226.0–270.8 s |
| app open/close | 270.8–291.4 s |

The app scene is about 20 s. 2-s window lines are assigned to the window
they close.

| per command buffer / job | static | scroll | app open |
|---|---|---|---|
| command buffers/s (backboardd) | 0.1 | 29.4 | 28.0 |
| encode calls per cb | 151 | 535 | 446 |
| **encode inside runtime calls** | 6.9 ms | **15.5 ms** | **11.1 ms** |
| creation→commit wall | 23.5 ms | 19.8 ms | 18.1 ms |
| commit→vkQueueSubmit | 2.7 ms | 2.2 ms | 3.5 ms |
| encode CPU per second | 1 ms | 456 ms | 311 ms |
| kernel pre+post cache | 0.4 ms | 2.9 ms | 2.6 ms |
| kernel wait | 0.7 ms | 12.2 ms | 5.9 ms |
| of which GPU execution (GPUTS) | 0.7 ms | 12.1 ms | 5.8 ms |
| GPU pickup / notice | 23 / 37 µs | 24 / 93 µs | 28 / 77 µs |
| display CPU copy | 4.5 ms | 3.3 ms | 3.1 ms |
| presented fps median (min) | 2.4 | 32.8 (20.4) | 29.2 (13.4) |
| swap→present latency avg / max | 1.2 / 25.7 ms | 18.0 / 44.1 ms | 13.4 / 39.5 ms |
| texture OutOfMemory refusals | 1 | 17 | 634 |

**Shares of the serial chain** (encode + submit + kernel job + copy):

| Scene | Chain | Translation | GPU execution | Cache maintenance | Display copy |
|---|---|---|---|---|---|
| scroll | 36.3 ms | 49% | 33% | 8% | 9% |
| app open | 26.4 ms | 55% | 22% | 10% | 12% |

**Readings.**

- Nearly all of the kernel's `wait` is real GPU execution: pickup and notice
  stay under 0.1 ms. The completion poll is not a cost.
- The per-call cost averages ~29 µs in scroll: 535 calls in 15.5 ms. The CPU
  requests in these windows were mostly 500–1300 MHz on the little cluster
  and 500 MHz on big/prime.
- Creation→commit exceeds the encode time by 2–8 ms. That is CoreAnimation's
  own CPU between calls.
- The instrumentation adds two clock reads per call, about 1,070 reads per
  scroll cb, well under 0.1 ms.

**Limits.**

- The chain is a serial sum. The frontend overlaps encode of frame N+1 with
  GPU work of frame N, so the shares rank costs but do not add up to the
  frame interval: 34 ms at 29.4 cb/s.
- The GPU execution share would also shrink with a higher GPU clock.
  The governor ran at idx 44 (858 MHz) in most windows.

**Next.** Boot the same candidate with `plj110sched=7` added, then repeat the
three scenes. This is a boot-arg-only change: 599/607 B, same kernel source
and plugins.

- Encode per cb still above ~10 ms with real clocks: Phase 1 proceeds.
- Encode well below that: re-rank before building anything.

## Control, boot 486 (2026-11-29): `plj110sched=7`

**Setup.** DEVICE `~/486.txt`, candidate `apfs-phase0-r290-sched7`. It is
485's image plus `plj110sched=7`; kernel source and plugins are unchanged.
The banner reads `PLJ110 SCHED: plj110sched=7 cpu_policy2=1 scene_steer=1 gpu_coord=1`.

**Scenes** (announced in chat, as in 485):

| Scene | Device time |
|---|---|
| static | 40.4–107.2 s |
| scroll | 107.2–133.3 s |
| app open ×5 | 133.3–158.0 s |

| per command buffer / job | static* | scroll (485 → 486) | app open (485 → 486) |
|---|---|---|---|
| command buffers/s | 16.6 | 29.4 → 26.6 | 28.0 → 39.8 |
| encode calls per cb | 484 | 535 → 472 | 446 → 366 |
| **encode inside runtime calls** | 8.7 ms | **15.5 → 10.2 ms** | **11.1 → 6.5 ms** |
| creation→commit wall | 12.3 ms | 19.8 → 12.7 ms | 18.1 → 11.6 ms |
| commit→vkQueueSubmit | 2.1 ms | 2.2 → 2.5 ms | 3.5 → 3.5 ms |
| GPU execution | 9.0 ms | 12.1 → 12.3 ms | 5.8 → 6.0 ms |
| cache maintenance | 1.6 ms | 2.9 → 2.3 ms | 2.6 → 2.3 ms |
| display CPU copy | 2.6 ms | 3.3 → 3.0 ms | 3.1 → 2.5 ms |
| presented fps median (min) | 32.0 | 32.8 (20.4) → **43.7 (29.4)** | 29.2 (13.4) → **36.3 (15.4)** |
| swap→present latency avg / max | 7.9 / 41.6 ms | 18.0 / 44.1 → 11.4 / 24.6 ms | 13.4 / 39.5 → 10.5 / 52.2 ms |
| texture OutOfMemory refusals | 0 | 17 → 0 | 634 → 1,454 |

\* The 486 "static" window was not idle: 16.6 command buffers/s against 0.1
in 485, so the two static rows are not comparable.

**Shares of the serial chain:**

| Scene | Chain | Translation | GPU execution | Cache maintenance | Display copy |
|---|---|---|---|---|---|
| scroll | 30.7 ms | 41% | 40% | 8% | 10% |
| app open | 21.1 ms | 47% | 28% | 11% | 12% |

**GPU clock.** In the scroll windows the GPU governor reported `actual=858000`
at util 54–59% in both boots (485 had one window at 936 MHz). The governor
(`active-floor=858000 ceiling=1716000 target=80%`) does not ramp below its
target. GPU execution therefore did not change between 485 and 486, and it
is now as large as translation in scroll.

**Stability.** No LOCKUP line other than `armed`, and no
DeviceLost/panic/submission-uncertain, through 158 s. The app-open scene
was ~25 s, so this is not a 10-minute churn.
