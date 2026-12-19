"""Host regression for the AWDL action-frame RX probe (plj110_awdl_rx.h).

No radio required: builds synthetic RX packets (RXD padding + 802.11
action frame) and checks the RX-filter payload layout, broadcast AWDL
PSF detection with sync/service TLVs, non-AWDL action separation, and
false-positive rejection (unicast-to-other, ToDS set, truncated body).

Run: python3 plj110/tools/test_awdl_rx.py
"""
import subprocess
import tempfile
import unittest
from pathlib import Path

HEADER = (Path(__file__).resolve().parents[1]
          / 'kernel/src/iokit/Kernel/plj110_awdl_rx.h')

SRC = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "plj110_awdl_rx.h"

static const uint8_t OUR[6] = {0x02,0x58,0x39,0x57,0x46,0x01};

/* RX packet: 48 B RXD-ish padding, then the 802.11 frame. */
static unsigned build(uint8_t *pkt, const uint8_t da[6], const uint8_t a3[6],
                      const uint8_t *body, unsigned blen, uint8_t fc1 = 0) {
    memset(pkt, 0, 512);
    uint8_t *h = pkt + 48;
    h[0] = 0xd0; h[1] = fc1;
    memcpy(h + 4, da, 6);
    const uint8_t sa[6] = {0xaa,0xbb,0xcc,0xdd,0xee,0x01};
    memcpy(h + 10, sa, 6);
    memcpy(h + 16, a3, 6);
    memcpy(h + 24, body, blen);
    return 48 + 24 + blen;
}

int main() {
    /* RX filter payload: BAND_CONFIG tag 2, band ALL, action bit set. */
    uint8_t pl[16];
    assert(plj110_awdl_rx_filter_payload(pl, sizeof pl, PLJ110_RXF_AWDL_PROBE) == 12);
    assert(pl[0] == 0xfe && pl[4] == 2 && pl[6] == 8);
    uint32_t f; memcpy(&f, pl + 8, 4);
    assert(f & PLJ110_RXF_ACTION_FRAME);
    assert((f & 0x0f) == 0x0f);            /* directed/mcast/all-mcast/bcast kept */
    assert(plj110_awdl_rx_filter_payload(pl, 8, f) == 0);

    /* AWDL PSF: broadcast DA, AWDL BSSID, vendor action, sync+service TLV. */
    uint8_t body[64] = {};
    body[0] = 0x7f; body[1] = 0x00; body[2] = 0x17; body[3] = 0xf2;
    body[4] = 8; body[5] = 1; body[6] = 0; /* type/version/subtype raw */
    unsigned q = 16;
    body[q] = 4; body[q+1] = 4; body[q+2] = 0; q += 3 + 4;   /* sync TLV */
    body[q] = 6; body[q+1] = 2; body[q+2] = 0; q += 3 + 2;   /* service TLV */
    const uint8_t bcast[6] = {0xff,0xff,0xff,0xff,0xff,0xff};
    uint8_t pkt[512];
    unsigned n = build(pkt, bcast, plj110_awdl_bssid, body, q);
    plj110_awdl_rx_hit hit;
    assert(plj110_awdl_rx_probe(pkt, n, OUR, &hit));
    assert(hit.action && hit.awdl && hit.offset == 48);
    assert(hit.da_kind == PLJ110_AWDL_DA_BROADCAST);
    assert(hit.has_sync_tlv && hit.has_service_tlv && hit.tlv_count == 2);
    assert(hit.sa[0] == 0xaa && hit.subtype == 0);

    plj110_awdl_rx_counters c{};
    plj110_awdl_rx_count(&c, &hit);
    assert(c.packets == 1 && c.action_any == 1 && c.action_broadcast == 1);
    assert(c.awdl == 1 && c.awdl_sync == 1 && c.last_sa[0] == 0xaa);

    /* Non-AWDL broadcast action (e.g. P2P public action): action, not awdl. */
    uint8_t p2p[16] = {0x04, 0x09};        /* category public, dialog token */
    const uint8_t other_bssid[6] = {0x02,1,2,3,4,5};
    n = build(pkt, bcast, other_bssid, p2p, sizeof p2p);
    assert(plj110_awdl_rx_probe(pkt, n, OUR, &hit));
    assert(hit.action && !hit.awdl && hit.category == 0x04);

    /* Unicast to someone else and ToDS frames are rejected. */
    const uint8_t stranger[6] = {0x02,9,9,9,9,9};
    n = build(pkt, stranger, plj110_awdl_bssid, body, q);
    assert(!plj110_awdl_rx_probe(pkt, n, OUR, &hit));
    n = build(pkt, bcast, plj110_awdl_bssid, body, q, 0x01);
    assert(!plj110_awdl_rx_probe(pkt, n, OUR, &hit));

    /* Beacon-only packet: nothing. Truncated AWDL body: action+awdl, no TLV. */
    memset(pkt, 0, sizeof pkt); pkt[48] = 0x80;
    assert(!plj110_awdl_rx_probe(pkt, 128, OUR, &hit));
    n = build(pkt, bcast, plj110_awdl_bssid, body, 4);
    assert(plj110_awdl_rx_probe(pkt, n, OUR, &hit));
    assert(hit.action && hit.awdl && hit.tlv_count == 0);

    printf("awdl rx probe ok\n");
    return 0;
}
'''


class AwdlRx(unittest.TestCase):
    def test_probe(self):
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
            self.assertIn('awdl rx probe ok', out.stdout)


if __name__ == '__main__':
    unittest.main()
