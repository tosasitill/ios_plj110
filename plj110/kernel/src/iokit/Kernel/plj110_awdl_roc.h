/* plj110_awdl_roc.h -- host-software AWDL remain-on-channel (ROC) sync scheduler.
 *
 * Root cause this exists: MT6653 firmware has no native AWDL (gen4m has no
 * awdl path), so the AWDL availability-window / channel-sequence timing must
 * be owned by the host and expressed to firmware only as CNM channel
 * privilege requests (UNI_CMD_ID_CNM 0x27, CH_REQ_TYPE_ROC=1, verified in
 * gen4m include/nic/wlan_def.h ENUM_CH_REQ_TYPE: JOIN=0 ROC=1 OFFCHNL_TX=2).
 *
 * This header is the pure timing/policy layer: no IOKit, no DMA, no globals.
 * The driver glue (PLJ110WifiNet.inc) owns unicmd TX/RX and a timer; it feeds
 * this layer a monotonic microsecond clock plus the local/peer channel
 * sequences learned from AWDL sync TLVs, and executes the returned plan:
 *   at request_at_us  send the CNM ROC payload (plj110_awdl_roc_build_req)
 *   on grant event    plj110_awdl_roc_on_grant() -> stay, or abort if too late
 *   at abort_at_us    send the CNM abort payload (plj110_awdl_roc_build_abort)
 * Keeping it header-only/pure makes the sync maths host-testable
 * (plj110/tools/test_awdl_roc.py) before any radio time is spent on it.
 *
 * Timing model (all parameters, defaults are the AWDL values):
 *   - channel sequence: 16 slots; one slot = 16 TU = 16384 us by default,
 *     so one sequence period = 262144 us. slot_us is configurable because
 *     the peer sync TLV is the authority, not this default.
 *   - anchor_us is the monotonic start time of slot 0 of some period.
 *   - a slot is usable only where local_seq[i] == peer_seq[i] != 0.
 *   - consecutive usable slots on the same channel coalesce into one ROC
 *     window (chanseqs repeat a channel for many slots; re-requesting ROC
 *     every 16 ms would churn CNM and risk grant gaps mid-window).
 *   - request lead time adapts to measured CNM grant latency (EMA), because
 *     a fixed lead either wastes STA airtime or misses the window head.
 */
#ifndef PLJ110_AWDL_ROC_H
#define PLJ110_AWDL_ROC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110_AWDL_SEQ_LEN        16u
#define PLJ110_AWDL_SLOT_US        16384u   /* 16 TU */
#define PLJ110_AWDL_REQ_JOIN       0u       /* ENUM_CH_REQ_TYPE, gen4m wlan_def.h */
#define PLJ110_AWDL_REQ_ROC        1u
#define PLJ110_AWDL_REQ_OFFCHNL_TX 2u
#define PLJ110_AWDL_CNM_CMD        0x27u    /* UNI_CMD_ID_CNM */
#define PLJ110_AWDL_DBDC_AUTO      0xffu

enum plj110_awdl_roc_action {
    PLJ110_AWDL_ROC_NONE = 0,        /* no common slot in the search horizon */
    PLJ110_AWDL_ROC_REQUEST,         /* issue CNM ROC at request_at_us */
    PLJ110_AWDL_ROC_ON_CHANNEL,      /* STA already on that channel: no ROC needed */
};

struct plj110_awdl_roc_cfg {
    uint64_t anchor_us;                    /* start of slot 0 (monotonic) */
    uint32_t slot_us;                      /* 0 -> PLJ110_AWDL_SLOT_US */
    uint32_t lead_us;                      /* CNM grant lead; 0 -> adaptive/default */
    uint32_t guard_us;                     /* stop TX this long before window end */
    uint32_t min_window_us;                /* shortest usable remainder; 0 -> 2000 */
    uint32_t max_roc_us;                   /* cap one ROC (STA starvation); 0 -> 4 slots */
    uint8_t  local_seq[PLJ110_AWDL_SEQ_LEN];   /* 0 = empty slot */
    uint8_t  peer_seq[PLJ110_AWDL_SEQ_LEN];    /* 0 = empty slot */
    uint8_t  sta_channel;                  /* 0 = STA not associated */
    uint8_t  bss_index;                    /* CNM ucBssIndex (AWDL BSS, not AIS 0) */
    uint8_t  token;                        /* CNM privilege token, caller-owned */
};

struct plj110_awdl_roc_plan {
    enum plj110_awdl_roc_action action;
    uint8_t  channel;
    uint8_t  rf_band;            /* gen4m eRfBand: 1 = 2.4 GHz, 2 = 5 GHz */
    uint16_t freq_mhz;
    uint8_t  slot_index;         /* first slot of the (coalesced) window */
    uint8_t  slot_count;         /* slots coalesced into this window */
    uint64_t window_start_us;
    uint64_t window_end_us;      /* exclusive, before guard */
    uint64_t request_at_us;      /* window_start - lead (clamped to now) */
    uint64_t abort_at_us;        /* window_end - guard */
    uint32_t roc_interval_ms;    /* CNM u4MaxInterval to request */
    bool     late;               /* request_at already passed; window in progress */
};

static inline uint32_t plj110_awdl_slot_us(const struct plj110_awdl_roc_cfg *c)
{
    return c->slot_us ? c->slot_us : PLJ110_AWDL_SLOT_US;
}

static inline uint16_t plj110_awdl_freq_mhz(uint8_t ch)
{
    if (ch == 0) return 0;
    if (ch <= 14) return (uint16_t)(2407u + 5u * ch);   /* ch6 -> 2437 */
    return (uint16_t)(5000u + 5u * ch);                 /* ch44 -> 5220, ch149 -> 5745 */
}

static inline uint8_t plj110_awdl_rf_band(uint8_t ch)
{
    return ch <= 14 ? 1u : 2u;
}

/* Slot index / period offset for an absolute time. Times before the anchor
 * wrap into earlier periods via signed division, so a stale anchor (peer
 * sync learned seconds ago) still yields the correct phase. */
static inline void plj110_awdl_phase(const struct plj110_awdl_roc_cfg *c, uint64_t now_us,
                                 int64_t *period_out, uint32_t *slot_out,
                                 uint64_t *slot_start_out)
{
    int64_t slot = (int64_t)plj110_awdl_slot_us(c);
    int64_t rel = (int64_t)now_us - (int64_t)c->anchor_us;
    int64_t idx = rel >= 0 ? rel / slot : -((-rel + slot - 1) / slot);
    int64_t period = idx >= 0 ? idx / (int64_t)PLJ110_AWDL_SEQ_LEN
                              : -((-idx + (int64_t)PLJ110_AWDL_SEQ_LEN - 1) / (int64_t)PLJ110_AWDL_SEQ_LEN);
    uint32_t s = (uint32_t)(idx - period * (int64_t)PLJ110_AWDL_SEQ_LEN);
    if (period_out) *period_out = period;
    if (slot_out) *slot_out = s;
    if (slot_start_out)
        *slot_start_out = (uint64_t)((int64_t)c->anchor_us +
            (period * (int64_t)PLJ110_AWDL_SEQ_LEN + (int64_t)s) * slot);
}

/* Find the next usable common-channel window at or after now_us.
 * Searches two full periods so a window that started just before now (still
 * usable remainder) and the next period's first window are both considered. */
static inline bool plj110_awdl_roc_plan_next(const struct plj110_awdl_roc_cfg *c,
                                         uint64_t now_us,
                                         struct plj110_awdl_roc_plan *out)
{
    if (!c || !out) return false;
    memset(out, 0, sizeof *out);
    out->action = PLJ110_AWDL_ROC_NONE;

    uint32_t slot_us = plj110_awdl_slot_us(c);
    uint32_t min_window = c->min_window_us ? c->min_window_us : 2000u;
    uint32_t max_roc = c->max_roc_us ? c->max_roc_us : 4u * slot_us;
    uint32_t lead = c->lead_us ? c->lead_us : 3000u;

    int64_t period; uint32_t cur_slot; uint64_t cur_start;
    plj110_awdl_phase(c, now_us, &period, &cur_slot, &cur_start);

    /* Walk slots from the current one; coalesce a same-channel run. */
    for (uint32_t step = 0; step < 2u * PLJ110_AWDL_SEQ_LEN; step++) {
        uint32_t idx = cur_slot + step;
        uint32_t s = idx % PLJ110_AWDL_SEQ_LEN;
        uint8_t ch = c->local_seq[s];
        if (ch == 0 || ch != c->peer_seq[s]) continue;

        uint64_t start = cur_start + (uint64_t)step * slot_us;
        /* Extend over consecutive same-channel common slots, capped. */
        uint32_t count = 1;
        while (count < PLJ110_AWDL_SEQ_LEN &&
               (uint64_t)(count + 1u) * slot_us <= max_roc) {
            uint32_t ns = (s + count) % PLJ110_AWDL_SEQ_LEN;
            /* Do not coalesce across a period boundary: the peer sequence
             * may be re-learned there and the anchor re-based. */
            if (s + count >= PLJ110_AWDL_SEQ_LEN) break;
            if (c->local_seq[ns] != ch || c->peer_seq[ns] != ch) break;
            count++;
        }
        uint64_t end = start + (uint64_t)count * slot_us;
        if (end <= now_us) continue;                    /* already over */
        if (start < now_us && end - now_us < min_window) {
            step += count - 1u;                          /* remainder too short */
            continue;
        }

        out->channel = ch;
        out->rf_band = plj110_awdl_rf_band(ch);
        out->freq_mhz = plj110_awdl_freq_mhz(ch);
        out->slot_index = (uint8_t)s;
        out->slot_count = (uint8_t)count;
        out->window_start_us = start;
        out->window_end_us = end;
        out->late = start < now_us;
        out->request_at_us = start > lead ? start - lead : 0;
        if (out->request_at_us < now_us) out->request_at_us = now_us;
        out->abort_at_us = end > c->guard_us ? end - c->guard_us : end;
        uint64_t dur_ms = (end - (start > now_us ? start : now_us) + 999u) / 1000u;
        out->roc_interval_ms = (uint32_t)(dur_ms ? dur_ms : 1u);
        out->action = (c->sta_channel == ch) ? PLJ110_AWDL_ROC_ON_CHANNEL
                                             : PLJ110_AWDL_ROC_REQUEST;
        return true;
    }
    return false;
}

/* --- CNM payloads: byte layout identical to plj110_radio_ch_privilege() in
 * PLJ110WifiNet.inc (join path, device-proven), with reqType=ROC and the ROC
 * interval. 4-byte unicmd pad, then tag/len TLV. --- */
#define PLJ110_AWDL_ROC_REQ_LEN   28u   /* 4 pad + 24 tag */
#define PLJ110_AWDL_ROC_ABORT_LEN 16u   /* 4 pad + 12 tag */

static inline unsigned plj110_awdl_roc_build_req(const struct plj110_awdl_roc_cfg *c,
                                             const struct plj110_awdl_roc_plan *p,
                                             uint8_t out[PLJ110_AWDL_ROC_REQ_LEN])
{
    memset(out, 0, PLJ110_AWDL_ROC_REQ_LEN);
    uint8_t *t = out + 4;
    t[0] = 0; t[2] = 24;                 /* tag CH_PRIVILEGE_REQ, len 24 */
    t[4] = c->bss_index;
    t[5] = c->token;
    t[6] = p->channel;                   /* ucPrimaryChannel */
    t[7] = 0;                            /* ucRfSco */
    t[8] = p->rf_band;                   /* ucRfBand */
    t[9] = 0;                            /* ucRfChannelWidth 20 MHz */
    t[10] = p->channel;                  /* seg1 */
    t[11] = 0;                           /* seg2 */
    t[12] = 0; t[13] = p->channel; t[14] = 0;  /* fromAP width/seg1/seg2 */
    t[15] = PLJ110_AWDL_REQ_ROC;             /* ucReqType */
    uint32_t iv = p->roc_interval_ms;
    memcpy(t + 16, &iv, 4);              /* u4MaxInterval (ms) */
    t[20] = PLJ110_AWDL_DBDC_AUTO;           /* ucDBDCBand: grant names the band */
    return PLJ110_AWDL_ROC_REQ_LEN;
}

static inline unsigned plj110_awdl_roc_build_abort(const struct plj110_awdl_roc_cfg *c,
                                               uint8_t out[PLJ110_AWDL_ROC_ABORT_LEN])
{
    memset(out, 0, PLJ110_AWDL_ROC_ABORT_LEN);
    uint8_t *t = out + 4;
    t[0] = 1; t[2] = 12;                 /* tag CH_PRIVILEGE_ABORT, len 12 */
    t[4] = c->bss_index;
    t[5] = c->token;
    t[6] = PLJ110_AWDL_DBDC_AUTO;
    return PLJ110_AWDL_ROC_ABORT_LEN;
}

/* Parse a UNI_EVENT_CNM_CH_PRIVILEGE_GRANT tag body (the bytes after the
 * event pad; in PLJ110WifiNet.inc this is ev+48). Returns false on a grant that
 * is not ours / not ROC / not the requested channel, so glue never treats a
 * stray join grant as AWDL airtime. dbdc_band_out is the HW band the grant
 * names (TXD TGID source, as on the join path). */
static inline bool plj110_awdl_roc_parse_grant(const uint8_t *g, unsigned len,
                                           uint8_t want_token, uint8_t want_channel,
                                           uint8_t *status_out, uint8_t *dbdc_band_out,
                                           uint32_t *interval_ms_out)
{
    if (!g || len < 20u) return false;
    uint16_t tag, glen;
    memcpy(&tag, g, 2);
    memcpy(&glen, g + 2, 2);
    if (tag != 0 || glen < 20u) return false;
    /* g[4]=bss g[5]=token g[6]=status g[7]=primary ch g[8]=sco g[9]=band
     * g[10]=width g[11]=seg1 g[12]=seg2 g[13]=req type g[14]=dbdc band */
    if (g[5] != want_token || g[7] != want_channel || g[13] != PLJ110_AWDL_REQ_ROC)
        return false;
    if (status_out) *status_out = g[6];
    if (dbdc_band_out) *dbdc_band_out = g[14];
    if (interval_ms_out) memcpy(interval_ms_out, g + 16, 4);
    return g[6] == 0;
}

/* --- Adaptive lead + grant accounting --- */
struct plj110_awdl_roc_stats {
    uint32_t grant_latency_ema_us;   /* 0 = no sample yet */
    uint32_t windows_planned;
    uint32_t windows_granted;
    uint32_t windows_missed_late;    /* grant arrived with < min_window left */
    uint32_t windows_denied;         /* grant status != 0 */
};

static inline uint32_t plj110_awdl_roc_adaptive_lead_us(const struct plj110_awdl_roc_stats *s)
{
    if (!s || s->grant_latency_ema_us == 0) return 3000u;
    uint32_t lead = s->grant_latency_ema_us * 2u + 500u;
    if (lead < 1000u) lead = 1000u;
    if (lead > 8000u) lead = 8000u;  /* > half a slot of lead eats STA airtime */
    return lead;
}

/* Record a grant for plan p requested at request_sent_us, granted now.
 * Returns true if the remainder is still usable; false means abort at once
 * and count the window missed (do not TX into the next slot's channel). */
static inline bool plj110_awdl_roc_on_grant(struct plj110_awdl_roc_stats *s,
                                        const struct plj110_awdl_roc_cfg *c,
                                        const struct plj110_awdl_roc_plan *p,
                                        uint64_t request_sent_us, uint64_t now_us,
                                        uint8_t grant_status)
{
    uint32_t min_window = c->min_window_us ? c->min_window_us : 2000u;
    if (grant_status != 0) { if (s) s->windows_denied++; return false; }
    if (s && now_us > request_sent_us) {
        uint32_t sample = (uint32_t)(now_us - request_sent_us);
        s->grant_latency_ema_us = s->grant_latency_ema_us
            ? (s->grant_latency_ema_us * 3u + sample) / 4u : sample;
    }
    if (p->window_end_us <= now_us || p->window_end_us - now_us < min_window) {
        if (s) s->windows_missed_late++;
        return false;
    }
    if (s) s->windows_granted++;
    return true;
}

/* Re-anchor from a peer sync observation: peer says its next slot-0 (or a
 * known slot) starts at peer_next_us in our monotonic clock (glue converts
 * the PSF/MSF timestamp + AW offset). Snapping the anchor wholesale on every
 * PSF would jitter ROC requests; instead move at most max_step_us per sync
 * toward the observation (phase-locked loop), returning the applied shift. */
static inline int64_t plj110_awdl_roc_reanchor(struct plj110_awdl_roc_cfg *c,
                                           uint64_t observed_anchor_us,
                                           uint32_t max_step_us)
{
    uint32_t period = plj110_awdl_slot_us(c) * PLJ110_AWDL_SEQ_LEN;
    int64_t diff = (int64_t)observed_anchor_us - (int64_t)c->anchor_us;
    /* Reduce to the nearest equivalent anchor (phase only matters). */
    diff %= (int64_t)period;
    if (diff > (int64_t)period / 2) diff -= (int64_t)period;
    if (diff < -(int64_t)period / 2) diff += (int64_t)period;
    int64_t step = diff;
    if (max_step_us) {
        if (step > (int64_t)max_step_us) step = (int64_t)max_step_us;
        if (step < -(int64_t)max_step_us) step = -(int64_t)max_step_us;
    }
    c->anchor_us = (uint64_t)((int64_t)c->anchor_us + step);
    return step;
}

#ifdef __cplusplus
}
#endif
#endif /* PLJ110_AWDL_ROC_H */
