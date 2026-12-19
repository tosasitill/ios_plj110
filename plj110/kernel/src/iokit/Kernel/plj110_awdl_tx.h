/* plj110_awdl_tx.h -- AWDL PSF/MIF action-frame construction + TX scheduling
 * (pure logic, host-testable).
 *
 * Root cause this exists: MT6653 firmware has no native AWDL, so the host
 * must originate the Periodic Synchronization Frames (PSF, subtype 0) and
 * Master Indication Frames (MIF, subtype 3) itself; until now we only had
 * the RX probe (plj110_awdl_rx.h) and the ROC timing layer (plj110_awdl_roc.h),
 * nothing that could put a well-formed AWDL action frame on the air.
 *
 * Frame shape (public AWDL reverse engineering, OWL/Project Zero):
 *   802.11 mgmt action (fc 0xd0), DA broadcast, SA = awdl MAC,
 *   A3 = fixed AWDL BSSID 00:25:00:ff:94:73
 *   awdl_action: category 0x7f, OUI 00:17:f2, type 8, version 1.0 (0x10),
 *                subtype PSF=0 / MIF=3, reserved, phy_tx u32, target_tx u32
 *   TLVs {u8 type, u16 len LE, payload}; the first two must be
 *   type 4 (sync parameters) then type 6 (service parameters) -- the
 *   iOS/macOS parser checks that order, and that the sync TLV channel
 *   matches the channel the frame was received on. The glue must
 *   therefore only transmit while actually on cfg->current_channel
 *   (social channel dwell or a granted ROC window), never blindly on
 *   the STA channel.
 *
 * Sync parameters payload (71 B) embeds the channel sequence:
 *   next_aw_channel u8, tx_down_counter u16 (TU left in current AW),
 *   master_channel u8, guard_time u8, aw_period u16 TU, af_period u16 TU,
 *   flags u16, aw_ext_length u16, aw_com_length u16,
 *   remaining_aw_length u16, min_ext/max_ext_* u8 x4, master_addr[6],
 *   presence_mode u8, reserved u8, next_aw_seq u16, ap_alignment u16,
 *   chanseq {count u8 (=entries-1), encoding u8, duplicate_count u8,
 *            step_count u8, fill_channel u16, seq[16] u16}
 *   Each seq entry is {channel u8, flags u8} little-endian (channel in
 *   the low byte). One AW = aw_period TU (default 16), one extended AW
 *   (EAW, one chanseq entry) = 4 AWs = 64 TU; 16 EAWs = 1024 TU cycle.
 *
 * Election parameters (TLV 5, MIF, 18 B: flags u8, id u16,
 * distance_to_master u8, master_addr[6], master_metric u32,
 * self_metric u32; public AWDL reverse engineering,
 * awdl_frame_parser/OWL) are built by plj110_awdl_build_election()
 * and appended as the opaque payload below. Extra TLVs likewise.
 */
#ifndef PLJ110_AWDL_TX_H
#define PLJ110_AWDL_TX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110_AWDL_ACTION_CATEGORY 0x7fu
#define PLJ110_AWDL_ACTION_TYPE     8u
#define PLJ110_AWDL_ACTION_VERSION  0x10u   /* 1.0: major<<4 | minor */
#define PLJ110_AWDL_SUBTYPE_PSF     0u
#define PLJ110_AWDL_SUBTYPE_MIF     3u

#define PLJ110_AWDL_TLV_SERVICE_RESPONSE 2u
#define PLJ110_AWDL_TLV_SYNC_PARAMS      4u
#define PLJ110_AWDL_TLV_ELECTION         5u
#define PLJ110_AWDL_TLV_SERVICE_PARAMS   6u
#define PLJ110_AWDL_TLV_HT_CAPS          7u
#define PLJ110_AWDL_TLV_DATA_PATH        12u
#define PLJ110_AWDL_TLV_CHANSEQ          0x12u
#define PLJ110_AWDL_TLV_SYNC_TREE        0x14u

#define PLJ110_AWDL_SEQ_ENTRIES   16u
#define PLJ110_AWDL_TU_US         1024u
#define PLJ110_AWDL_AW_TU         16u       /* one availability window */
#define PLJ110_AWDL_EAW_TU        64u       /* 4 AWs, one chanseq entry */
#define PLJ110_AWDL_AF_TU         110u      /* action-frame period */
#define PLJ110_AWDL_SYNC_PAYLOAD  71u
#define PLJ110_AWDL_CHANSEQ_PAYLOAD 38u     /* 4 + 2 + 16*2 */
#define PLJ110_AWDL_FRAME_MAX     512u

static const uint8_t plj110_awdl_tx_bssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };
static const uint8_t plj110_awdl_tx_oui[3]   = { 0x00, 0x17, 0xf2 };

struct plj110_awdl_tx_cfg {
    uint8_t  own_mac[6];
    uint8_t  master_mac[6];        /* zero -> own_mac (we are master) */
    uint8_t  current_channel;      /* channel we will actually TX on */
    uint8_t  master_channel;       /* 0 -> current_channel */
    uint8_t  seq[PLJ110_AWDL_SEQ_ENTRIES]; /* EAW channels, 0 = empty */
    uint8_t  seq_flags;            /* per-entry flags byte; 0 -> 0x51 */
    uint16_t aw_period_tu;         /* 0 -> 16 */
    uint16_t af_period_tu;         /* 0 -> 110 */
    uint16_t sync_flags;           /* sync TLV flags; 0 -> 0x1800 */
    uint8_t  guard_time;           /* TU */
    uint8_t  presence_mode;        /* 0 -> 4 */
    /* Service parameters TLV (type 6): 3 unknown bytes + sui + bitmask. */
    uint8_t  service_unk[3];
    uint16_t service_sui;
    uint32_t service_bitmask;
    /* Election TLV (type 5) opaque payload for MIF; NULL/0 = omit. */
    const uint8_t *election_payload;
    unsigned election_len;
    /* Extra TLVs appended verbatim after chanseq (already TLV-framed). */
    const uint8_t *extra_tlvs;
    unsigned extra_len;
};

struct plj110_awdl_tx_state {
    uint64_t anchor_us;            /* start of AW seq 0 (monotonic) */
    uint64_t next_psf_us;
    uint64_t next_mif_us;
    uint32_t mif_period_us;        /* 0 -> one chanseq cycle (1024 TU) */
    uint16_t seq_ctrl;             /* 802.11 sequence number (<<4 on wire) */
    uint32_t psf_sent, mif_sent, build_fail;
};

static inline void plj110_awdl_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static inline void plj110_awdl_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static inline bool plj110_awdl_is_social(uint8_t ch)
{
    return ch == 6 || ch == 44 || ch == 149;
}

/* Default advertised channel sequence (EAW entries): sparse social
 * presence (149/44) so ROC airtime stays a minority of the cycle and
 * the STA keeps its channel. Once a peer is learned the glue masks
 * this onto the peer's own social EAWs instead. */
static inline void
plj110_awdl_default_seq(uint8_t seq[PLJ110_AWDL_SEQ_ENTRIES])
{
    memset(seq, 0, PLJ110_AWDL_SEQ_ENTRIES);
    seq[0] = 149; seq[4] = 44; seq[8] = 149; seq[12] = 44;
}

/* Stable non-zero service user identifier from our MAC: peers key
 * service state on sui, and 0 reads as "no service" (the old glue
 * sent sui/bitmask both zero). */
static inline uint16_t
plj110_awdl_service_sui(const uint8_t mac[6])
{
    uint16_t s = (uint16_t)(mac[3] << 8 | mac[4]) ^ (uint16_t)(mac[5] * 0x9e37u);
    return s ? s : 1;
}

#define PLJ110_AWDL_ELECTION_PAYLOAD 18u
/* Build an election-parameters payload. distance 0 + master == own
 * MAC claims mastership; a follower passes distance = peer+1 and the
 * peer's master/metric so the cluster keeps one master. */
static inline unsigned
plj110_awdl_build_election(uint8_t out[PLJ110_AWDL_ELECTION_PAYLOAD],
                       uint8_t flags, uint16_t id, uint8_t distance,
                       const uint8_t master_addr[6],
                       uint32_t master_metric, uint32_t self_metric)
{
    memset(out, 0, PLJ110_AWDL_ELECTION_PAYLOAD);
    out[0] = flags;
    plj110_awdl_put16(out + 1, id);
    out[3] = distance;
    memcpy(out + 4, master_addr, 6);
    plj110_awdl_put32(out + 10, master_metric);
    plj110_awdl_put32(out + 14, self_metric);
    return PLJ110_AWDL_ELECTION_PAYLOAD;
}

/* Timing derived from the anchor: which AW/EAW we are in, TU left in the
 * current AW, and the next EAW channel. Peers use tx_down_counter +
 * next_aw_seq to phase-lock, so these must be honest, not constants. */
struct plj110_awdl_tx_timing {
    uint16_t next_aw_seq;          /* AW counter of the next AW */
    uint16_t tx_down_counter;      /* TU remaining in current AW */
    uint8_t  eaw_index;            /* current chanseq entry */
    uint8_t  next_aw_channel;      /* channel of next EAW (0 if empty) */
};

static inline void
plj110_awdl_tx_timing_at(const struct plj110_awdl_tx_cfg *cfg, uint64_t anchor_us,
                     uint64_t now_us, struct plj110_awdl_tx_timing *out)
{
    uint32_t aw_tu = cfg->aw_period_tu ? cfg->aw_period_tu : PLJ110_AWDL_AW_TU;
    uint64_t aw_us = (uint64_t)aw_tu * PLJ110_AWDL_TU_US;
    uint64_t rel = now_us >= anchor_us ? now_us - anchor_us : 0;
    uint64_t aw_idx = aw_us ? rel / aw_us : 0;
    uint64_t into = aw_us ? rel % aw_us : 0;
    out->next_aw_seq = (uint16_t)(aw_idx + 1);
    out->tx_down_counter = (uint16_t)((aw_us - into) / PLJ110_AWDL_TU_US);
    out->eaw_index = (uint8_t)((aw_idx / 4) % PLJ110_AWDL_SEQ_ENTRIES);
    out->next_aw_channel =
        cfg->seq[(out->eaw_index + 1) % PLJ110_AWDL_SEQ_ENTRIES];
}

static inline unsigned
plj110_awdl_put_chanseq(uint8_t *p, const struct plj110_awdl_tx_cfg *cfg)
{
    uint8_t flags = cfg->seq_flags ? cfg->seq_flags : 0x51;
    p[0] = PLJ110_AWDL_SEQ_ENTRIES - 1;    /* count = entries - 1 */
    p[1] = 3;                          /* encoding */
    p[2] = 0;                          /* duplicate_count */
    p[3] = 3;                          /* step_count */
    plj110_awdl_put16(p + 4, 0xffff);      /* fill_channel */
    for (unsigned i = 0; i < PLJ110_AWDL_SEQ_ENTRIES; i++) {
        p[6 + 2 * i] = cfg->seq[i];
        p[7 + 2 * i] = cfg->seq[i] ? flags : 0;
    }
    return PLJ110_AWDL_CHANSEQ_PAYLOAD;
}

static inline unsigned
plj110_awdl_put_tlv(uint8_t *out, unsigned cap, unsigned o, uint8_t type,
                const uint8_t *payload, unsigned len)
{
    if (o + 3 + len > cap) return 0;
    out[o] = type;
    plj110_awdl_put16(out + o + 1, (uint16_t)len);
    if (len) memcpy(out + o + 3, payload, len);
    return o + 3 + len;
}

/* Build one PSF/MIF 802.11 action frame. phy_tx/target_tx are the AWDL
 * header timestamps (microseconds, low 32 bits). Returns frame length
 * or 0 on bad input / insufficient capacity. */
static inline unsigned
plj110_awdl_build_action(uint8_t *out, unsigned cap,
                     const struct plj110_awdl_tx_cfg *cfg, uint8_t subtype,
                     const struct plj110_awdl_tx_timing *timing,
                     uint32_t phy_tx_us, uint32_t target_tx_us,
                     uint16_t seq_ctrl)
{
    if (!out || !cfg || !timing) return 0;
    if (subtype != PLJ110_AWDL_SUBTYPE_PSF && subtype != PLJ110_AWDL_SUBTYPE_MIF)
        return 0;
    if (!cfg->current_channel) return 0;
    unsigned need = 24 + 16 + (3 + PLJ110_AWDL_SYNC_PAYLOAD) + (3 + 9) +
                    (3 + PLJ110_AWDL_CHANSEQ_PAYLOAD) + cfg->extra_len;
    if (subtype == PLJ110_AWDL_SUBTYPE_MIF && cfg->election_payload)
        need += 3 + cfg->election_len;
    if (cap < need) return 0;
    memset(out, 0, need);

    /* 802.11 header: action, broadcast DA, SA own, A3 AWDL BSSID. */
    out[0] = 0xd0;                     /* mgmt, subtype 13 */
    memset(out + 4, 0xff, 6);
    memcpy(out + 10, cfg->own_mac, 6);
    memcpy(out + 16, plj110_awdl_tx_bssid, 6);
    plj110_awdl_put16(out + 22, (uint16_t)(seq_ctrl << 4));
    unsigned o = 24;

    /* awdl_action fixed header. */
    out[o] = PLJ110_AWDL_ACTION_CATEGORY;
    memcpy(out + o + 1, plj110_awdl_tx_oui, 3);
    out[o + 4] = PLJ110_AWDL_ACTION_TYPE;
    out[o + 5] = PLJ110_AWDL_ACTION_VERSION;
    out[o + 6] = subtype;
    plj110_awdl_put32(out + o + 8, phy_tx_us);
    plj110_awdl_put32(out + o + 12, target_tx_us);
    o += 16;

    /* TLV 4: sync parameters (must be first). */
    uint8_t sp[PLJ110_AWDL_SYNC_PAYLOAD];
    memset(sp, 0, sizeof sp);
    uint16_t aw_tu = cfg->aw_period_tu ? cfg->aw_period_tu : PLJ110_AWDL_AW_TU;
    sp[0] = timing->next_aw_channel ? timing->next_aw_channel
                                    : cfg->current_channel;
    plj110_awdl_put16(sp + 1, timing->tx_down_counter);
    sp[3] = cfg->master_channel ? cfg->master_channel : cfg->current_channel;
    sp[4] = cfg->guard_time;
    plj110_awdl_put16(sp + 5, aw_tu);
    plj110_awdl_put16(sp + 7, cfg->af_period_tu ? cfg->af_period_tu
                                            : PLJ110_AWDL_AF_TU);
    plj110_awdl_put16(sp + 9, cfg->sync_flags ? cfg->sync_flags : 0x1800);
    plj110_awdl_put16(sp + 11, aw_tu);     /* aw_ext_length */
    plj110_awdl_put16(sp + 13, aw_tu);     /* aw_com_length */
    plj110_awdl_put16(sp + 15, timing->tx_down_counter); /* remaining_aw_length */
    sp[17] = 3; sp[18] = 3; sp[19] = 3; sp[20] = 3;  /* min/max ext */
    const uint8_t *master = cfg->master_mac;
    bool master_zero = true;
    for (int i = 0; i < 6; i++) if (master[i]) master_zero = false;
    memcpy(sp + 21, master_zero ? cfg->own_mac : master, 6);
    sp[27] = cfg->presence_mode ? cfg->presence_mode : 4;
    plj110_awdl_put16(sp + 29, timing->next_aw_seq);
    /* ap_alignment (31..32) stays 0: no AP alignment claimed. */
    plj110_awdl_put_chanseq(sp + 33, cfg);
    o = plj110_awdl_put_tlv(out, cap, o, PLJ110_AWDL_TLV_SYNC_PARAMS, sp, sizeof sp);
    if (!o) return 0;

    /* TLV 6: service parameters (must be second). */
    uint8_t svc[9];
    memcpy(svc, cfg->service_unk, 3);
    plj110_awdl_put16(svc + 3, cfg->service_sui);
    plj110_awdl_put32(svc + 5, cfg->service_bitmask);
    o = plj110_awdl_put_tlv(out, cap, o, PLJ110_AWDL_TLV_SERVICE_PARAMS, svc, sizeof svc);
    if (!o) return 0;

    /* MIF carries election parameters when the election layer supplies
     * them; PSF stays lean (sync + service + chanseq). */
    if (subtype == PLJ110_AWDL_SUBTYPE_MIF && cfg->election_payload &&
        cfg->election_len) {
        o = plj110_awdl_put_tlv(out, cap, o, PLJ110_AWDL_TLV_ELECTION,
                            cfg->election_payload, cfg->election_len);
        if (!o) return 0;
    }

    /* TLV 0x12: standalone channel sequence (same body as embedded). */
    uint8_t cs[PLJ110_AWDL_CHANSEQ_PAYLOAD];
    plj110_awdl_put_chanseq(cs, cfg);
    o = plj110_awdl_put_tlv(out, cap, o, PLJ110_AWDL_TLV_CHANSEQ, cs, sizeof cs);
    if (!o) return 0;

    if (cfg->extra_tlvs && cfg->extra_len) {
        if (o + cfg->extra_len > cap) return 0;
        memcpy(out + o, cfg->extra_tlvs, cfg->extra_len);
        o += cfg->extra_len;
    }
    return o;
}

/* Scheduler: PSF every af_period, MIF every mif_period (default one
 * full chanseq cycle). Returns subtype due at now_us, or -1. Missed
 * periods are skipped, not burst-replayed (stale sync data is worse
 * than a gap). Call plj110_awdl_tx_mark_sent after a successful queue. */
static inline int
plj110_awdl_tx_due(struct plj110_awdl_tx_state *st, const struct plj110_awdl_tx_cfg *cfg,
               uint64_t now_us)
{
    if (!st || !cfg) return -1;
    if (!st->anchor_us) st->anchor_us = now_us;
    if (now_us >= st->next_mif_us) return PLJ110_AWDL_SUBTYPE_MIF;
    if (now_us >= st->next_psf_us) return PLJ110_AWDL_SUBTYPE_PSF;
    return -1;
}

static inline void
plj110_awdl_tx_mark_sent(struct plj110_awdl_tx_state *st,
                     const struct plj110_awdl_tx_cfg *cfg, uint8_t subtype,
                     uint64_t now_us)
{
    uint32_t af_tu = cfg->af_period_tu ? cfg->af_period_tu : PLJ110_AWDL_AF_TU;
    uint64_t af_us = (uint64_t)af_tu * PLJ110_AWDL_TU_US;
    uint64_t mif_us = st->mif_period_us ? st->mif_period_us
                                        : (uint64_t)PLJ110_AWDL_EAW_TU *
                                              PLJ110_AWDL_SEQ_ENTRIES * PLJ110_AWDL_TU_US;
    if (subtype == PLJ110_AWDL_SUBTYPE_MIF) {
        st->mif_sent++;
        st->next_mif_us = now_us + mif_us;
        st->next_psf_us = now_us + af_us;  /* MIF also syncs; no PSF burst */
    } else {
        st->psf_sent++;
        st->next_psf_us = now_us + af_us;
    }
    st->seq_ctrl = (uint16_t)((st->seq_ctrl + 1) & 0xfff);
}

#ifdef __cplusplus
}
#endif
#endif /* PLJ110_AWDL_TX_H */
