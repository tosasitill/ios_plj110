#ifndef PLJ110_PD_CONTRACT_EVIDENCE_H
#define PLJ110_PD_CONTRACT_EVIDENCE_H

#include <stdint.h>

// Read-only consumer for a future, qualified port owner's serialized SPR
// sink events. NOT a TCPM, a wire parser, or authority to draw any current.
// No kernel provider is bound. Port polling and ALERT bits are not inputs.
class PLJ110PDContractEvidence {
public:
    enum Kind : uint8_t { Unknown, Fixed, PPS };
    enum Event : uint8_t { AttachSink, SourceCaps, RequestSent, Accepted,
        PowerReady, Detached, Reset, Fault, Rejected, LostOwner, TimedOut };
    struct Capability {
        Kind kind; // other PDO / APDO subtypes are Unknown; preserve indexing
        unsigned minMV, maxMV, maxMA;
    };
    struct Message {
        Event event;
        uint64_t epoch, sequence, observed, expires;
        unsigned transaction, position, mv, ma;
    };
    // A fresh, atomically sampled owner readback, NOT an inferred reading from
    // CC/VBUS, PD_CONNECT_PE_READY_SNK_APDO or battery current.
    struct Readback {
        uint64_t epoch, observed, expires;
        unsigned transaction, position, mv, ma;
        Kind selected;
        bool attachedSink, explicitContract;
    };

    // One instance per verified owner. Identity is supplied by its caller, not
    // by data on a wire. Epoch must strictly increase across loss of evidence.
    explicit PLJ110PDContractEvidence(const void *owner) : owner_(owner) {}
    bool invalidate() { phase_ = Idle; return false; }

    // Sequence counts only these normalized (deduplicated) observations,
    // not PD header message IDs. Deadline is the owner's monotonic deadline.
    bool consume(const void *owner, uint64_t now, const Message &m,
                 const Capability *caps = nullptr, unsigned count = 0) {
        if (!owner_ || owner != owner_ || m.observed > now || now >= m.expires ||
            m.observed < lastObserved_ || now < lastNow_) return invalidate();
        lastNow_ = now;
        if (m.event == AttachSink) {
            if (m.sequence != 1 || m.epoch <= epoch_) return invalidate();
            epoch_ = m.epoch;
            phase_ = Attached;
            transaction_ = 0;
        } else {
            if (phase_ == Idle || m.epoch != epoch_ || !m.sequence ||
                m.sequence != sequence_ + 1 || now >= expires_) return invalidate();
            switch (m.event) {
                case SourceCaps:
                    if (!caps || !count || count > 7 || caps[0].kind != Fixed ||
                        caps[0].minMV != 5000 || caps[0].maxMV != 5000 ||
                        !caps[0].maxMA) return invalidate();
                    for (unsigned i = 0; i < count; ++i) caps_[i] = caps[i];
                    count_ = count;
                    phase_ = Offered;
                    break;
                case RequestSent: {
                    if ((phase_ != Offered && phase_ != Ready) ||
                        m.transaction <= transaction_ || !m.position ||
                        m.position > count_ || !m.mv || !m.ma) return invalidate();
                    const Capability &c = caps_[m.position - 1];
                    if ((c.kind != Fixed && c.kind != PPS) ||
                        (c.kind == Fixed && c.minMV != c.maxMV) ||
                        !c.minMV || m.mv < c.minMV || m.mv > c.maxMV ||
                        m.ma > c.maxMA) return invalidate();
                    transaction_ = m.transaction;
                    request_ = m;
                    phase_ = Requested;
                    break;
                }
                case Rejected:
                    // Only an explicit rejection of this pending request leaves
                    // the current capabilities available for a fixed fallback.
                    if (phase_ != Requested || m.transaction != transaction_) return invalidate();
                    phase_ = Offered;
                    break;
                case Accepted:
                    if (phase_ != Requested || m.transaction != transaction_) return invalidate();
                    phase_ = Transition;
                    break;
                case PowerReady:
                    if (phase_ != Transition || m.transaction != transaction_) return invalidate();
                    phase_ = Ready;
                    break;
                default:
                    return invalidate();
            }
        }
        sequence_ = m.sequence;
        lastObserved_ = m.observed;
        expires_ = m.expires;
        return true;
    }

    Kind inspect(const void *owner, uint64_t now, const Readback &r) {
        if (!owner_ || owner != owner_ || now < lastNow_ || now >= expires_ ||
            r.epoch != epoch_ || !r.attachedSink || r.observed > now || now >= r.expires) {
            invalidate();
            return Unknown;
        }
        lastNow_ = now;
        if (phase_ != Ready) return Unknown;
        if (!r.explicitContract || r.observed < lastObserved_ ||
            r.transaction != transaction_ || r.position != request_.position ||
            r.mv != request_.mv || r.ma != request_.ma ||
            r.selected != caps_[request_.position - 1].kind) {
            invalidate();
            return Unknown;
        }
        lastObserved_ = r.observed;
        return r.selected;
    }

private:
    const void *const owner_;
    enum Phase : uint8_t { Idle, Attached, Offered, Requested, Transition, Ready };
    Phase phase_ = Idle;
    uint64_t epoch_ = 0, sequence_ = 0, lastObserved_ = 0, lastNow_ = 0, expires_ = 0;
    unsigned transaction_ = 0, count_ = 0;
    Capability caps_[7] = {};
    Message request_ = {};
};
#endif
