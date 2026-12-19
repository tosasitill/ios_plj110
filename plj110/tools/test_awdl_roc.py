"""Host regression for the AWDL ROC sync scheduler (plj110_awdl_roc.h).

No radio required: compiles the pure header and checks slot phase,
common-channel window search, run coalescing, CNM ROC/abort payload layout
(byte-identical shape to the device-proven join privilege request), grant
parsing, adaptive lead and PLL re-anchoring.

Run: python3 plj110/tools/test_awdl_roc.py
"""
import subprocess
import tempfile
import unittest
from pathlib import Path

HEADER = (Path(__file__).resolve().parents[1]
          / 'kernel/src/iokit/Kernel/plj110_awdl_roc.h')

SRC = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "plj110_awdl_roc.h"

static plj110_awdl_roc_cfg base_cfg() {
    plj110_awdl_roc_cfg c{};
    c.anchor_us = 1000000;
    c.token = 7;
    c.bss_index = 1;
    /* local: 149 x4, 6 x4, 44 x8 ; peer shares 149 (slots0-3) and 44 (8-15),
       disagrees on slots 4-7. */
    for (int i = 0; i < 4; i++) c.local_seq[i] = 149;
    for (int i = 4; i < 8; i++) c.local_seq[i] = 6;
    for (int i = 8; i < 16; i++) c.local_seq[i] = 44;
    for (int i = 0; i < 4; i++) c.peer_seq[i] = 149;
    for (int i = 4; i < 8; i++) c.peer_seq[i] = 44;
    for (int i = 8; i < 16; i++) c.peer_seq[i] = 44;
    return c;
}

int main() {
    auto c = base_cfg();
    plj110_awdl_roc_plan p{};

    /* Before slot 0 (peer only shares 149): coalesced 149 run is next. */
    auto c0 = base_cfg();
    for (int i = 8; i < 16; i++) c0.peer_seq[i] = 6;
    assert(plj110_awdl_roc_plan_next(&c0, 900000, &p));
    assert(p.action == PLJ110_AWDL_ROC_REQUEST && p.channel == 149);
    assert(p.freq_mhz == 5745 && p.rf_band == 2);
    assert(p.slot_index == 0 && p.slot_count == 4);
    assert(p.window_start_us == 1000000);
    assert(p.window_end_us == 1000000 + 4 * 16384);
    assert(p.request_at_us == 1000000 - 3000 && !p.late);
    assert(p.roc_interval_ms == 66); /* ceil(65536/1000) */

    /* Inside the 149 run: late plan, remainder only. */
    assert(plj110_awdl_roc_plan_next(&c, 1000000 + 20000, &p));
    assert(p.channel == 149 && p.late && p.request_at_us == 1020000);
    assert(p.roc_interval_ms == 46);

    /* Slots 4-7 disagree: next window is 44 at slot 8, capped at 4 slots
       by default max_roc even though the run is 8 long. */
    uint64_t t4 = 1000000 + 4 * 16384;
    assert(plj110_awdl_roc_plan_next(&c, t4, &p));
    assert(p.channel == 44 && p.slot_index == 8 && p.slot_count == 4);
    assert(p.freq_mhz == 5220);

    /* STA already on 44: no ROC needed for that window. */
    c.sta_channel = 44;
    assert(plj110_awdl_roc_plan_next(&c, t4, &p));
    assert(p.action == PLJ110_AWDL_ROC_ON_CHANNEL);
    c.sta_channel = 0;

    /* No common channel at all -> no plan. */
    auto c2 = base_cfg();
    for (int i = 0; i < 16; i++) c2.peer_seq[i] = 6;
    c2.local_seq[4] = c2.local_seq[5] = c2.local_seq[6] = c2.local_seq[7] = 44;
    assert(!plj110_awdl_roc_plan_next(&c2, 900000, &p));
    assert(p.action == PLJ110_AWDL_ROC_NONE);

    /* Stale anchor many periods ago keeps phase. */
    auto c3 = c0;
    c3.anchor_us = 1000000 - 100 * 262144;
    assert(plj110_awdl_roc_plan_next(&c3, 900000, &p));
    assert(p.channel == 149 && p.window_start_us == 1000000);

    /* 2.4 GHz social channel mapping. */
    assert(plj110_awdl_freq_mhz(6) == 2437 && plj110_awdl_rf_band(6) == 1);

    /* CNM ROC payload layout matches the join privilege request shape. */
    assert(plj110_awdl_roc_plan_next(&c0, 900000, &p));
    uint8_t req[PLJ110_AWDL_ROC_REQ_LEN];
    assert(plj110_awdl_roc_build_req(&c0, &p, req) == 28);
    const uint8_t *t = req + 4;
    assert(t[0] == 0 && t[2] == 24 && t[4] == 1 && t[5] == 7);
    assert(t[6] == 149 && t[8] == 2 && t[10] == 149 && t[13] == 149);
    assert(t[15] == PLJ110_AWDL_REQ_ROC && t[20] == 0xff);
    uint32_t iv; memcpy(&iv, t + 16, 4); assert(iv == 66);

    uint8_t ab[PLJ110_AWDL_ROC_ABORT_LEN];
    assert(plj110_awdl_roc_build_abort(&c, ab) == 16);
    assert(ab[4] == 1 && ab[6] == 12 && ab[8] == 1 && ab[9] == 7 && ab[10] == 0xff);

    /* Grant parsing: ours+ROC accepted, join grant / wrong token rejected. */
    uint8_t g[24]{}; g[2] = 24; g[4] = 1; g[5] = 7; g[6] = 0; g[7] = 149;
    g[9] = 2; g[11] = 149; g[13] = PLJ110_AWDL_REQ_ROC; g[14] = 1;
    uint32_t giv = 66; memcpy(g + 16, &giv, 4);
    uint8_t st = 9, dbdc = 9; uint32_t iv2 = 0;
    assert(plj110_awdl_roc_parse_grant(g, sizeof g, 7, 149, &st, &dbdc, &iv2));
    assert(st == 0 && dbdc == 1 && iv2 == 66);
    g[13] = PLJ110_AWDL_REQ_JOIN;
    assert(!plj110_awdl_roc_parse_grant(g, sizeof g, 7, 149, &st, &dbdc, &iv2));
    g[13] = PLJ110_AWDL_REQ_ROC; g[5] = 3;
    assert(!plj110_awdl_roc_parse_grant(g, sizeof g, 7, 149, &st, &dbdc, &iv2));

    /* Adaptive lead + late grant accounting. */
    plj110_awdl_roc_stats s{};
    assert(plj110_awdl_roc_adaptive_lead_us(&s) == 3000);
    assert(plj110_awdl_roc_on_grant(&s, &c, &p, 997000, 999000, 0));
    assert(s.grant_latency_ema_us == 2000);
    assert(plj110_awdl_roc_adaptive_lead_us(&s) == 4500);
    assert(!plj110_awdl_roc_on_grant(&s, &c, &p, 997000, p.window_end_us - 1000, 0));
    assert(s.windows_missed_late == 1);
    assert(!plj110_awdl_roc_on_grant(&s, &c, &p, 997000, 999000, 5));
    assert(s.windows_denied == 1);

    /* PLL re-anchor: phase-equivalent observation, clamped step. */
    auto c4 = base_cfg();
    int64_t step = plj110_awdl_roc_reanchor(&c4, c4.anchor_us + 262144 + 10000, 2000);
    assert(step == 2000 && c4.anchor_us == 1002000);
    step = plj110_awdl_roc_reanchor(&c4, c4.anchor_us - 500, 2000);
    assert(step == -500);

    puts("awdl_roc ok");
    return 0;
}
'''


class AwdlRocTest(unittest.TestCase):
    def test_scheduler(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            (td / 'plj110_awdl_roc.h').write_bytes(HEADER.read_bytes())
            (td / 'main.cpp').write_text(SRC)
            exe = td / 't'
            subprocess.run(
                ['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                 '-I', str(td), str(td / 'main.cpp'), '-o', str(exe)],
                check=True)
            out = subprocess.run([str(exe)], check=True,
                                 capture_output=True, text=True)
            self.assertIn('awdl_roc ok', out.stdout)


if __name__ == '__main__':
    unittest.main()
