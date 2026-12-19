"""Host regression for AWDL PSF/MIF construction (plj110_awdl_tx.h).

No radio required: builds PSF/MIF frames, checks the 802.11/action
headers, TLV order (sync 4 first, service 6 second), sync-payload
fields, embedded + standalone chanseq, election TLV only on MIF,
timing derivation, scheduler due/mark behaviour, and round-trips the
built frame through the RX probe (plj110_awdl_rx.h).

Run: python3 plj110/tools/test_awdl_tx.py
"""
import subprocess
import tempfile
import unittest
from pathlib import Path

HEADER = (Path(__file__).resolve().parents[1]
          / 'kernel/src/iokit/Kernel/plj110_awdl_tx.h')

SRC = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "plj110_awdl_tx.h"
#include "plj110_awdl_rx.h"

static uint16_t rd16(const uint8_t *p) { return p[0] | (p[1] << 8); }

int main() {
    plj110_awdl_tx_cfg cfg = {};
    const uint8_t mac[6] = {0x02,0x58,0x39,0x57,0x46,0x02};
    memcpy(cfg.own_mac, mac, 6);
    cfg.current_channel = 149;
    for (int i = 0; i < 16; i++) cfg.seq[i] = (i % 2) ? 44 : 149;
    cfg.service_sui = 0x1234;
    cfg.service_bitmask = 0xdeadbeef;
    const uint8_t elect[8] = {1,2,3,4,5,6,7,8};
    cfg.election_payload = elect;
    cfg.election_len = sizeof elect;

    /* Timing: anchor 0, now = 5 AWs + 4 TU in. AW=16 TU, EAW=4 AWs. */
    uint64_t now = (5ull * 16 + 4) * 1024;
    plj110_awdl_tx_timing tm;
    plj110_awdl_tx_timing_at(&cfg, 0, now, &tm);
    assert(tm.next_aw_seq == 6);
    assert(tm.tx_down_counter == 12);
    assert(tm.eaw_index == 1);
    assert(tm.next_aw_channel == 149);      /* seq[2] */

    uint8_t fr[PLJ110_AWDL_FRAME_MAX];
    unsigned n = plj110_awdl_build_action(fr, sizeof fr, &cfg,
                                      PLJ110_AWDL_SUBTYPE_PSF, &tm,
                                      0x11223344, 0x11223344, 7);
    assert(n == 24 + 16 + 74 + 12 + 41);
    assert(fr[0] == 0xd0 && fr[1] == 0);
    for (int i = 0; i < 6; i++) assert(fr[4 + i] == 0xff);
    assert(!memcmp(fr + 10, mac, 6));
    assert(!memcmp(fr + 16, plj110_awdl_bssid, 6));
    assert(rd16(fr + 22) == (7 << 4));
    const uint8_t *a = fr + 24;
    assert(a[0] == 0x7f && !memcmp(a + 1, plj110_awdl_oui, 3));
    assert(a[4] == 8 && a[5] == 0x10 && a[6] == 0 && a[7] == 0);
    uint32_t phy; memcpy(&phy, a + 8, 4); assert(phy == 0x11223344);

    /* TLV order: 4 sync, 6 service, 0x12 chanseq; no election on PSF. */
    const uint8_t *t = a + 16;
    assert(t[0] == 4 && rd16(t + 1) == 71);
    const uint8_t *sp = t + 3;
    assert(sp[0] == 149);                   /* next_aw_channel */
    assert(rd16(sp + 1) == 12);             /* tx_down_counter */
    assert(sp[3] == 149);                   /* master_channel defaults */
    assert(rd16(sp + 5) == 16);             /* aw_period TU */
    assert(rd16(sp + 7) == 110);            /* af_period TU */
    assert(!memcmp(sp + 21, mac, 6));       /* master = own when unset */
    assert(sp[27] == 4);                    /* presence_mode */
    assert(rd16(sp + 29) == 6);             /* next_aw_seq */
    assert(sp[33] == 15 && sp[34] == 3);    /* chanseq count/encoding */
    assert(sp[33 + 6] == 149 && sp[33 + 7] == 0x51);
    assert(sp[33 + 8] == 44 && sp[33 + 9] == 0x51);
    t += 3 + 71;
    assert(t[0] == 6 && rd16(t + 1) == 9);
    assert(rd16(t + 3 + 3) == 0x1234);
    uint32_t bm; memcpy(&bm, t + 3 + 5, 4); assert(bm == 0xdeadbeef);
    t += 3 + 9;
    assert(t[0] == 0x12 && rd16(t + 1) == 38);
    assert(!memcmp(t + 3, sp + 33, 38));    /* standalone == embedded */

    /* Round-trip through the RX probe. */
    uint8_t pkt[512] = {};
    memcpy(pkt + 48, fr, n);
    plj110_awdl_rx_hit hit;
    assert(plj110_awdl_rx_probe(pkt, 48 + n, nullptr, &hit));
    assert(hit.awdl && hit.subtype == 0 && hit.has_sync_tlv);
    assert(hit.has_service_tlv && hit.tlv_count == 3);

    /* MIF: subtype 3, election TLV between service and chanseq. */
    n = plj110_awdl_build_action(fr, sizeof fr, &cfg, PLJ110_AWDL_SUBTYPE_MIF,
                             &tm, 1, 1, 8);
    assert(n == 24 + 16 + 74 + 12 + 11 + 41);
    assert(fr[24 + 6] == 3);
    t = fr + 24 + 16 + 74 + 12;
    assert(t[0] == 5 && rd16(t + 1) == 8 && !memcmp(t + 3, elect, 8));

    /* Rejections: bad subtype, no channel, small buffer. */
    assert(!plj110_awdl_build_action(fr, sizeof fr, &cfg, 1, &tm, 0, 0, 0));
    cfg.current_channel = 0;
    assert(!plj110_awdl_build_action(fr, sizeof fr, &cfg, 0, &tm, 0, 0, 0));
    cfg.current_channel = 149;
    assert(!plj110_awdl_build_action(fr, 64, &cfg, 0, &tm, 0, 0, 0));
    assert(plj110_awdl_is_social(6) && plj110_awdl_is_social(44));
    assert(plj110_awdl_is_social(149) && !plj110_awdl_is_social(36));

    /* Scheduler: MIF first, then PSF cadence, no burst after a gap. */
    plj110_awdl_tx_state st = {};
    assert(plj110_awdl_tx_due(&st, &cfg, 1000000) == PLJ110_AWDL_SUBTYPE_MIF);
    plj110_awdl_tx_mark_sent(&st, &cfg, PLJ110_AWDL_SUBTYPE_MIF, 1000000);
    assert(plj110_awdl_tx_due(&st, &cfg, 1000000) == -1);
    uint64_t psf_at = 1000000 + 110ull * 1024;
    assert(plj110_awdl_tx_due(&st, &cfg, psf_at) == PLJ110_AWDL_SUBTYPE_PSF);
    plj110_awdl_tx_mark_sent(&st, &cfg, PLJ110_AWDL_SUBTYPE_PSF, psf_at + 5000000);
    /* PSF rescheduled from now (no burst); MIF is simply due again. */
    assert(plj110_awdl_tx_due(&st, &cfg, psf_at + 5000000) == PLJ110_AWDL_SUBTYPE_MIF);
    assert(st.psf_sent == 1 && st.mif_sent == 1 && st.seq_ctrl == 2);

    /* Election builder + default seq + sui; MIF round-trips through
     * the RX parser with sync/election/service fields intact. */
    uint8_t seq[16]; plj110_awdl_default_seq(seq);
    assert(seq[0] == 149 && seq[4] == 44 && seq[8] == 149 && seq[12] == 44);
    assert(!seq[1] && !seq[15]);
    uint16_t sui = plj110_awdl_service_sui(mac);
    assert(sui && sui == plj110_awdl_service_sui(mac));
    uint8_t elect2[PLJ110_AWDL_ELECTION_PAYLOAD];
    assert(plj110_awdl_build_election(elect2, 0, sui, 1, mac, 12345, 60)
           == PLJ110_AWDL_ELECTION_PAYLOAD);
    plj110_awdl_tx_cfg c2 = {};
    memcpy(c2.own_mac, mac, 6);
    memcpy(c2.master_mac, mac, 6);
    c2.current_channel = 149; c2.master_channel = 149;
    memcpy(c2.seq, seq, 16);
    c2.service_sui = sui; c2.service_bitmask = 1;
    c2.election_payload = elect2; c2.election_len = sizeof elect2;
    n = plj110_awdl_build_action(fr, sizeof fr, &c2, PLJ110_AWDL_SUBTYPE_MIF,
                             &tm, 7, 7, 9);
    assert(n == 24 + 16 + 74 + 12 + 21 + 41);
    memset(pkt, 0, sizeof pkt); memcpy(pkt + 48, fr, n);
    assert(plj110_awdl_rx_probe(pkt, 48 + n, nullptr, &hit));
    assert(hit.has_election_tlv && hit.elect_distance == 1);
    assert(hit.elect_id == sui && hit.elect_master_metric == 12345);
    assert(hit.elect_self_metric == 60 && !memcmp(hit.elect_master_addr, mac, 6));
    assert(hit.service_sui == sui && hit.service_bitmask == 1);
    assert(hit.sync_master_channel == 149 && hit.sync_seq[0] == 149);
    assert(hit.sync_seq[4] == 44 && hit.has_chanseq_tlv && hit.chanseq[8] == 149);
    assert(hit.sync_next_aw_seq == tm.next_aw_seq);

    printf("awdl tx ok\n");
    return 0;
}
'''


class AwdlTx(unittest.TestCase):
    def test_tx(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / 't.cpp'
            src.write_text(SRC)
            exe = Path(td) / 't'
            subprocess.run(
                ['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                 '-I', str(HEADER.parent), str(src), '-o', str(exe)],
                check=True)
            out = subprocess.run([str(exe)], check=True,
                                 capture_output=True, text=True)
            self.assertIn('awdl tx ok', out.stdout)


if __name__ == '__main__':
    unittest.main()
