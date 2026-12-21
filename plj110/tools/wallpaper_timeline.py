#!/usr/bin/env python3
"""Wallpaper first-frame timeline from a PLJ110 USB kernel log.

Owned by the wallpaper/PosterBoard line. The WALLPAPER OPEN observer only
proves plist enumeration (r2194: 45 opens, all errno=0, 15.8-16.4 s); the
visual stall lives later. This extracts the milestones that decide when a
wallpaper can first be on screen and prints latencies between them:

  SpringBoard exec -> PosterBoard exec -> first WALLPAPER OPEN
  -> SpringBoard Metal device -> MercuryPosterExtension Metal device
  -> first full-screen Mercury IOSurface -> first full-screen Mercury
     texture (first drawable wallpaper frame) -> PosterBoard Metal device
  -> snapshot workers (short-lived Mercury pids, half-size textures)

Acceptance (next flash): first full-screen Mercury texture <= 10 s after
SpringBoard exec, no Mercury snapshot worker taking > 2 s device->texture,
and zero supportsBackgroundAppRole unimplemented lines. Silence is
"unverified", never a pass.

Slow tail (composition, r2194 baseline): the present chain is serial --
GPU job (RENDER timing wait_us avg, max_job_us median 6.9 ms) then, on the
display workloop, a full-surface dc civac sweep plus a 13.8 MB CPU copy
(DISPLAY cadence copy_avg_us, weighted 1413 us, copy_max_us 2740). There is
no pipeline between them, so copy time adds directly to the frame tail.
Acceptance for the civac-unroll + copy-prefetch change: weighted
copy_avg_us <= 1250 and copy_max_us <= 2300 in windows with >= 200 copies,
with presented fps and gpu_defer no worse. First-texture time is upstream
(SpringBoard/Mercury spawn) and is not expected to move from this change.
"""
import re
import sys
from collections import defaultdict

TS = re.compile(r"\[\s*([\d.]+)\]")
FULL_W = 1254  # presented width; panel is 1256, presented as 1254x2760


def parse(text):
    m = {}
    workers = defaultdict(dict)
    unimplemented = 0
    wallpaper_opens = []
    for line in text.splitlines():
        t = TS.match(line)
        if not t:
            continue
        t = float(t.group(1))
        if "PLJ110 exec:" in line:
            for name, key in (("SpringBoard", "springboard_exec"),
                              ("PosterBoard", "posterboard_exec"),
                              ("AmbientPhotoFramePosterProvider", "ambient_exec")):
                if line.rstrip().endswith(name) and key not in m:
                    m[key] = t
        elif "WALLPAPER OPEN:" in line:
            wallpaper_opens.append(t)
            m.setdefault("first_wallpaper_open", t)
            m["last_wallpaper_open"] = t
        elif "RENDER CLIENT: opened" in line:
            for name, key in (("SpringBoard", "springboard_metal"),
                              ("PosterBoard", "posterboard_metal"),
                              ("MercuryPosterExtension", "mercury_metal")):
                if f"caller={name} " in line and key not in m:
                    m[key] = t
            if "caller=MercuryPosterExtension " in line:
                pid = re.search(r"pid=(\d+)", line)
                if pid:
                    workers[pid.group(1)].setdefault("device", t)
        elif "SURF: MercuryPosterExtension create" in line:
            dims = re.search(r"create id \d+ (\d+)x(\d+)", line)
            if dims and int(dims.group(1)) >= FULL_W:
                m.setdefault("mercury_full_surface", t)
        elif "NMV2: newTextureLayout ok" in line and "caller=MercuryPosterExtension" in line:
            dims = re.search(r"format=\d+ (\d+)x(\d+).*pid=(\d+)", line)
            if not dims:
                continue
            w, pid = int(dims.group(1)), dims.group(3)
            if w >= FULL_W:
                m.setdefault("mercury_full_texture", t)
            else:
                workers[pid].setdefault("texture", t)
        elif "RENDER CLIENT: opened caller=MercuryPosterExtension" in line:
            pid = re.search(r"pid=(\d+)", line)
            if pid:
                workers[pid.group(1)].setdefault("device", t)
        if "unimplemented" in line and "supportsBackgroundAppRole" in line:
            unimplemented += 1
    # Snapshot workers are Mercury pids that only made half-size textures.
    spans = [v["texture"] - v["device"] for v in workers.values()
             if "texture" in v and "device" in v]
    # Slow-tail windows. Cadence lines are sometimes interleaved with the
    # next log line mid-field, so only fields before copy_max_us (which
    # precede the interleave point) are trusted.
    cadence = [(int(a), int(b), int(c), int(d)) for a, b, c, d in re.findall(
        r"DISPLAY cadence:.*?copies=(\d+) submits=\d+ missed=\d+ "
        r"gpu_defer=(\d+).*?copy_avg_us=(\d+) copy_max_us=(\d+)", text)]
    hi = [c for c in cadence if c[0] >= 200]
    render = [(int(a), int(b)) for a, b in re.findall(
        r"RENDER timing:.*?jobs=(\d+).*?wait_us=(\d+) retire_us=", text)]
    max_jobs = sorted(int(v) for v in re.findall(
        r"RENDER timing:.*?max_job_us=(\d+)", text))
    latency = [(float(a), float(b)) for a, b in re.findall(
        r"METRICS latency: avg_ms=([\d.]+) max_ms=([\d.]+)", text)]
    slow_tail = {
        "cadence_windows": len(cadence),
        "copies": sum(c[0] for c in cadence),
        "gpu_defer": sum(c[1] for c in cadence),
        "copy_avg_us_weighted": (sum(c[0] * c[2] for c in cadence) /
                                 sum(c[0] for c in cadence)) if cadence else None,
        "copy_avg_us_hi_weighted": (sum(c[0] * c[2] for c in hi) /
                                    sum(c[0] for c in hi)) if hi else None,
        "copy_max_us_hi": max((c[3] for c in hi), default=None),
        "render_wait_us_median": (sorted(w for _, w in render)[len(render) // 2]
                                  if render else None),
        "render_max_job_us_median": (max_jobs[len(max_jobs) // 2]
                                     if max_jobs else None),
        "present_latency_avg_ms_max": max((a for a, _ in latency), default=None),
        "present_latency_max_ms": max((b for _, b in latency), default=None),
    }
    return {
        "slow_tail": slow_tail,
        "milestones": m,
        "wallpaper_opens": len(wallpaper_opens),
        "snapshot_workers": len(spans),
        "snapshot_worker_max_s": max(spans) if spans else None,
        "supports_background_unimplemented": unimplemented,
    }


def verdict(r):
    m = r["milestones"]
    if "springboard_exec" not in m or "mercury_full_texture" not in m:
        return "unverified: missing SpringBoard exec or full-screen Mercury texture"
    first = m["mercury_full_texture"] - m["springboard_exec"]
    problems = []
    if first > 10.0:
        problems.append("first wallpaper texture %.1fs after SpringBoard exec (>10s)" % first)
    worker_max = r["snapshot_worker_max_s"]
    if worker_max and worker_max > 2.0:
        problems.append("snapshot worker %.2fs device->texture (>2s)" % worker_max)
    unimpl = r["supports_background_unimplemented"]
    if unimpl:
        problems.append("supportsBackgroundAppRole unimplemented x%d" % unimpl)
    if problems:
        return "FAIL: " + "; ".join(problems)
    return "PASS: first wallpaper texture %.1fs after SpringBoard exec" % first


def main(argv):
    text = open(argv[1], errors="ignore").read() if len(argv) > 1 else sys.stdin.read()
    r = parse(text)
    milestones = r["milestones"]
    base = milestones.get("springboard_exec", 0.0)
    for key in sorted(milestones, key=milestones.get):
        print("%-24s %8.3fs  (+%.3fs vs SpringBoard)" % (key, milestones[key], milestones[key] - base))
    print("wallpaper_opens          %d" % r["wallpaper_opens"])
    print("snapshot_workers         %d max_device_to_texture_s=%s" % (r["snapshot_workers"], r["snapshot_worker_max_s"]))
    print("supportsBackgroundAppRole unimplemented x%d" % r["supports_background_unimplemented"])
    st = r["slow_tail"]
    print("slow_tail copies=%d gpu_defer=%d copy_avg_us=%.0f hi_copy_avg_us=%s "
          "hi_copy_max_us=%s render_wait_median_us=%s max_job_median_us=%s "
          "present_latency_avg_max_ms=%s present_latency_max_ms=%s" % (
              st["copies"], st["gpu_defer"], st["copy_avg_us_weighted"] or 0,
              ("%.0f" % st["copy_avg_us_hi_weighted"])
              if st["copy_avg_us_hi_weighted"] else "-",
              st["copy_max_us_hi"], st["render_wait_us_median"],
              st["render_max_job_us_median"],
              st["present_latency_avg_ms_max"], st["present_latency_max_ms"]))
    print(verdict(r))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
