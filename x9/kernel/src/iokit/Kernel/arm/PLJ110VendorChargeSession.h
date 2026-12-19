#ifndef PLJ110_VENDOR_CHARGE_SESSION_H
#define PLJ110_VENDOR_CHARGE_SESSION_H

#include "PLJ110ChargePortLease.h"

// Serialized, non-reentrant client of a trusted board owner's normal policy.
// There is deliberately no hardware/provider registration or default binding.
// The owner, not this client, owns CPA, authentication, pump, protection,
// watchdogs and the actual DP/DM, PHY and interrupt handoff.
class PLJ110VendorChargeSession {
public:
    using Mode = PLJ110ChargePortMode;
    struct Key {
        Mode mode;
        uint64_t epoch, ticket;
    };
    enum class Path : uint8_t { Unknown, Idle, VOOC, UFCS }; // Idle DP/DM = back at AP
    enum class Stage : uint8_t { Unknown, Available, Pending, Charging, Denied, Ended };
    enum class Dispatch : uint8_t { Uncertain, Refused, Queued };
    enum class Phase : uint8_t { Idle, Waiting, Running, Stopping, Quarantined };
    enum class Reason : uint8_t {
        None, Unbound, Invalid, Busy, USB, Detached, Fault, Conflict, Denied,
        Uncertain, LostEvidence, Timeout, Cancelled, LostLease
    };

    // One coherent, uniquely sequenced observation, not a merge of cached MMS
    // events. Deadlines and timestamps share the owner's monotonic clock.
    struct Sample {
        Key key;
        uint64_t sequence, observed, expires;
        Stage stage;
        Path cpa, phy, irq, dpdm;
        Mode negotiated; // VOOC-family detection alone is not SuperVOOC
        bool attachedSink, usbIdle, exclusive, protectionOK, fault;
        bool admitted;   // owner verified cable, adapter and required authentication
        bool pumpOK, powerConfirmed;
        bool fenced;     // terminal: no in-flight work or power path left for key
    };

    struct Owner {
        void *context;
        bool (*sample)(void *, const Key &, Sample &);
        // Atomically revalidate the observed permit and reserve all resources
        // before requesting normal policy. Refused guarantees NO side effect.
        Dispatch (*request)(void *, const Key &, uint64_t permitSequence);
        // Cancel/stop THIS request only, even if submission was uncertain.
        // Never act on a different attach. Queueing is not a release receipt.
        Dispatch (*stop)(void *, const Key &);
        // Same monotonic milliseconds as deadlines; a workloop event time
        // cannot bound time spent in provider callbacks or waiting on I2C.
        uint64_t (*clockMS)(void *);
    };

    explicit PLJ110VendorChargeSession(PLJ110ChargePortLease &port) : port_(port), owner_{} {}
    PLJ110VendorChargeSession(PLJ110ChargePortLease &port, const Owner &owner)
        : port_(port), owner_(owner) {}
    PLJ110VendorChargeSession(const PLJ110VendorChargeSession &) = delete;
    PLJ110VendorChargeSession &operator=(const PLJ110VendorChargeSession &) = delete;

    Phase phase() const { return phase_; }
    Reason reason() const { return reason_; }
    // Preserve the first stop reason separately from an explicit detach
    // that can arrive later while quarantined or still waiting for a fence.
    bool sawDetach() const { return detached_; }
    Key key() const { return key_; }
    // Hard validity boundary, not a request to renew stale evidence. The
    // provider must schedule its normal observations BEFORE this deadline.
    uint64_t nextDeadlineMS() const {
        if (phase_ == Phase::Waiting) return expires_ < deadline_ ? expires_ : deadline_;
        if (phase_ == Phase::Running) return expires_;
        if (phase_ == Phase::Stopping)
            return UINT64_MAX - stopAt_ < stopWait_ ? UINT64_MAX : stopAt_ + stopWait_;
        return 0;
    }
    Mode activeMode(uint64_t now) const {
        return !inCallback_ && phase_ == Phase::Running && owns() && !port_.usbPriority() &&
            now >= lastNow_ && now < expires_ ? key_.mode : Mode::None;
    }

    // The caller supplies its policy deadline and bounded stop wait. A true
    // return means queued, not charging. Keep servicing until Idle; a lost
    // stop acknowledgement must never be turned into automatic bus takeover.
    bool begin(Mode mode, uint64_t epoch, uint64_t now, uint64_t deadline,
               uint64_t stopWait) {
        if (reentered() || phase_ != Phase::Idle) return false;
        if (!owner_.context || !owner_.clockMS || !owner_.sample || !owner_.request || !owner_.stop)
            return reject(Reason::Unbound);
        if ((mode != Mode::SuperVOOC && mode != Mode::UFCS) || !epoch ||
            now < lastNow_ || deadline <= now || !stopWait)
            return reject(Reason::Invalid);
        if (port_.usbPriority()) return reject(Reason::USB);
        const uint64_t ticket = port_.acquire(mode, epoch);
        if (!ticket) return reject(Reason::Busy);
        key_ = {mode, epoch, ticket};
        detached_ = false;
        lastNow_ = now;
        // A still-valid admission snapshot may predate this workloop tick.
        // The owner rechecks its sequence atomically at request submission.
        observed_ = sequence_ = 0;
        deadline_ = deadline;
        stopWait_ = stopWait;
        Sample s = {};
        if (!refresh()) return release(Reason::LostEvidence);
        if (lastNow_ >= deadline_) return release(Reason::Timeout);
        Reason why = inspect(s);
        if (lastNow_ >= deadline_) return release(Reason::Timeout);
        if (why == Reason::None && (s.stage != Stage::Available ||
            !idlePaths(s) || s.negotiated != Mode::None || s.powerConfirmed))
            why = Reason::Conflict;
        if (why != Reason::None) return release(why);

        // A pre-request snapshot cannot certify negotiation or charging.
        observed_ = lastNow_;
        phase_ = Phase::Waiting;
        reason_ = Reason::None;
        enterCallback();
        const Dispatch result = owner_.request(owner_.context, key_, sequence_);
        const bool clean = leaveCallback();
        const bool timed = refresh();
        if (result == Dispatch::Refused) return release(Reason::Denied);
        if (!owns()) return lostLease();
        if (!timed || lastNow_ >= nextDeadlineMS()) {
            stop(timed ? Reason::Timeout : Reason::LostEvidence);
            return false;
        }
        if (!clean || result != Dispatch::Queued || port_.usbPriority()) {
            stop(port_.usbPriority() ? Reason::USB : Reason::Uncertain);
            return false;
        }
        return true;
    }

    // Call on every relevant provider event, priority change and deadline,
    // including while draining. No repeated request or stop on timeout.
    void service(uint64_t now) {
        if (reentered() || phase_ == Phase::Idle) return;
        if (!owns()) { lostLease(); return; }
        if (now < lastNow_) return clockFault();
        lastNow_ = now;
        if (!refresh()) return clockFault();
        Sample s = {};
        if (draining()) {
            const bool valid = read(s);
            if (phase_ == Phase::Stopping && lastNow_ >= nextDeadlineMS())
                phase_ = Phase::Quarantined;
            // Also allow recovery from a lost stop ACK, but only on a fresh
            // positive terminal fence from the same owner for the exact key.
            if (valid && s.exclusive && s.observed >= stopAt_ && s.stage == Stage::Ended &&
                s.fenced && idlePaths(s) && !s.powerConfirmed && s.negotiated == Mode::None)
                release(reason_);
            return;
        }
        if (port_.usbPriority()) return stop(Reason::USB);
        const uint64_t until = nextDeadlineMS();
        if (lastNow_ >= until) return stop(Reason::Timeout);
        const Reason why = inspect(s);
        // A newer sample returned after a gap cannot extend an expired lease.
        if (lastNow_ >= until) return stop(Reason::Timeout);
        if (why != Reason::None) return stop(why);

        const Path path = key_.mode == Mode::SuperVOOC ? Path::VOOC : Path::UFCS;
        const bool routed = s.cpa == path && s.phy == path &&
            s.irq == path && s.dpdm == path;
        if (s.stage == Stage::Pending && phase_ == Phase::Waiting) {
            // CPA may have selected the protocol while the lines are idle.
            const bool queued = (s.cpa == Path::Idle || s.cpa == path) &&
                s.phy == Path::Idle && s.irq == Path::Idle && s.dpdm == Path::Idle;
            if ((!routed && !queued) || s.negotiated != Mode::None || s.powerConfirmed)
                stop(Reason::Conflict);
            return;
        }
        if (s.stage != Stage::Charging || !routed || s.negotiated != key_.mode)
            return stop(Reason::Conflict);
        if (!s.admitted || !s.pumpOK || !s.powerConfirmed) return stop(Reason::Denied);
        phase_ = Phase::Running;
    }

    // Dispatch detach, sleep/cancel and fault notifications with the original
    // key; delayed notifications cannot cancel a newer attempt.
    void cancel(const Key &key, uint64_t now, Reason why = Reason::Cancelled) {
        if (reentered() || phase_ == Phase::Idle || !matches(key)) return;
        if (why != Reason::Detached && why != Reason::Fault) why = Reason::Cancelled;
        // A lost sink role alone is not proof of physical removal. Only an
        // explicit keyed notification can retire an epoch for other clients.
        if (draining() && (why != Reason::Detached || detached_)) return;
        if (now >= lastNow_) lastNow_ = now;
        detached_ = why == Reason::Detached;
        if (draining()) {
            // Reject terminal data captured before this detach, but never
            // retransmit the stop or extend its original drain deadline.
            const bool timed = refresh();
            observed_ = lastNow_;
            if (!timed || (phase_ == Phase::Stopping && lastNow_ >= nextDeadlineMS()))
                phase_ = Phase::Quarantined;
            return;
        }
        stop(why);
    }

private:
    // A broken synchronous provider must not recursively submit, stop or
    // release. The outer callback treats nested mutation as unreliable.
    bool reentered() {
        if (inCallback_) interrupted_ = true;
        return inCallback_;
    }
    void enterCallback() { inCallback_ = true; interrupted_ = false; }
    bool leaveCallback() { inCallback_ = false; return !interrupted_; }
    bool matches(const Key &k) const {
        return k.epoch == key_.epoch && k.ticket == key_.ticket && k.mode == key_.mode;
    }
    bool owns() const { return port_.owns(key_.mode, key_.epoch, key_.ticket); }
    bool draining() const { return phase_ == Phase::Stopping || phase_ == Phase::Quarantined; }
    static bool idlePaths(const Sample &s) {
        return s.cpa == Path::Idle && s.phy == Path::Idle &&
            s.irq == Path::Idle && s.dpdm == Path::Idle;
    }
    bool refresh() {
        enterCallback();
        const uint64_t at = owner_.clockMS(owner_.context);
        const bool clean = leaveCallback();
        if (at < lastNow_) return false;
        lastNow_ = at;
        return clean;
    }
    void clockFault() {
        if (draining()) phase_ = Phase::Quarantined;
        else stop(Reason::LostEvidence);
    }
    bool read(Sample &s) {
        enterCallback();
        const bool valid = owner_.sample(owner_.context, key_, s);
        const bool clean = leaveCallback();
        if (!refresh() || !clean || !valid || !matches(s.key) ||
            s.sequence <= sequence_ || s.observed < observed_ ||
            s.observed > lastNow_ || lastNow_ >= s.expires) return false;
        if (!s.usbIdle) port_.setUsbPriority(true);
        sequence_ = s.sequence;
        observed_ = s.observed;
        expires_ = s.expires;
        return true;
    }
    Reason inspect(Sample &s) {
        if (!read(s)) return Reason::LostEvidence;
        if (port_.usbPriority()) return Reason::USB;
        if (!s.attachedSink) return Reason::Detached;
        if (s.fault || !s.protectionOK) return Reason::Fault;
        if (!owns() || !s.exclusive || s.fenced) return Reason::Conflict;
        return s.stage == Stage::Denied ? Reason::Denied : Reason::None;
    }
    bool reject(Reason why) { reason_ = why; return false; }
    bool lostLease() {
        phase_ = Phase::Quarantined;
        return reject(Reason::LostLease);
    }
    bool release(Reason why) {
        const bool released = detached_ ?
            port_.releaseAfterDetach(key_.mode, key_.epoch, key_.ticket) :
            port_.release(key_.mode, key_.epoch, key_.ticket);
        if (!released) return lostLease();
        key_ = {};
        phase_ = Phase::Idle;
        return reject(why);
    }
    void stop(Reason why) {
        if (!owns()) { lostLease(); return; }
        reason_ = why;
        const bool timed = refresh();
        stopAt_ = lastNow_;
        phase_ = Phase::Stopping;
        enterCallback();
        const Dispatch result = owner_.stop(owner_.context, key_);
        const bool clean = leaveCallback();
        if (!refresh() || !timed || !clean || result != Dispatch::Queued ||
            lastNow_ >= nextDeadlineMS()) phase_ = Phase::Quarantined;
    }

    PLJ110ChargePortLease &port_;
    const Owner owner_;
    Key key_ = {};
    bool inCallback_ = false, interrupted_ = false, detached_ = false;
    Phase phase_ = Phase::Idle;
    Reason reason_ = Reason::None;
    uint64_t lastNow_ = 0, observed_ = 0, sequence_ = 0, expires_ = 0;
    uint64_t deadline_ = 0, stopWait_ = 0, stopAt_ = 0;
};

#endif
