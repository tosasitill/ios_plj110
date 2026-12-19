#ifndef PLJ110_PPS_POLICY_H
#define PLJ110_PPS_POLICY_H

#include "PLJ110ChargePortLease.h"
#include "PLJ110PDContractEvidence.h"

// Sink policy for a single serialized, qualified TCPM owner. No built-in
// provider, hardware access, authentication or current-limit programming.
// All time values are monotonic milliseconds in the same clock domain.
// Call receive() on owner events and arm the owner's timer via nextWakeMS().
// The owner enforces deadlines/protections independently of this workloop.
class PLJ110PPSPolicy {
public:
    using PD = PLJ110PDContractEvidence;
    enum class Result { Off, Pending, Fixed, PPS, Draining, Reentered };
    enum class Action { StartPPS, RefreshPPS, Fixed, RetunePPS };
    enum class Submit { Unknown, Queued, RefusedBeforeSend };
    enum class End { Cancel, Invalid, OwnerLost, Timeout, Detached, Fault, Rejected };

    // Must be a fresh approval from the provider, NOT the adapter's rating.
    // ceiling includes instantaneous connector, battery, charger, cable,
    // thermal and board limits. Zero fixedMA prohibits fallback.
    struct Grant {
        uint64_t epoch, observed, expires;
        unsigned ceilingMV, ceilingMA;
        unsigned ppsMV, ppsMA, fixedMA;
        unsigned refreshAfterMS, requestLifetimeMS;
        bool attachedSink, protectedPath, ppsAllowed;
    };
    struct Request {
        Action action;
        uint64_t epoch, ticket;
        unsigned transaction, position, mv, ma;
    };
    struct Fence {
        uint64_t epoch, ticket, observed, expires;
        bool quiescent;
    };
    struct Owner {
        void *context;
        uint64_t (*clockMS)(void *);
        // False means definite refusal without side effects. The software lease
        // is never a substitute for the protocol controller's ownership check.
        bool (*claim)(void *, uint64_t epoch, uint64_t ticket);
        bool (*admit)(void *, uint64_t epoch, uint64_t ticket, Grant &);
        // The owner atomically rechecks its safety limits, capability position
        // and exclusive lease at submit. Queued != sent != accepted. A received
        // RequestSent must identify this exact request. No synchronous reentry.
        Submit (*submit)(void *, const Request &, uint64_t &sendDeadlineMS);
        bool (*readback)(void *, uint64_t epoch, uint64_t ticket, PD::Readback &);
        // Idempotent. Cancel queued work, end PPS using the protected owner
        // policy and confirm quiescence before relinquishing the shared port.
        bool (*quiesce)(void *, uint64_t epoch, uint64_t ticket, End, Fence &);
    };

    PLJ110PPSPolicy(PLJ110ChargePortLease &lease, const Owner &owner)
        : lease_(lease), ops_(owner), proof_(owner.context) {}
    PLJ110PPSPolicy(const PLJ110PPSPolicy &) = delete;
    PLJ110PPSPolicy &operator=(const PLJ110PPSPolicy &) = delete;

    Result receive(const void *sender, uint64_t now, const PD::Message &m,
                   const PD::Capability *caps = nullptr, unsigned count = 0) {
        return step(sender, now, &m, caps, count);
    }
    Result tick(uint64_t now) { return step(ops_.context, now, nullptr, nullptr, 0); }

    // A separate, serialized owner policy event, never a user-supplied
    // voltage/current. Neither an ordinary timer nor a stale grant may tune.
    Result retune(const void *sender, uint64_t epoch, uint64_t ticket, uint64_t now) {
        if (busy_) return interrupt();
        if (sender != ops_.context || epoch != epoch_ || ticket != ticket_)
            return phase_ == Idle ? Result::Off : Result::Pending;
        return step(sender, now, nullptr, nullptr, 0, true);
    }

    // Owner must drain to Off before destroying either object. Draining is
    // retried only on an owner wake/tick, not by resubmitting a power request.
    Result stop() {
        if (busy_) return interrupt();
        busy_ = true;
        Result r = close(End::Cancel);
        busy_ = false;
        return r;
    }
    uint64_t nextWakeMS() const {
        if (phase_ == Idle || phase_ == Drain) return 0;
        uint64_t t = earlier(deadline_, grant_.expires);
        if (phase_ == Active) {
            t = earlier(t, proofExpiry_);
            if (request_.action != Action::Fixed) t = earlier(t, refreshAt_);
        }
        return earlier(t, renewBy_);
    }

private:
    enum Phase { Idle, WaitCaps, WaitSent, WaitAccept, WaitReady, Active, Drain };
    static constexpr PLJ110ChargePortMode mode = PLJ110ChargePortMode::PD;
    static uint64_t earlier(uint64_t a, uint64_t b) { return a < b ? a : b; }
    static bool pps(const Request &r) { return r.action != Action::Fixed; }
    bool owned() const {
        return !interrupted_ && !lease_.usbPriority() && lease_.owns(mode, epoch_, ticket_);
    }
    Result interrupt() { interrupted_ = true; return Result::Reentered; }
    Result close(End why) {
        proof_.invalidate();
        if (phase_ == Idle) return Result::Off;
        // A failed or nested operation may still be stopped. Reentry *during*
        // the stop callback, however, cannot prove this ticket is drained.
        interrupted_ = false;
        if (phase_ != Drain) {
            reason_ = why;
            phase_ = Drain;
            uint64_t at = ops_.clockMS(ops_.context);
            stopAt_ = at < lastNow_ ? lastNow_ : at;
        }
        if (!lease_.owns(mode, epoch_, ticket_)) return Result::Draining;
        Fence fence = {};
        bool ok = ops_.quiesce(ops_.context, epoch_, ticket_, reason_, fence);
        uint64_t at = ops_.clockMS(ops_.context);
        if (at < lastNow_) return Result::Draining;
        lastNow_ = at;
        if (interrupted_ || !ok || !fence.quiescent || fence.epoch != epoch_ ||
            fence.ticket != ticket_ || fence.observed < stopAt_ ||
            fence.observed > at || at >= fence.expires ||
            !(detached_ ? lease_.releaseAfterDetach(mode, epoch_, ticket_) :
                          lease_.release(mode, epoch_, ticket_))) return Result::Draining;
        phase_ = Idle;
        return Result::Off;
    }
    // The caller's event time cannot prove a callback returned before expiry.
    bool current(uint64_t &now) {
        uint64_t at = ops_.clockMS(ops_.context);
        if (at < now || at < lastNow_ || !owned()) return false;
        now = lastNow_ = at;
        return now < deadline_ && now < renewBy_ &&
            (!grant_.expires || now < grant_.expires) &&
            (phase_ != Active || now < proofExpiry_);
    }
    bool approved(uint64_t &now) {
        Grant g = {};
        if (!current(now) || !ops_.admit(ops_.context, epoch_, ticket_, g) || !current(now) ||
            g.epoch != epoch_ || g.observed < grant_.observed || g.observed > now ||
            now >= g.expires || !g.attachedSink || !g.protectedPath ||
            !g.ceilingMV || !g.ceilingMA) return false;
        // A tightened refresh budget cannot extend an outstanding request;
        // require the owner to drain and reacquire rather than change policy
        // under an in-flight transaction.
        if (phase_ != WaitCaps && pps(request_) &&
            (g.refreshAfterMS != grant_.refreshAfterMS ||
             g.requestLifetimeMS != grant_.requestLifetimeMS)) return false;
        grant_ = g;
        return true;
    }
    bool permitted(const Request &r) const {
        if (!r.ma || r.ma > grant_.ceilingMA || r.ma > 5000 || r.mv > grant_.ceilingMV)
            return false;
        if (!pps(r))
            return r.position == 1 && r.mv == 5000 && r.ma == grant_.fixedMA && !(r.ma % 10);
        return grant_.ppsAllowed && r.mv == grant_.ppsMV && r.ma == grant_.ppsMA &&
            r.mv >= 3300 && r.mv <= 21000 && !(r.mv % 20) && !(r.ma % 50) &&
            grant_.refreshAfterMS && grant_.refreshAfterMS < grant_.requestLifetimeMS &&
            grant_.requestLifetimeMS <= 10000; // USB-IF tPPSRequest maximum
    }
    Result enqueue(uint64_t now, Action action) {
        if (!owned() || nextTransaction_ == UINT32_MAX) return close(End::OwnerLost);
        const bool fixed = action == Action::Fixed;
        Request r = {action, epoch_, ticket_, ++nextTransaction_,
                     fixed ? 1u : position_, fixed ? 5000u : grant_.ppsMV,
                     fixed ? grant_.fixedMA : grant_.ppsMA};
        if (!permitted(r) || !r.position || (fixed && r.ma > fixedMax_) ||
            (!fixed && (r.mv < apdo_.minMV || r.mv > apdo_.maxMV || r.ma > apdo_.maxMA)) ||
            (!fixed && UINT64_MAX - now < grant_.requestLifetimeMS))
            return close(End::Invalid);
        uint64_t until = 0;
        queuedAt_ = now;
        Submit s = ops_.submit(ops_.context, r, until);
        if (!current(now)) return close(End::OwnerLost);
        if (s == Submit::RefusedBeforeSend && !fixed) return fallback(now);
        if (s != Submit::Queued || until <= now) return close(End::Rejected);
        request_ = r;
        phase_ = WaitSent;
        deadline_ = earlier(deadline_, until);
        return Result::Pending;
    }
    Result fallback(uint64_t now) {
        if (!approved(now) || !grant_.fixedMA) return close(End::Rejected);
        return enqueue(now, Action::Fixed);
    }
    Result choose(uint64_t now, const PD::Capability *caps, unsigned count) {
        // proof_ has checked count and that PDO #1 is fixed vSafe5V.
        fixedMax_ = caps[0].maxMA;
        if (fixedMax_ > 5000 || fixedMax_ % 10) return close(End::Invalid);
        // Malformed provider input is not a missing APDO; don't mask it
        // with an automatically selected fallback.
        if (grant_.ppsAllowed && !permitted({Action::StartPPS, epoch_, ticket_,
                0, 0, grant_.ppsMV, grant_.ppsMA})) return close(End::Invalid);
        for (unsigned i = 1; grant_.ppsAllowed && i < count; ++i) {
            const auto &c = caps[i];
            if (c.kind != PD::PPS) continue;
            if (c.minMV < 3300 || c.maxMV > 21000 || c.minMV > c.maxMV ||
                c.minMV % 100 || c.maxMV % 100 || !c.maxMA || c.maxMA > 5000 ||
                c.maxMA % 50) return close(End::Invalid);
            if (grant_.ppsMV >= c.minMV && grant_.ppsMV <= c.maxMV &&
                grant_.ppsMA <= c.maxMA) {
                apdo_ = c;
                position_ = i + 1;
                return enqueue(now, Action::StartPPS);
            }
        }
        return fallback(now);
    }
    bool confirmed(uint64_t &now) {
        PD::Readback rb = {};
        if (!owned() || !ops_.readback(ops_.context, epoch_, ticket_, rb) || !current(now) ||
            proof_.inspect(ops_.context, now, rb) != (pps(request_) ? PD::PPS : PD::Fixed))
            return false;
        proofExpiry_ = rb.expires;
        proofObserved_ = rb.observed;
        return true;
    }
    Result begin(uint64_t now, const PD::Message &m) {
        if (!ops_.context || !ops_.clockMS || !ops_.claim || !ops_.admit || !ops_.submit ||
            !ops_.readback || !ops_.quiesce ||
            !proof_.consume(ops_.context, now, m)) return Result::Off;
        detached_ = false;
        epoch_ = m.epoch;
        ticket_ = lease_.acquire(mode, epoch_);
        if (!ticket_) return Result::Off;
        uint64_t at = ops_.clockMS(ops_.context);
        if (!owned() || at < now || at >= m.expires || !ops_.claim(ops_.context, epoch_, ticket_)) {
            lease_.release(mode, epoch_, ticket_);
            return Result::Off;
        }
        lastNow_ = at;
        phase_ = WaitCaps;
        grant_ = {};
        grant_.observed = m.observed;
        deadline_ = m.expires;
        renewBy_ = UINT64_MAX;
        nextTransaction_ = 0;
        if (!approved(now)) return close(End::OwnerLost);
        return Result::Pending;
    }
    Result advance(const void *sender, uint64_t now, const PD::Message *m,
                   const PD::Capability *caps, unsigned count, bool adjust) {
        // A confirmed unplug retires *all* clients of this connection,
        // including when it arrives during an earlier failed stop. Then a
        // fence observed before the unplug is no longer sufficient.
        if (phase_ != Idle && sender == ops_.context && m && m->event == PD::Detached &&
            m->epoch == epoch_ && !detached_) {
            detached_ = true;
            if (phase_ == Drain) {
                const uint64_t at = ops_.clockMS(ops_.context);
                stopAt_ = at > lastNow_ ? at : lastNow_;
            }
        }
        if (phase_ == Drain) return close(reason_);
        if (sender != ops_.context || now < lastNow_) return close(End::Invalid);
        lastNow_ = now;
        if (phase_ == Idle)
            return m && m->event == PD::AttachSink ? begin(now, *m) : Result::Off;
        if (!owned()) return close(End::OwnerLost);
        if (m && m->event == PD::Detached) return close(End::Detached);
        if (m && (m->event == PD::Fault || m->event == PD::Reset)) return close(End::Fault);
        if (m && m->event == PD::LostOwner) return close(End::OwnerLost);
        if ((m && m->event == PD::TimedOut) || now >= deadline_ || now >= grant_.expires ||
            now >= renewBy_ || (phase_ == Active && now >= proofExpiry_))
            return close(End::Timeout);
        const uint64_t previous = grant_.observed;
        if (!approved(now)) return close(End::OwnerLost);
        if (adjust) {
            // The existing contract must still be safe during transition.
            // No policy-selected downshift is a substitute for a fault stop.
            if (phase_ != Active || !pps(request_) || !grant_.ppsAllowed ||
                grant_.observed <= previous || grant_.observed <= proofObserved_ ||
                request_.mv > grant_.ceilingMV || request_.ma > grant_.ceilingMA ||
                (request_.mv == grant_.ppsMV && request_.ma == grant_.ppsMA) ||
                !confirmed(now)) return close(End::Invalid);
            return enqueue(now, Action::RetunePPS);
        }
        if (phase_ != WaitCaps && !permitted(request_)) return close(End::Invalid);
        if (!m) {
            if (phase_ != Active) return Result::Pending;
            if (!confirmed(now)) return close(End::Invalid);
            if (pps(request_) && now >= refreshAt_) return enqueue(now, Action::RefreshPPS);
            return pps(request_) ? Result::PPS : Result::Fixed;
        }
        if (m->event == PD::AttachSink || !proof_.consume(sender, now, *m, caps, count))
            return close(End::Invalid);
        deadline_ = m->expires;
        if (phase_ == WaitCaps && m->event == PD::SourceCaps) return choose(now, caps, count);
        if (m->transaction != request_.transaction) return close(End::Invalid);
        if (phase_ == WaitSent && m->event == PD::RequestSent) {
            if (m->observed < queuedAt_ || m->position != request_.position ||
                m->mv != request_.mv || m->ma != request_.ma) return close(End::Invalid);
            if (pps(request_)) {
                if (UINT64_MAX - m->observed < grant_.requestLifetimeMS)
                    return close(End::Invalid);
                renewBy_ = m->observed + grant_.requestLifetimeMS;
                refreshAt_ = m->observed + grant_.refreshAfterMS;
                if (now >= refreshAt_) return close(End::Timeout);
            }
            phase_ = WaitAccept;
            return Result::Pending;
        }
        if (phase_ == WaitAccept && m->event == PD::Rejected)
            return pps(request_) ? fallback(now) : close(End::Rejected);
        if (phase_ == WaitAccept && m->event == PD::Accepted) {
            phase_ = WaitReady;
            return Result::Pending;
        }
        if (phase_ == WaitReady && m->event == PD::PowerReady) {
            if (!confirmed(now)) return close(End::Invalid);
            if (pps(request_) && now >= refreshAt_) return close(End::Timeout);
            phase_ = Active;
            if (!pps(request_)) renewBy_ = UINT64_MAX;
            return pps(request_) ? Result::PPS : Result::Fixed;
        }
        return close(End::Invalid);
    }
    Result step(const void *sender, uint64_t now, const PD::Message *m,
                const PD::Capability *caps, unsigned count, bool adjust = false) {
        if (busy_) return interrupt();
        busy_ = true;
        interrupted_ = false;
        Result r = advance(sender, now, m, caps, count, adjust);
        busy_ = false;
        return r;
    }

    PLJ110ChargePortLease &lease_;
    const Owner ops_;
    PD proof_;
    Phase phase_ = Idle;
    End reason_ = End::Cancel;
    bool busy_ = false, interrupted_ = false, detached_ = false;
    PD::Capability apdo_ = {};
    uint64_t proofObserved_ = 0;
    Grant grant_ = {};
    Request request_ = {};
    unsigned nextTransaction_ = 0, position_ = 0, fixedMax_ = 0;
    uint64_t epoch_ = 0, ticket_ = 0, lastNow_ = 0, deadline_ = 0, queuedAt_ = 0;
    uint64_t renewBy_ = 0, refreshAt_ = 0, proofExpiry_ = 0, stopAt_ = 0;
};
#endif
