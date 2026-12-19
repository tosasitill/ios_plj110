#!/usr/bin/env python3
"""Host test for the AWDL ROC timer glue in PLJ110WifiNet.inc.

Extracts the glue between PLJ110_AWDL_ROC_GLUE_BEGIN/END, stubs the kernel
surface it uses (unicmd, clock, IOLog, boot arg, awdl0-up flag), and
drives the state machine: probe grant -> abort at window end, denied,
late grant, no grant, STA-on-channel, scan/join preempt, disarm.
"""
import os, pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
INC = ROOT / "plj110/kernel/src/iokit/Kernel/PLJ110WifiNet.inc"
HDR_DIR = ROOT / "plj110/kernel/src/iokit/Kernel"

HARNESS = r"""
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cassert>
// --- kernel stubs ---
struct plj110_wdma { int dummy; };
static uint64_t fake_now_us = 1000000;
static uint64_t mach_absolute_time() { return fake_now_us * 1000; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
#define IOLog(...) do { printf(__VA_ARGS__); } while (0)
static int plj110_arg(const char *, int dflt) { return dflt; }
namespace plj110wifi { static bool gAwdlUp = false; }
static uint8_t plj110_awdl_bss_idx = 6;
static bool plj110_awdl_bss_active = true;
volatile bool plj110_awdl_window_open;   /* data-plane gate, ROC glue writes */
#include "plj110_awdl_tx.h"             /* default advertised seq */
// scripted unicmd: mode 0 grant ok, 1 denied, 2 late grant, 3 no event
static int uni_mode = 0;
static unsigned uni_reqs = 0, uni_aborts = 0;
static uint8_t last_req[64]; static unsigned last_req_len = 0;
static int plj110_wd_unicmd(plj110_wdma *, uint16_t cid, uint8_t, const void *payload,
                        unsigned plen, uint8_t want, uint8_t *out, unsigned, unsigned)
{
    assert(cid == 0x27);
    const uint8_t *pl = (const uint8_t *)payload;
    if (!want) { uni_aborts++; assert(pl[4] == 1); return 0; }  // abort tag
    uni_reqs++;
    memcpy(last_req, pl, plen); last_req_len = plen;
    assert(pl[4] == 0 && pl[4 + 15] == 1);        // req tag, reqType ROC
    assert(pl[4 + 4] == 6);                        // AWDL BSS index
    assert(pl[4 + 5] == 0xa1);                     // ROC token
    if (uni_mode == 3) return -1;
    if (uni_mode == 2) fake_now_us += 70000;        // grant after EAW window end
    else fake_now_us += 1000;                      // 1 ms grant latency
    memset(out, 0, 68);
    uint8_t *g = out + 48;
    g[2] = 20;                                     // grant tag len
    g[4] = 6; g[5] = 0xa1;                         // bss, token
    g[6] = uni_mode == 1 ? 2 : 0;                  // status
    g[7] = pl[4 + 6];                              // channel echo
    g[13] = 1;                                     // req type ROC
    g[14] = 1;                                     // dbdc band
    uint32_t iv = 16; memcpy(g + 16, &iv, 4);
    return 68;
}
"""

MAIN = r"""
int main() {
    plj110_wdma d{};
    uint8_t ch = 0, dbdc = 0;
    // awdl0 down: no probe, no deadline
    plj110_awdl_roc_tick(&d, 0, false);
    assert(uni_reqs == 0 && plj110_awdl_roc_next_deadline_us() == 0);
    // awdl0 up: probe arms and requests ch149 at once (anchor = now)
    plj110wifi::gAwdlUp = true;
    uni_mode = 0;
    plj110_awdl_roc_tick(&d, 36, false);
    assert(uni_reqs == 1 && last_req[4 + 6] == 149);
    assert(plj110_awdl_roc_airtime(&ch, &dbdc) && ch == 149 && dbdc == 1);
    assert(plj110_awdl_window_open && plj110_awdl_tgid == 1);  // data gate follows grant
    uint64_t dl = plj110_awdl_roc_next_deadline_us();
    assert(dl > fake_now_us);                      // abort deadline armed
    // tick inside window: nothing; tick at abort: abort sent once
    plj110_awdl_roc_tick(&d, 36, false);
    assert(uni_aborts == 0);
    fake_now_us = dl;
    plj110_awdl_roc_tick(&d, 36, false);
    assert(uni_aborts == 1 && !plj110_awdl_roc_airtime(&ch, &dbdc));
    assert(!plj110_awdl_window_open);              // gate closes at window end
    // next probe window is EAW4 ch44 (anchor + 4*65536): denied grant
    // -> no window, no abort owed, gate stays closed
    fake_now_us = 1260000;
    uni_mode = 1;
    unsigned ab = uni_aborts;
    plj110_awdl_roc_tick(&d, 36, false);
    assert(!plj110_awdl_roc_airtime(&ch, &dbdc) && uni_aborts == ab);
    assert(!plj110_awdl_window_open);
    assert(plj110_roc_stats.windows_denied == 1);
    // late grant at EAW8 ch149 -> missed + immediate abort
    fake_now_us = 1000000 + 8 * 65536 + 2000;
    uni_mode = 2;
    plj110_awdl_roc_tick(&d, 36, false);
    assert(plj110_roc_stats.windows_missed_late == 1 && uni_aborts == ab + 1);
    // no grant event at EAW12 ch44 -> abort to release late privilege
    fake_now_us = 1000000 + 12 * 65536 + 2000;
    uni_mode = 3;
    plj110_awdl_roc_tick(&d, 36, false);
    assert(plj110_roc_no_grant == 1 && uni_aborts == ab + 2);
    // STA already on 149 at next cycle EAW0: window without unicmd
    fake_now_us = 1000000 + 16 * 65536 + 2000;
    uni_mode = 0;
    unsigned rq = uni_reqs;
    plj110_awdl_roc_tick(&d, 149, false);
    assert(uni_reqs == rq && plj110_awdl_roc_airtime(&ch, &dbdc) && ch == 149);
    assert(plj110_awdl_window_open);
    // scan/join preempt ends on-channel window
    plj110_awdl_roc_tick(&d, 149, true);
    assert(!plj110_awdl_roc_airtime(&ch, &dbdc) && !plj110_awdl_window_open);
    // granted window (EAW4 ch44) + preempt -> abort; disarm clears
    fake_now_us = 1000000 + 20 * 65536 + 2000;
    plj110_awdl_roc_tick(&d, 36, false);
    assert(plj110_awdl_roc_airtime(&ch, &dbdc));
    ab = uni_aborts;
    plj110_awdl_roc_tick(&d, 36, true);
    assert(uni_aborts == ab + 1 && !plj110_awdl_roc_airtime(&ch, &dbdc));
    plj110_awdl_roc_disarm(&d);
    assert(plj110_awdl_roc_next_deadline_us() == 0);
    // learned-sequence arm: common EAW ch44 only, EAW slots
    uint8_t local[16] = {}, peer[16] = {};
    local[2] = peer[2] = 44;
    plj110_awdl_roc_arm(local, peer, fake_now_us, 65536);
    fake_now_us += 2 * 65536 - 3000;               // request lead point
    plj110_awdl_roc_tick(&d, 36, false);
    assert(last_req[4 + 6] == 44 && plj110_awdl_roc_airtime(&ch, &dbdc) && ch == 44);
    plj110_awdl_roc_disarm(&d);
    printf("awdl roc glue ok: planned=%u granted=%u denied=%u missed=%u aborts=%u\n",
           plj110_roc_stats.windows_planned, plj110_roc_stats.windows_granted,
           plj110_roc_stats.windows_denied, plj110_roc_stats.windows_missed_late, uni_aborts);
    return 0;
}
"""

def main():
    src = INC.read_text()
    begin = src.index("// PLJ110_AWDL_ROC_GLUE_BEGIN")
    end = src.index("// PLJ110_AWDL_ROC_GLUE_END")
    glue = src[begin:end]
    with tempfile.TemporaryDirectory() as td:
        cpp = pathlib.Path(td) / "glue_test.cpp"
        exe = pathlib.Path(td) / "glue_test"
        cpp.write_text(HARNESS + glue + MAIN)
        cmd = ["/usr/bin/c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
               "-I", str(HDR_DIR), str(cpp), "-o", str(exe)]
        sdk = "/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk"
        if sys.platform == "darwin" and os.path.isdir(sdk):
            cmd[1:1] = ["-isysroot", sdk]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)

if __name__ == "__main__":
    main()
