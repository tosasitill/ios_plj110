/* plj110_awdl_rx.h -- AWDL action-frame RX probe (pure logic, host-testable).
 *
 * Root cause this exists: MT6653 firmware has no native AWDL, and our
 * driver only ever looked for mgmt frames addressed to us
 * (plj110_find_mgmt requires DA == our MAC). AWDL PSF/MIF action frames are
 * sent to the broadcast DA ff:ff:ff:ff:ff:ff with A3 = the fixed AWDL
 * BSSID 00:25:00:ff:94:73, category 0x7f, OUI 00:17:f2 -- so even if
 * firmware delivered them, we silently dropped them in software.
 *
 * Two unknowns this probe separates:
 *   1. Software: detector below recognises broadcast/multicast action
 *      frames inside RX4/RX7 packets (same offset search as scan_take).
 *   2. Firmware: does MT6653 deliver action frames to the host at all
 *      outside a P2P role? gen4m gates that on the RX packet filter:
 *      PARAM_PACKET_FILTER_ACTION_FRAME (0x40000000, wlan_oid.h), set
 *      via UNI_CMD_ID_BAND_CONFIG 0x08 tag 2 (SET_RX_FILTER),
 *      ucDbdcIdx = ENUM_BAND_ALL 0xfe (nic_uni_cmd_event.c
 *      nicUniCmdSetRxFilter). P2P mgmt-frame registration is exactly
 *      "set that bit" (p2p_func.c p2pFuncMgmtFrameRegister).
 *      Broadcast mgmt already reaches us (beacons in scan_take, DA
 *      ff:ff:ff:ff:ff:ff, no DA check), so the filter bit is the only
 *      firmware-side gate we know of; sniffer mode 0x24 is the fallback
 *      if the bit alone does not deliver.
 *
 * Counters distinguish the outcomes on device:
 *   action_any > 0, awdl == 0  -> firmware delivers action, no AWDL peer
 *                                 heard (channel/dwell or peer inactive)
 *   awdl > 0                   -> PSF/MIF received; sync TLV present
 *                                 means the host-software AWDL stack has
 *                                 its RX primitive.
 *   all zero with filter set   -> firmware still filtering; try sniffer.
 */
#ifndef PLJ110_AWDL_RX_H
#define PLJ110_AWDL_RX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* gen4m include/wlan_oid.h PARAM_PACKET_FILTER_* */
#define PLJ110_RXF_DIRECTED       0x00000001u
#define PLJ110_RXF_MULTICAST      0x00000002u
#define PLJ110_RXF_ALL_MULTICAST  0x00000004u
#define PLJ110_RXF_BROADCAST      0x00000008u
#define PLJ110_RXF_PROMISCUOUS    0x00000020u
#define PLJ110_RXF_PROBE_REQ      0x80000000u
#define PLJ110_RXF_ACTION_FRAME   0x40000000u
#define PLJ110_RXF_AUTH           0x20000000u
#define PLJ110_RXF_ASSOC_REQ      0x10000000u
/* Keep the data path exactly as Android's OS filter would have it and add
 * action frames; never set only the action bit (that would starve data). */
#define PLJ110_RXF_AWDL_PROBE     (PLJ110_RXF_DIRECTED | PLJ110_RXF_MULTICAST | \
                               PLJ110_RXF_ALL_MULTICAST | PLJ110_RXF_BROADCAST | \
                               PLJ110_RXF_ACTION_FRAME)

#define PLJ110_AWDL_BAND_CONFIG_CMD 0x08u  /* UNI_CMD_ID_BAND_CONFIG */
#define PLJ110_AWDL_RX_FILTER_TAG   2u     /* UNI_CMD_BAND_CONFIG_TAG_SET_RX_FILTER */
#define PLJ110_AWDL_BAND_ALL        0xfeu  /* ENUM_BAND_ALL */

/* UNI_CMD_BAND_CONFIG {ucDbdcIdx, pad[3]} + SET_RX_FILTER tag
 * {u16 tag, u16 len=8, u32 filter}. Returns payload length (12) or 0. */
static inline unsigned
plj110_awdl_rx_filter_payload(uint8_t *out, unsigned cap, uint32_t filter)
{
    if (!out || cap < 12) return 0;
    memset(out, 0, 12);
    out[0] = PLJ110_AWDL_BAND_ALL;
    out[4] = PLJ110_AWDL_RX_FILTER_TAG;            /* u16 LE tag */
    out[6] = 8;                                /* u16 LE length incl header */
    memcpy(out + 8, &filter, 4);
    return 12;
}

enum plj110_awdl_da_kind {
    PLJ110_AWDL_DA_OTHER = 0,
    PLJ110_AWDL_DA_BROADCAST,
    PLJ110_AWDL_DA_MULTICAST,
    PLJ110_AWDL_DA_UNICAST_US,
};

struct plj110_awdl_rx_hit {
    bool     action;          /* any mgmt action frame (subtype 13) */
    bool     awdl;            /* A3 == AWDL BSSID and Apple vendor action */
    unsigned offset;          /* 802.11 header offset inside the RX packet */
    unsigned frame_len;       /* bytes from header to packet end (upper bound) */
    uint8_t  da_kind;         /* enum plj110_awdl_da_kind */
    uint8_t  sa[6];
    uint8_t  category;        /* body[0], 0x7f for vendor-specific */
    uint8_t  oui[3];
    uint8_t  type;            /* awdl_action.type (raw) */
    uint8_t  version;         /* awdl_action.version (raw) */
    uint8_t  subtype;         /* awdl_action.subtype (raw: PSF/MIF) */
    bool     has_sync_tlv;    /* TLV type 4 present */
    bool     has_service_tlv; /* TLV type 6 present */
    unsigned tlv_count;
    /* Parsed sync parameters (TLV 4, 71 B payload; layout mirrors
     * plj110_awdl_tx.h). Zeroed when absent/short. */
    uint8_t  sync_next_aw_channel;
    uint16_t sync_tx_down_counter; /* TU left in current AW */
    uint8_t  sync_master_channel;
    uint16_t sync_aw_period_tu;
    uint16_t sync_af_period_tu;
    uint8_t  sync_master_addr[6];
    uint8_t  sync_presence_mode;
    uint16_t sync_next_aw_seq;
    uint8_t  sync_seq[16];         /* embedded chanseq EAW channels */
    /* Parsed election parameters (TLV 5, 18 B: flags, id u16,
     * distance, master[6], master_metric u32, self_metric u32 --
     * public AWDL reverse engineering, awdl_frame_parser/OWL). */
    bool     has_election_tlv;
    uint8_t  elect_flags;
    uint16_t elect_id;
    uint8_t  elect_distance;
    uint8_t  elect_master_addr[6];
    uint32_t elect_master_metric;
    uint32_t elect_self_metric;
    /* Parsed service parameters (TLV 6, 9 B: unk[3], sui u16,
     * bitmask u32). */
    uint8_t  service_unk[3];
    uint16_t service_sui;
    uint32_t service_bitmask;
    /* Standalone chanseq TLV (0x12) channels, when present. */
    bool     has_chanseq_tlv;
    uint8_t  chanseq[16];
};

struct plj110_awdl_rx_counters {
    uint32_t packets;
    uint32_t action_any;
    uint32_t action_broadcast;
    uint32_t awdl;
    uint32_t awdl_sync;
    uint8_t  last_sa[6];
    uint8_t  last_subtype;
};

static const uint8_t plj110_awdl_bssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
static const uint8_t plj110_awdl_oui[3] = { 0x00, 0x17, 0xf2 };

/* Scan an RX4/RX7 packet for an action frame. Offset search mirrors
 * plj110_scan_take/plj110_find_mgmt (RXD group headers vary, 802.11 header sits
 * at an even offset in [16,196]). Returns true if an action frame was
 * found; hit->awdl distinguishes AWDL from other action traffic.
 * our_mac may be NULL (then unicast-to-us is never reported). */
static inline bool
plj110_awdl_rx_probe(const uint8_t *p, unsigned n, const uint8_t our_mac[6],
                 struct plj110_awdl_rx_hit *hit)
{
    if (!p || !hit) return false;
    memset(hit, 0, sizeof *hit);
    for (unsigned o = 16; o + 24 <= n && o <= 196; o += 2) {
        if (p[o] != 0xd0) continue;            /* mgmt, subtype 13 = action */
        if (p[o + 1] & 0x03) continue;         /* ToDS/FromDS must be clear */
        const uint8_t *da = p + o + 4, *sa = p + o + 10, *a3 = p + o + 16;
        if (!(da[0] & 1) && !(our_mac && !memcmp(da, our_mac, 6)))
            continue;                          /* not bcast/mcast/us: likely
                                                  a false positive in payload */
        hit->action = true;
        hit->offset = o;
        hit->frame_len = n - o;
        memcpy(hit->sa, sa, 6);
        bool bcast = true;
        for (int i = 0; i < 6; i++) if (da[i] != 0xff) bcast = false;
        hit->da_kind = bcast ? PLJ110_AWDL_DA_BROADCAST
                       : (da[0] & 1) ? PLJ110_AWDL_DA_MULTICAST
                                     : PLJ110_AWDL_DA_UNICAST_US;
        if (n - o < 24 + 4) return true;       /* action, body truncated */
        const uint8_t *body = p + o + 24;
        unsigned blen = n - o - 24;
        hit->category = body[0];
        memcpy(hit->oui, body + 1, 3);
        hit->awdl = !memcmp(a3, plj110_awdl_bssid, 6) && body[0] == 0x7f &&
                    !memcmp(body + 1, plj110_awdl_oui, 3);
        if (!hit->awdl || blen < 16) return true;
        /* awdl_action: category, oui[3], type, version, subtype, rsv,
         * phy_tx u32, target_tx u32 = 16 B, then TLVs {u8 type, u16 len}. */
        hit->type = body[4];
        hit->version = body[5];
        hit->subtype = body[6];
        unsigned q = 16;
        while (q + 3 <= blen) {
            unsigned tl = body[q + 1] | ((unsigned)body[q + 2] << 8);
            if (q + 3 + tl > blen) break;
            const uint8_t *v = body + q + 3;
            if (body[q] == 4) {
                hit->has_sync_tlv = true;
                if (tl >= 71) {
                    hit->sync_next_aw_channel = v[0];
                    hit->sync_tx_down_counter = v[1] | (v[2] << 8);
                    hit->sync_master_channel = v[3];
                    hit->sync_aw_period_tu = v[5] | (v[6] << 8);
                    hit->sync_af_period_tu = v[7] | (v[8] << 8);
                    memcpy(hit->sync_master_addr, v + 21, 6);
                    hit->sync_presence_mode = v[27];
                    hit->sync_next_aw_seq = v[29] | (v[30] << 8);
                    for (unsigned i = 0; i < 16; i++)
                        hit->sync_seq[i] = v[33 + 6 + 2 * i];
                }
            } else if (body[q] == 5 && tl >= 18) {
                hit->has_election_tlv = true;
                hit->elect_flags = v[0];
                hit->elect_id = v[1] | (v[2] << 8);
                hit->elect_distance = v[3];
                memcpy(hit->elect_master_addr, v + 4, 6);
                memcpy(&hit->elect_master_metric, v + 10, 4);
                memcpy(&hit->elect_self_metric, v + 14, 4);
            } else if (body[q] == 6) {
                hit->has_service_tlv = true;
                if (tl >= 9) {
                    memcpy(hit->service_unk, v, 3);
                    hit->service_sui = v[3] | (v[4] << 8);
                    memcpy(&hit->service_bitmask, v + 5, 4);
                }
            } else if (body[q] == 0x12 && tl >= 38) {
                hit->has_chanseq_tlv = true;
                for (unsigned i = 0; i < 16; i++)
                    hit->chanseq[i] = v[6 + 2 * i];
            }
            hit->tlv_count++;
            q += 3 + tl;
        }
        return true;
    }
    return false;
}

static inline void
plj110_awdl_rx_count(struct plj110_awdl_rx_counters *c,
                 const struct plj110_awdl_rx_hit *hit)
{
    if (!c) return;
    c->packets++;
    if (!hit || !hit->action) return;
    c->action_any++;
    if (hit->da_kind == PLJ110_AWDL_DA_BROADCAST) c->action_broadcast++;
    if (!hit->awdl) return;
    c->awdl++;
    if (hit->has_sync_tlv) c->awdl_sync++;
    memcpy(c->last_sa, hit->sa, 6);
    c->last_subtype = hit->subtype;
}

#ifdef __cplusplus
}
#endif
#endif /* PLJ110_AWDL_RX_H */
