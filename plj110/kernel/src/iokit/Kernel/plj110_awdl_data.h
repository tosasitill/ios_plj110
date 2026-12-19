/* plj110_awdl_data.h -- AWDL data plane (IPv6) pure logic for ios_plj110.
 *
 * MT6653 firmware has no native AWDL, so the host owns the whole data
 * plane: awdl0 is an Ethernet-shaped ifnet (MTU 1484) whose frames are
 * IPv6 (link-local peer traffic: mDNS ff02::fb, ND, then AirDrop TCP).
 * On air an AWDL data frame is an 802.11 QoS-data MPDU with ToDS=FromDS=0
 * (IBSS-style addressing): A1 = peer/multicast DA, A2 = our AWDL MAC,
 * A3 = the fixed AWDL BSSID 00:25:00:ff:94:73, QoS control carrying the
 * TID, then LLC/SNAP + ethertype 0x86dd + the IPv6 packet. There is no
 * 802.11-layer encryption on AWDL; AirDrop confidentiality is TLS above.
 *
 * This header is hardware-free (stddef/stdint/string only) so the host
 * test in plj110/tools/test_awdl_data.py can pin every byte. The glue in
 * PLJ110WifiNet.inc owns the queues, the WFDMA rings and the ROC-window
 * gate; nothing here touches a register or pretends a frame was sent.
 */
#ifndef PLJ110_AWDL_DATA_H
#define PLJ110_AWDL_DATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static const uint8_t plj110_awdld_bssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
enum {
    PLJ110_AWDLD_MTU = 1484,            /* awdl0 MTU set by awdl_create_if */
    PLJ110_AWDLD_ETH_MAX = 14 + 1484,   /* largest Ethernet frame we queue */
    PLJ110_AWDLD_HDR_LEN = 26,          /* QoS data header incl. QoS control */
    PLJ110_AWDLD_PEERS = 16,
};

struct plj110_awdld_counters {
    uint32_t tx_queued, tx_sent, tx_drop_full, tx_drop_bad, tx_expired;
    uint32_t rx_frames, rx_bad, rx_other, rx_mcast;
};

/* Why an Ethernet frame is not acceptable AWDL IPv6 traffic (0 = ok). */
enum plj110_awdld_bad {
    PLJ110_AWDLD_OK = 0,
    PLJ110_AWDLD_BAD_SHORT,       /* < 14 + 40 */
    PLJ110_AWDLD_BAD_ETHERTYPE,   /* not 0x86dd: AWDL carries IPv6 only */
    PLJ110_AWDLD_BAD_VERSION,     /* IP version != 6 */
    PLJ110_AWDLD_BAD_PLEN,        /* payload-length field vs frame length
                                 (jumbograms, plen 0, are refused: MTU) */
    PLJ110_AWDLD_BAD_DST,         /* dst unspecified / loopback */
    PLJ110_AWDLD_BAD_MCAST_MAC,   /* IPv6 multicast but DA != 33:33:xx:xx:xx:xx
                                 of the low 32 bits, or unicast dst on a
                                 multicast DA */
    PLJ110_AWDLD_BAD_SRC,         /* src multicast, or unspecified outside
                                 DAD neighbour solicitation (ICMPv6 135) */
    PLJ110_AWDLD_BAD_BIG,         /* > PLJ110_AWDLD_ETH_MAX: stack must fragment */
};

static inline enum plj110_awdld_bad
plj110_awdld_check_eth(const uint8_t *eth, unsigned len)
{
    if (!eth || len < 14 + 40) return PLJ110_AWDLD_BAD_SHORT;
    if (len > PLJ110_AWDLD_ETH_MAX) return PLJ110_AWDLD_BAD_BIG;
    if (eth[12] != 0x86 || eth[13] != 0xdd) return PLJ110_AWDLD_BAD_ETHERTYPE;
    const uint8_t *ip = eth + 14;
    if ((ip[0] >> 4) != 6) return PLJ110_AWDLD_BAD_VERSION;
    unsigned plen = ((unsigned)ip[4] << 8) | ip[5];
    if (plen == 0 || 40 + plen != len - 14) return PLJ110_AWDLD_BAD_PLEN;
    const uint8_t *src = ip + 8, *dst = ip + 24;
    bool dst_mcast = dst[0] == 0xff;
    bool dst_unspec = true, dst_loop = dst[15] == 1;
    for (unsigned i = 0; i < 16; i++) {
        if (dst[i]) dst_unspec = false;
        if (i < 15 && dst[i]) dst_loop = false;
    }
    if (dst_unspec || dst_loop) return PLJ110_AWDLD_BAD_DST;
    bool da_mcast = (eth[0] & 1) != 0;
    if (dst_mcast) {
        if (eth[0] != 0x33 || eth[1] != 0x33 ||
            memcmp(eth + 2, dst + 12, 4) != 0)
            return PLJ110_AWDLD_BAD_MCAST_MAC;
    } else if (da_mcast) {
        return PLJ110_AWDLD_BAD_MCAST_MAC;
    }
    if (src[0] == 0xff) return PLJ110_AWDLD_BAD_SRC;
    bool src_unspec = true;
    for (unsigned i = 0; i < 16; i++) if (src[i]) src_unspec = false;
    if (src_unspec) {
        /* Only DAD: ICMPv6 neighbour solicitation to a solicited-node
         * multicast group may carry the unspecified source. */
        if (!(ip[6] == 58 && plen >= 4 && ip[40] == 135 && dst_mcast))
            return PLJ110_AWDLD_BAD_SRC;
    }
    return PLJ110_AWDLD_OK;
}

/* DSCP -> 802.11 TID (WMM UP). AirDrop bulk TCP is DSCP 0 -> TID 0
 * (AC_BE); mDNS/ND likewise. Voice-class markings keep their priority
 * so a future Sidecar/Rapport flow is not flattened. */
static inline uint8_t
plj110_awdld_tid(const uint8_t *eth, unsigned len)
{
    if (!eth || len < 14 + 4) return 0;
    unsigned dscp = (((unsigned)eth[14] & 0x0f) << 2) | (eth[15] >> 6);
    if (dscp >= 40) return 6;       /* EF / CS5+ : AC_VO */
    if (dscp >= 32) return 5;       /* CS4 / AF4x : AC_VI */
    if (dscp >= 24) return 4;       /* CS3 / AF3x : AC_VI low */
    if (dscp >= 16) return 3;       /* CS2 / AF2x : AC_BE high */
    if (dscp >= 8) return 2;        /* CS1        : AC_BK high */
    return 0;
}

/* Ethernet (IPv6) -> 802.11 QoS-data MPDU. our_mac is the AWDL MAC and
 * becomes A2 regardless of the Ethernet SA (the stack may hand us the
 * en0-derived address before VIRTUAL_IF_CREATE settles). Returns the
 * MPDU length, 0 on refusal. Sequence control is left 0: HW SN, as in
 * the station TX path. */
static inline unsigned
plj110_awdld_encap(const uint8_t *eth, unsigned len, const uint8_t our_mac[6],
               uint8_t *out, unsigned cap)
{
    if (plj110_awdld_check_eth(eth, len) != PLJ110_AWDLD_OK || !out) return 0;
    unsigned pl = len - 14;
    unsigned need = PLJ110_AWDLD_HDR_LEN + 8 + pl;
    if (cap < need) return 0;
    static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
    out[0] = 0x88; out[1] = 0x00;   /* QoS data, ToDS=FromDS=0, unprotected */
    out[2] = 0; out[3] = 0;         /* duration: HW */
    memcpy(out + 4, eth, 6);        /* A1 = DA (peer or 33:33 multicast) */
    memcpy(out + 10, our_mac, 6);   /* A2 = SA */
    memcpy(out + 16, plj110_awdld_bssid, 6);   /* A3 = AWDL BSSID */
    out[22] = 0; out[23] = 0;       /* sequence: HW SN */
    out[24] = plj110_awdld_tid(eth, len);      /* QoS control: TID, no EOSP/
                                              ack-policy/A-MSDU bits */
    out[25] = 0;
    memcpy(out + 26, snap, 6);
    memcpy(out + 32, eth + 12, 2);  /* ethertype 0x86dd */
    memcpy(out + 34, eth + 14, pl);
    return need;
}

/* 802.11 data MPDU -> Ethernet. Accepts QoS data (0x88) and plain data
 * (0x08) with DS bits 0 and A3 = AWDL BSSID, addressed to us or to a
 * multicast/broadcast DA, not from ourselves, unprotected (AWDL has no
 * link-layer keys; a Protected bit means this is not AWDL peer traffic
 * or the firmware already decrypted and re-marked it -- either way do
 * not guess). A-MSDU is refused (never negotiated). FCS is assumed
 * stripped by the firmware, matching plj110_rx_80211's station assumption.
 * Returns Ethernet length, 0 if not deliverable AWDL IPv6. */
static inline unsigned
plj110_awdld_decap(const uint8_t *h, unsigned len, const uint8_t our_mac[6],
               uint8_t *eth, unsigned cap)
{
    if (!h || !eth || len < 24 + 8 + 40) return 0;
    uint8_t fc0 = h[0], fc1 = h[1];
    if (fc0 != 0x88 && fc0 != 0x08) return 0;   /* data / QoS data only;
                                                   null variants excluded */
    if (fc1 & 0x03) return 0;                   /* ToDS/FromDS must be 0 */
    if (fc1 & 0x40) return 0;                   /* Protected */
    if (memcmp(h + 16, plj110_awdld_bssid, 6) != 0) return 0;
    const uint8_t *da = h + 4, *sa = h + 10;
    if (memcmp(da, our_mac, 6) != 0 && !(da[0] & 1)) return 0;
    if (memcmp(sa, our_mac, 6) == 0) return 0;  /* our own frame heard back */
    unsigned hl = 24;
    if (fc0 == 0x88) {
        if (h[24] & 0x80) return 0;             /* A-MSDU present */
        hl += 2;
        if (fc1 & 0x80) hl += 4;                /* +HTC (Order bit) */
    }
    if (len < hl + 8 + 40) return 0;
    const uint8_t *l = h + hl;
    static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
    if (memcmp(l, snap, 6) != 0) return 0;
    unsigned pl = len - hl - 8;
    if (14 + pl > cap) return 0;
    memcpy(eth, da, 6);
    memcpy(eth + 6, sa, 6);
    memcpy(eth + 12, l + 6, 2);
    memcpy(eth + 14, l + 8, pl);
    if (plj110_awdld_check_eth(eth, 14 + pl) != PLJ110_AWDLD_OK) return 0;
    return 14 + pl;
}

/* Find an AWDL data MPDU inside a raw RX packet. RXD group layout
 * varies, so -- like the beacon/action searches -- scan the first
 * ~196 bytes at 2-byte steps for a data header whose A3 is the AWDL
 * BSSID and let decap validate the rest. Returns Ethernet length. */
static inline unsigned
plj110_awdld_find_rx(const uint8_t *p, unsigned n, const uint8_t our_mac[6],
                 uint8_t *eth, unsigned cap)
{
    if (!p || n < 24 + 8 + 40) return 0;
    for (unsigned o = 16; o + 24 <= n && o <= 196; o += 2) {
        if (p[o] != 0x88 && p[o] != 0x08) continue;
        if (p[o + 1] & 0x43) continue;          /* DS bits / Protected */
        if (memcmp(p + o + 16, plj110_awdld_bssid, 6) != 0) continue;
        unsigned el = plj110_awdld_decap(p + o, n - o, our_mac, eth, cap);
        if (el) return el;
    }
    return 0;
}

/* Peer table: MAC <-> IPv6 bindings learned from received peer traffic
 * (A2 + IPv6 source). Used for presence accounting and to sanity-check
 * TX destinations; ND in the stack remains the authority for routing. */
struct plj110_awdld_peer {
    uint8_t mac[6];
    uint8_t ip6[16];
    uint64_t last_ms;
    uint32_t rx, tx;
    bool used;
};
struct plj110_awdld_peers {
    struct plj110_awdld_peer e[PLJ110_AWDLD_PEERS];
};

static inline struct plj110_awdld_peer *
plj110_awdld_peer_find(struct plj110_awdld_peers *t, const uint8_t mac[6])
{
    for (unsigned i = 0; i < PLJ110_AWDLD_PEERS; i++)
        if (t->e[i].used && memcmp(t->e[i].mac, mac, 6) == 0) return &t->e[i];
    return nullptr;
}

/* Learn/refresh from a received Ethernet frame. Returns the peer or
 * nullptr (multicast source, DAD unspecified source, table full of
 * fresher peers). Eviction is oldest-last_ms. */
static inline struct plj110_awdld_peer *
plj110_awdld_peer_learn(struct plj110_awdld_peers *t, const uint8_t *eth,
                    unsigned len, uint64_t now_ms)
{
    if (!t || plj110_awdld_check_eth(eth, len) != PLJ110_AWDLD_OK) return nullptr;
    if (eth[6] & 1) return nullptr;
    const uint8_t *src = eth + 14 + 8;
    bool unspec = true;
    for (unsigned i = 0; i < 16; i++) if (src[i]) unspec = false;
    if (unspec) return nullptr;
    struct plj110_awdld_peer *p = plj110_awdld_peer_find(t, eth + 6);
    if (!p) {
        unsigned slot = 0;
        uint64_t oldest = ~0ULL;
        for (unsigned i = 0; i < PLJ110_AWDLD_PEERS; i++) {
            if (!t->e[i].used) { slot = i; oldest = 0; break; }
            if (t->e[i].last_ms < oldest) { oldest = t->e[i].last_ms; slot = i; }
        }
        p = &t->e[slot];
        memset(p, 0, sizeof *p);
        memcpy(p->mac, eth + 6, 6);
        p->used = true;
    }
    memcpy(p->ip6, src, 16);
    p->last_ms = now_ms;
    p->rx++;
    return p;
}

static inline unsigned
plj110_awdld_peer_count(const struct plj110_awdld_peers *t, uint64_t now_ms,
                    uint64_t fresh_ms)
{
    unsigned n = 0;
    for (unsigned i = 0; i < PLJ110_AWDLD_PEERS; i++)
        if (t->e[i].used && now_ms - t->e[i].last_ms <= fresh_ms) n++;
    return n;
}

/* CONNAC3X TX descriptor (32 B) for an AWDL data MPDU, mirroring the
 * station plj110_tx_data layout field for field (gen4m nic_connac3x_tx.h):
 * DW0 total length + header-info length, DW1 widx/TGID/header-format/
 * 802.11 header length/TID (bits 21..24)/own-MAC index, DW2 DATA type,
 * DW3 BMC + NO_ACK for multicast (never Protected: AWDL is open at
 * this layer), DW6 fixed-rate housekeeping as the station path.
 * total = 32 (TXD) + mpdu_len. widx is the AWDL BSS broadcast WTBL
 * entry until a per-peer STAREC line lands; tgid comes from the ROC
 * grant (DBDC band), 0 before any grant. */
static inline void
plj110_awdld_txd(uint32_t dw[8], unsigned mpdu_len, uint8_t tid, bool multicast,
             unsigned widx, unsigned tgid, unsigned omac)
{
    unsigned total = 32 + mpdu_len;
    memset(dw, 0, 32);
    dw[0] = (total & 0xffff) |
            ((((16u + PLJ110_AWDLD_HDR_LEN + 6u) >> 1) & 0x7f) << 16) |
            (2u << 23) | (16u << 25);
    dw[1] = (widx & 0xfff) | ((tgid & 3) << 12) | (2u << 14) |
            ((PLJ110_AWDLD_HDR_LEN >> 1) << 16) | ((uint32_t)(tid & 0xf) << 21) |
            ((omac & 0x3f) << 25) | (1u << 31);
    dw[2] = (2u << 4) | (0x7fu << 16);          /* type DATA, lifetime max */
    dw[3] = (15u << 11) | (multicast ? ((1u << 4) | 1u) : 0u);
    dw[6] = (1u << 10) | (1u << 2) | (1u << 3) | (1u << 16) | (8u << 22);
}

#endif /* PLJ110_AWDL_DATA_H */
