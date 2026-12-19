"""Host regression for the AWDL data plane (plj110_awdl_data.h).

No radio required: builds synthetic IPv6 Ethernet frames (mDNS
multicast, ND solicitation/advertisement, DAD, unicast TCP) and
checks validation, QoS-data encapsulation byte layout, decapsulation
round-trip, RX-packet search, peer learning/eviction, DSCP->TID and
the CONNAC3X TX descriptor fields.

Run: python3 plj110/tools/test_awdl_data.py
"""
import subprocess
import tempfile
import unittest
from pathlib import Path

HEADER = (Path(__file__).resolve().parents[1]
          / 'kernel/src/iokit/Kernel/plj110_awdl_data.h')

SRC = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "plj110_awdl_data.h"

static const uint8_t OUR[6]  = {0x02,0x58,0x39,0x57,0x46,0x02};
static const uint8_t PEER[6] = {0xaa,0xbb,0xcc,0xdd,0xee,0x01};

/* Ethernet + IPv6 frame; payload after the 40 B header is plen bytes. */
static unsigned build_eth(uint8_t *eth, const uint8_t da[6],
                          const uint8_t sa[6], const uint8_t src[16],
                          const uint8_t dst[16], uint8_t nh, unsigned plen,
                          uint8_t dscp = 0) {
    memcpy(eth, da, 6); memcpy(eth + 6, sa, 6);
    eth[12] = 0x86; eth[13] = 0xdd;
    uint8_t *ip = eth + 14;
    memset(ip, 0, 40 + plen);
    ip[0] = 0x60 | (dscp >> 2); ip[1] = (uint8_t)(dscp << 6);
    ip[4] = (uint8_t)(plen >> 8); ip[5] = (uint8_t)plen;
    ip[6] = nh; ip[7] = 255;               /* hop limit: ND/mDNS use 255 */
    memcpy(ip + 8, src, 16); memcpy(ip + 24, dst, 16);
    for (unsigned i = 0; i < plen; i++) ip[40 + i] = (uint8_t)(0xa0 + i);
    return 14 + 40 + plen;
}

static const uint8_t LL_OUR[16]  = {0xfe,0x80,0,0,0,0,0,0,0,0x58,0x39,0xff,0xfe,0x57,0x46,0x02};
static const uint8_t LL_PEER[16] = {0xfe,0x80,0,0,0,0,0,0,0xa8,0xbb,0xcc,0xff,0xfe,0xdd,0xee,0x01};
static const uint8_t MDNS6[16]   = {0xff,0x02,0,0,0,0,0,0,0,0,0,0,0,0,0,0xfb};
static const uint8_t MDNS_MAC[6] = {0x33,0x33,0,0,0,0xfb};
static const uint8_t UNSPEC[16]  = {};
static const uint8_t SOL_NODE[16]= {0xff,0x02,0,0,0,0,0,0,0,0,0,0x01,0xff,0x57,0x46,0x02};
static const uint8_t SOL_MAC[6]  = {0x33,0x33,0xff,0x57,0x46,0x02};

int main() {
    uint8_t eth[1600], mpdu[1600], back[1600];

    /* mDNS multicast query: valid, TID 0, encap layout pinned. */
    unsigned el = build_eth(eth, MDNS_MAC, OUR, LL_OUR, MDNS6, 17, 32);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_OK);
    assert(plj110_awdld_tid(eth, el) == 0);
    unsigned ml = plj110_awdld_encap(eth, el, OUR, mpdu, sizeof mpdu);
    assert(ml == 26 + 8 + 40 + 32);
    assert(mpdu[0] == 0x88 && mpdu[1] == 0x00);
    assert(!memcmp(mpdu + 4, MDNS_MAC, 6));            /* A1 */
    assert(!memcmp(mpdu + 10, OUR, 6));                /* A2 */
    assert(!memcmp(mpdu + 16, plj110_awdld_bssid, 6));     /* A3 */
    assert(mpdu[24] == 0 && mpdu[25] == 0);            /* QoS ctrl */
    assert(mpdu[26] == 0xaa && mpdu[27] == 0xaa && mpdu[28] == 0x03);
    assert(mpdu[32] == 0x86 && mpdu[33] == 0xdd);
    assert(!memcmp(mpdu + 34, eth + 14, el - 14));

    /* Round-trip: peer -> us unicast TCP, DSCP EF -> TID 6. */
    el = build_eth(eth, OUR, PEER, LL_PEER, LL_OUR, 6, 100, 46);
    assert(plj110_awdld_tid(eth, el) == 6);
    ml = plj110_awdld_encap(eth, el, PEER, mpdu, sizeof mpdu);
    assert(mpdu[24] == 6);
    unsigned bl = plj110_awdld_decap(mpdu, ml, OUR, back, sizeof back);
    assert(bl == el && !memcmp(back, eth, el));

    /* Plain (non-QoS) data from a peer is also accepted. */
    uint8_t plain[1600];
    memcpy(plain, mpdu, 24); plain[0] = 0x08;
    memcpy(plain + 24, mpdu + 26, ml - 26);
    assert(plj110_awdld_decap(plain, ml - 2, OUR, back, sizeof back) == el);

    /* Rejections: wrong BSSID, FromDS, Protected, own SA, other DA,
     * A-MSDU, truncated, non-SNAP. */
    uint8_t bad[1600];
    memcpy(bad, mpdu, ml); bad[16] ^= 1;
    assert(plj110_awdld_decap(bad, ml, OUR, back, sizeof back) == 0);
    memcpy(bad, mpdu, ml); bad[1] = 0x02;              /* FromDS */
    assert(plj110_awdld_decap(bad, ml, OUR, back, sizeof back) == 0);
    memcpy(bad, mpdu, ml); bad[1] = 0x40;              /* Protected */
    assert(plj110_awdld_decap(bad, ml, OUR, back, sizeof back) == 0);
    memcpy(bad, mpdu, ml); memcpy(bad + 10, OUR, 6);   /* own SA */
    assert(plj110_awdld_decap(bad, ml, OUR, back, sizeof back) == 0);
    memcpy(bad, mpdu, ml); bad[4] ^= 0x02;             /* unicast other */
    assert(plj110_awdld_decap(bad, ml, OUR, back, sizeof back) == 0);
    memcpy(bad, mpdu, ml); bad[24] |= 0x80;            /* A-MSDU */
    assert(plj110_awdld_decap(bad, ml, OUR, back, sizeof back) == 0);
    assert(plj110_awdld_decap(mpdu, 60, OUR, back, sizeof back) == 0);
    memcpy(bad, mpdu, ml); bad[26] = 0;                /* not SNAP */
    assert(plj110_awdld_decap(bad, ml, OUR, back, sizeof back) == 0);

    /* IPv6 validation matrix. */
    el = build_eth(eth, MDNS_MAC, OUR, LL_OUR, MDNS6, 17, 8);
    eth[12] = 0x08; eth[13] = 0x00;                    /* IPv4 ethertype */
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_ETHERTYPE);
    el = build_eth(eth, MDNS_MAC, OUR, LL_OUR, MDNS6, 17, 8);
    eth[14] = 0x40;                                    /* version 4 */
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_VERSION);
    el = build_eth(eth, MDNS_MAC, OUR, LL_OUR, MDNS6, 17, 8);
    eth[14 + 5] ^= 1;                                  /* plen mismatch */
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_PLEN);
    el = build_eth(eth, PEER, OUR, LL_OUR, MDNS6, 17, 8);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_MCAST_MAC);
    el = build_eth(eth, MDNS_MAC, OUR, LL_OUR, LL_PEER, 17, 8);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_MCAST_MAC);
    el = build_eth(eth, PEER, OUR, LL_OUR, UNSPEC, 17, 8);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_DST);
    el = build_eth(eth, PEER, OUR, MDNS6, LL_PEER, 17, 8);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_SRC);
    /* DAD: unspecified src + ICMPv6 NS to solicited-node = ok;
     * same src with UDP = refused. */
    el = build_eth(eth, SOL_MAC, OUR, UNSPEC, SOL_NODE, 58, 24);
    eth[14 + 40] = 135;
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_OK);
    el = build_eth(eth, SOL_MAC, OUR, UNSPEC, SOL_NODE, 17, 24);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_SRC);
    /* Oversize: plen honest but frame > MTU+14. */
    el = build_eth(eth, PEER, OUR, LL_OUR, LL_PEER, 6, 1484 - 40 + 1);
    assert(el == PLJ110_AWDLD_ETH_MAX + 1);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_BAD_BIG);
    el = build_eth(eth, PEER, OUR, LL_OUR, LL_PEER, 6, 1484 - 40);
    assert(plj110_awdld_check_eth(eth, el) == PLJ110_AWDLD_OK);
    assert(plj110_awdld_encap(eth, el, OUR, mpdu, sizeof mpdu) ==
           26 + 8 + 1484);

    /* RX packet search: 48 B RXD padding, then the MPDU. */
    el = build_eth(eth, OUR, PEER, LL_PEER, LL_OUR, 58, 32);
    eth[14 + 40] = 136;                                /* NA */
    ml = plj110_awdld_encap(eth, el, PEER, mpdu, sizeof mpdu);
    uint8_t pkt[2048] = {};
    memcpy(pkt + 48, mpdu, ml);
    assert(plj110_awdld_find_rx(pkt, 48 + ml, OUR, back, sizeof back) == el);
    assert(!memcmp(back, eth, el));
    memset(pkt, 0, sizeof pkt);                        /* beacon-ish noise */
    pkt[48] = 0x80;
    assert(plj110_awdld_find_rx(pkt, 512, OUR, back, sizeof back) == 0);

    /* Peer learning: refresh, DAD/multicast refused, eviction. */
    plj110_awdld_peers t = {};
    assert(plj110_awdld_peer_learn(&t, eth, el, 1000));
    assert(plj110_awdld_peer_learn(&t, eth, el, 2000)->rx == 2);
    assert(plj110_awdld_peer_count(&t, 2500, 1000) == 1);
    assert(plj110_awdld_peer_count(&t, 9000, 1000) == 0);
    el = build_eth(eth, SOL_MAC, PEER, UNSPEC, SOL_NODE, 58, 24);
    eth[14 + 40] = 135;
    assert(!plj110_awdld_peer_learn(&t, eth, el, 3000));
    for (unsigned i = 0; i < PLJ110_AWDLD_PEERS + 4; i++) {
        uint8_t m[6] = {0xaa,0xbb,0xcc,0xdd,0xee,(uint8_t)i};
        el = build_eth(eth, OUR, m, LL_PEER, LL_OUR, 17, 8);
        assert(plj110_awdld_peer_learn(&t, eth, el, 10000 + i));
    }
    assert(plj110_awdld_peer_count(&t, 20000, 100000) == PLJ110_AWDLD_PEERS);

    /* TXD fields: multicast vs unicast, TID/TGID/OMAC/widx packing. */
    uint32_t dw[8];
    plj110_awdld_txd(dw, 200, 6, true, 2, 1, 4);
    assert((dw[0] & 0xffff) == 232);
    assert((dw[1] & 0xfff) == 2);
    assert(((dw[1] >> 12) & 3) == 1);                  /* TGID */
    assert(((dw[1] >> 14) & 3) == 2);                  /* header format */
    assert(((dw[1] >> 16) & 0x1f) == 13);              /* 26/2 hdr len */
    assert(((dw[1] >> 21) & 0xf) == 6);                /* TID */
    assert(((dw[1] >> 25) & 0x3f) == 4);               /* own MAC idx */
    assert(dw[1] & (1u << 31));
    assert(dw[3] & (1u << 4)); assert(dw[3] & 1u);     /* BMC + NO_ACK */
    assert(!(dw[3] & (1u << 1)));                      /* never Protected */
    plj110_awdld_txd(dw, 200, 0, false, 2, 0, 4);
    assert(!(dw[3] & ((1u << 4) | 1u)));

    printf("awdl_data ok\n");
    return 0;
}
'''


class AwdlDataTest(unittest.TestCase):
    def test_header(self):
        self.assertTrue(HEADER.exists(), f'missing {HEADER}')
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
            self.assertIn('awdl_data ok', out.stdout)


if __name__ == '__main__':
    unittest.main()
