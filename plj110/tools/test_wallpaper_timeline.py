#!/usr/bin/env python3
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).parent))
from wallpaper_timeline import parse, verdict

R2194 = """\
[     7.663] PLJ110 exec: pid=30 ppid=1 SpringBoard
[    11.123] PLJ110 exec: pid=181 ppid=1 PosterBoard
[    15.846] PLJ110 WALLPAPER OPEN: caller=PosterBoard path=/var/mobile/Library/Application Support/PRBPosterExtensionDataStore/61/Extensions/com.apple.WallpaperKit.CollectionsPoster/ProviderInfo.plist flags=0 errno=0 fd=8
[    16.360] PLJ110 WALLPAPER OPEN: caller=PosterBoard path=/Library/Wallpaper/Collections/Bokeh.wallpaperCollection/Wallpapers/5080.Warm_Silver.wallpaper/Wallpaper.plist flags=4 errno=0 fd=7
[    23.288] PLJ110 RENDER CLIENT: opened caller=SpringBoard pid=30 real context
[    23.662] PLJ110 RENDER CLIENT: opened caller=MercuryPosterExtension pid=336 real context
[    24.119] PLJ110 SURF: MercuryPosterExtension create id 26 1254x2760 fmt 0x26424741 bpe 4 bpr 5056 planes 1 size 14483456 keys 9 -> 0x0
[    24.966] PLJ110 NMV2: newTextureLayout ok format=204 1254x2760 levels=1 sample=1 backed=0 size=3489792 align=4096 total=1 pid=336 caller=MercuryPosterExtension
[    45.666] PLJ110 RENDER CLIENT: opened caller=PosterBoard pid=181 real context
[    47.389] PLJ110 RENDER CLIENT: opened caller=MercuryPosterExtension pid=393 real context
[    47.733] PLJ110 NMV2: unimplemented class=PLJ110NMV2MetalDevice selector=supportsBackgroundAppRole pid=393 caller=MercuryPosterExtension
[    48.474] PLJ110 NMV2: newTextureLayout ok format=204 627x1380 levels=1 sample=1 backed=0 size=884736 align=4096 total=1 pid=393 caller=MercuryPosterExtension
"""


class WallpaperTimelineTest(unittest.TestCase):
    def test_r2194_milestones(self):
        r = parse(R2194)
        m = r["milestones"]
        self.assertEqual(m["springboard_exec"], 7.663)
        self.assertEqual(m["posterboard_exec"], 11.123)
        self.assertEqual(m["first_wallpaper_open"], 15.846)
        self.assertEqual(m["mercury_full_texture"], 24.966)
        self.assertEqual(r["wallpaper_opens"], 2)
        self.assertEqual(r["snapshot_workers"], 1)
        self.assertAlmostEqual(r["snapshot_worker_max_s"], 1.085, places=3)
        self.assertEqual(r["supports_background_unimplemented"], 1)
        # 24.966 - 7.663 = 17.3s: the r2194 visual stall, must FAIL.
        self.assertTrue(verdict(r).startswith("FAIL"), verdict(r))

    def test_slow_tail_parse(self):
        log = R2194 + (
            "[    20.361] PLJ110 DISPLAY cadence: target=120 elapsed_ms=2008 "
            "ticks=241 copies=241 submits=228 missed=0 gpu_defer=43 "
            "lk_defer=0 ready_shown=0 copy_avg_us=1359 copy_max_us=2740 "
            "late_max_us=1013 fence_down=0 fence_layers=241 tagged=241 "
            "global_fallback=0 center_fused=2PLJ110 METRICS frames: x\n"
            "[    21.004] PLJ110 RENDER timing: elapsed_ms=2003 jobs=240 "
            "owner_us=1 pre_cache_us=18 storage_us=26 start_us=9 "
            "wait_us=1168 retire_us=18 post_cache_us=7 max_job_us=4769\n"
            "[    20.361] PLJ110 METRICS latency: avg_ms=2.2 max_ms=6.0 "
            "lt8=241 lt17=0\n")
        st = parse(log)["slow_tail"]
        self.assertEqual(st["copies"], 241)
        self.assertEqual(st["gpu_defer"], 43)
        self.assertEqual(st["copy_avg_us_weighted"], 1359)
        self.assertEqual(st["copy_max_us_hi"], 2740)
        self.assertEqual(st["render_wait_us_median"], 1168)
        self.assertEqual(st["render_max_job_us_median"], 4769)
        self.assertEqual(st["present_latency_max_ms"], 6.0)
        self.assertIsNone(parse("")["slow_tail"]["copy_avg_us_weighted"])

    def test_fast_boot_passes_and_silence_unverified(self):
        fast = R2194.replace("24.966", "12.000").replace(
            "[    47.733] PLJ110 NMV2: unimplemented class=PLJ110NMV2MetalDevice selector=supportsBackgroundAppRole pid=393 caller=MercuryPosterExtension\n", "")
        self.assertTrue(verdict(parse(fast)).startswith("PASS"))
        self.assertTrue(verdict(parse("")).startswith("unverified"))


if __name__ == "__main__":
    unittest.main()
