#ifndef X9_SC8547D_OWNER_H
#define X9_SC8547D_OWNER_H

#include "X9VendorChargeSession.h"
#include "X9MT6993I2C1.h"

// PLJ110 main SC8547D adapter. No default binding. A single qualified owner
// serializes this, USB and TCPM. Never a second consumer of IRQ flags/FIFOs.
// The provider retains all physical switching, authentication and protection.
class X9SC8547DOwner {
public:
    using Session = X9VendorChargeSession;
    using Mode = Session::Mode;
    using Key = Session::Key;
    using Phase = Session::Phase;
    using Reason = Session::Reason;
    using Dispatch = Session::Dispatch;
    // OPPO MT6993 charger/v2/include/oplus_chg_cpa.h and config/ic/misc.json
    enum CPA : int { Invalid = -1, BC12 = 0, VOOC = 3, UFCS = 4 };
    enum Route : int { AP = 0, ToVOOC = 1, ToUFCS = 2 };
    enum Handshake : int { Idle = 0, Waiting = 1, Success = 2, Failed = 3 };

    struct Snapshot {
        Key key;
        uint64_t sequence, observed, expires;
        // Identity includes the live virtual PHY binding, not just DT support.
        bool plj110, selectedMain, exclusive, attachedSink, usbIdle;
        bool cpaPermitted, bc12Finished, protectionOK, thermalOK, fault;
        int cpaAllow, dpdm, handshake;
        uint32_t cpaPending, voocSID;
        bool routeVerified, ufcsPhyActive; // real status, not cached switch commands
        bool voocphyEnabled, ufcsEnabled; // IRQ routing flags of this controller
        bool voocOnline, voocStarted, voocCharging, voocNormalPath;
        bool ufcsOnline, ufcsCharging, ufcsTestMode;
        bool ufcsHandshakeSuccess; // ufcs_handshake_success(), after protocol PING
        bool adapterOK, cableOK, authOK, pumpsOK, powerConfirmed;
        bool stopConfirmed, workDrained; // keyed cancellation AND hardware quiescence
    };
    struct IRQ {
        Key key;
        uint64_t sequence, observed, expires; // per-key capture stream, starts at 1
        unsigned gpio;
        bool voocphyEnabled, ufcsEnabled;
    };
    // Live parent resources. GPIO38 is EINT-E local 29, not GIC IRQ 38.
    // The caller owns the shared SPI and every mask, ACK and rearm operation.
    struct EINTRoute {
        unsigned spi, spiType, instance, base, local, gpio, gpioType;
        bool oneShot;
        bool matches() const {
            return spi == 414 && spiType == 4 && instance == 0 && base == 0x12080000 &&
                local == 29 && gpio == 38 && gpioType == 2 && oneShot;
        }
    };
    struct Edge {
        uint32_t stat, maskedAfter, sensitivity, polarity, software;
        bool voocphyEnabled, ufcsEnabled;
        uint64_t observed, expires;
    };
    class Notice {
        friend class X9SC8547DOwner;
        const X9SC8547DOwner *source = nullptr;
        IRQ irq = {};
        bool coherent = false;
    };
    struct Provider {
        void *context;
        // Lock or version the complete snapshot. finish must recheck the same
        // owner, key and generation and unlock even after an I2C failure.
        bool (*capture)(void *, const Key &, Snapshot &);
        int (*readByte)(void *, const Key &, uint64_t sequence, uint8_t bus,
                        uint8_t address, uint8_t reg, uint8_t &out); // byte count
        bool (*finish)(void *, const Key &, uint64_t sequence);
        // Revalidate ownership, admission, expiry and USB under the board
        // lock. Invoke the normal CPA request; return its unmodified status.
        int (*requestCPA)(void *, const Key &, uint64_t sequence, CPA);
        // Cancel pending identification as well as active work; restore AP.
        bool (*stopAndRestore)(void *, const Key &, CPA);
        // Consume this capture exactly once via the native protocol handler.
        // Check the latched route again before touching flags or the FIFO.
        bool (*handleVooc)(void *, const IRQ &);
        bool (*handleUfcs)(void *, const IRQ &);
        // Monotonic milliseconds, safe inside capture/finish. No I/O.
        uint64_t (*clockMS)(void *);
    };

    X9SC8547DOwner(X9ChargePortLease &port, const Provider &p)
        : port_(port), provider_(p), session_(port, callbacks()) {}

    // Select exactly one physical transport. Never fall back to a different
    // bus after the MT6993 controller reports a fault.
    X9SC8547DOwner(X9ChargePortLease &port, const Provider &p, X9MT6993I2C1 &bus)
        : port_(port), provider_(p), bus_(&bus), session_(port, callbacks()) {}

    X9SC8547DOwner(X9ChargePortLease &port, const Provider &p, X9MT6993I2C1 &bus,
                    const EINTRoute &route)
        : port_(port), provider_(p), bus_(&bus), routedParent_(true),
          routeOK_(route.matches()), session_(port, callbacks()) {}

    // Keep the parent line masked until begin returns. Stop must synchronize
    // all hard captures and invalidate queued work before attesting workDrained.
    bool begin(Mode mode, uint64_t epoch, uint64_t now, uint64_t deadline, uint64_t wait) {
        if (session_.phase() == Phase::Idle) {
            lastIRQ_ = 0;
            lastIRQTime_ = now;
            admissionDeadline_ = deadline;
        }
        now_ = now;
        if (!session_.begin(mode, epoch, now, deadline, wait)) return false;
        if (routedParent_) {
            __atomic_store_n(&captured_, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&queued_, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&armedEpoch_, epoch, __ATOMIC_RELAXED);
            __atomic_store_n(&armedMode_, static_cast<unsigned>(mode), __ATOMIC_RELAXED);
            __atomic_store_n(&armed_, key().ticket, __ATOMIC_RELEASE);
        }
        return true;
    }
    Phase phase() const { return session_.phase(); }
    uint64_t nextDeadlineMS() const { return session_.nextDeadlineMS(); }
    Reason reason() const { return session_.reason(); }
    bool sawDetach() const { return session_.sawDetach(); }
    Key key() const { return session_.key(); }
    Mode activeMode(uint64_t now) const { return session_.activeMode(now); }
    void cancel(const Key &k, uint64_t now, Reason why = Reason::Cancelled) {
        session_.cancel(k, now, why);
    }
    void service(uint64_t now) {
        // A timer cannot silently step past a dropped work item.
        if (routedParent_ && __atomic_load_n(&queued_, __ATOMIC_ACQUIRE) &&
            (phase() == Phase::Waiting || phase() == Phase::Running)) {
            cancel(key(), now, Reason::Fault);
            return;
        }
        now_ = now;
        session_.service(now);
    }

    // Hard half: only immutable context and lock-free atomics. A true return
    // queues one opaque value for the serialized worker, not a hardware ACK.
    // STAT is pre-ack, MASK is the parent's one-shot post-mask snapshot.
    bool capture(const void *sender, Key k, const Edge &e, Notice &out) {
        static_assert(__atomic_always_lock_free(8, nullptr), "native IRQ atomics required");
        constexpr uint32_t bit = 1u << 29;
        out = {};
        if (!routedParent_ || !sender || sender != provider_.context || !(e.stat & bit) ||
            !k.ticket || __atomic_load_n(&armed_, __ATOMIC_ACQUIRE) != k.ticket ||
            __atomic_load_n(&armedEpoch_, __ATOMIC_RELAXED) != k.epoch ||
            __atomic_load_n(&armedMode_, __ATOMIC_RELAXED) != static_cast<unsigned>(k.mode))
            return false;
        uint64_t empty = 0;
        if (!__atomic_compare_exchange_n(&queued_, &empty, k.ticket, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
        if (__atomic_load_n(&armed_, __ATOMIC_ACQUIRE) != k.ticket) {
            __atomic_compare_exchange_n(&queued_, &k.ticket, 0, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
            return false;
        }
        out.irq = {k, __atomic_add_fetch(&captured_, 1, __ATOMIC_RELAXED),
                   e.observed, e.expires, 38, e.voocphyEnabled, e.ufcsEnabled};
        out.coherent = (e.maskedAfter & bit) &&
            !((e.sensitivity | e.polarity | e.software) & bit);
        out.source = this;
        return true;
    }

    // Only a successful, still-owned service permits the native parent to
    // consider rearming this leaf. Never consume a different session's slot.
    bool service(const Notice &n, uint64_t now) {
        const Key k = n.irq.key;
        if (n.source != this || !matches(key(), k) || !k.ticket ||
            __atomic_load_n(&armed_, __ATOMIC_ACQUIRE) != k.ticket ||
            __atomic_load_n(&queued_, __ATOMIC_ACQUIRE) != k.ticket ||
            __atomic_load_n(&captured_, __ATOMIC_RELAXED) != n.irq.sequence) return false;
        if (!n.coherent) cancel(k, now, Reason::Fault);
        const bool ok = n.coherent && dispatch(provider_.context, now, n.irq) &&
            (phase() == Phase::Waiting || phase() == Phase::Running) &&
            port_.owns(k.mode, k.epoch, k.ticket) && !port_.usbPriority();
        __atomic_store_n(&queued_, 0, __ATOMIC_RELEASE);
        return ok;
    }

    // A stale ticket must not dispatch into, or tear down, its successor.
    // Let the session check USB, ownership and deadlines before any dispatch.
    bool interrupt(const void *sender, uint64_t now, const IRQ &irq) {
        return !routedParent_ && dispatch(sender, now, irq);
    }

private:
    bool dispatch(const void *sender, uint64_t now, const IRQ &irq) {
        if (!sender || sender != provider_.context || !matches(key(), irq.key) ||
            (phase() != Phase::Waiting && phase() != Phase::Running)) return false;
        if (pending_ || !irq.sequence || irq.sequence != lastIRQ_ + 1 ||
            irq.observed < lastIRQTime_ || irq.observed > now || now >= irq.expires ||
            irq.gpio != 38 || !routed(irq.key.mode, irq.voocphyEnabled, irq.ufcsEnabled)) {
            cancel(irq.key, now, Reason::Fault);
            return false;
        }
        const IRQ event = irq;
        pending_ = &event;
        handled_ = false;
        now_ = now;
        session_.service(now);
        pending_ = nullptr;
        return handled_;
    }

private:
    using Path = Session::Path;
    using Stage = Session::Stage;
    using Sample = Session::Sample;
    Session::Owner callbacks() {
        if (routedParent_ && !routeOK_) return {};
        if (bus_ ? (provider_.readByte || !bus_->ready()) : !provider_.readByte) return {};
        if (!provider_.context || !provider_.clockMS || !provider_.capture ||
            !provider_.finish || !provider_.requestCPA || !provider_.stopAndRestore ||
            !provider_.handleVooc || !provider_.handleUfcs) return {};
        return {this, sample, request, stop, [](void *ctx) {
            const Provider &p = static_cast<X9SC8547DOwner *>(ctx)->provider_;
            return p.clockMS(p.context);
        }};
    }
    static bool matches(const Key &a, const Key &b) {
        return a.mode == b.mode && a.epoch == b.epoch && a.ticket == b.ticket;
    }
    static bool routed(Mode mode, bool v, bool u) {
        return mode == Mode::SuperVOOC ? v && !u : mode == Mode::UFCS && u && !v;
    }
    static CPA protocol(const Key &k) { return k.mode == Mode::SuperVOOC ? VOOC : UFCS; }
    static Dispatch request(void *ctx, const Key &k, uint64_t permit) {
        auto &a = *static_cast<X9SC8547DOwner *>(ctx);
        if (!a.port_.owns(k.mode, k.epoch, k.ticket) || a.port_.usbPriority())
            return Dispatch::Refused;
        const Provider &p = a.provider_;
        // protocol_identify_request can set pending bits BEFORE returning
        // -EBUSY. No native error is assumed to be a side-effect-free refusal.
        return p.requestCPA(p.context, k, permit, protocol(k)) == 0 ?
            Dispatch::Queued : Dispatch::Uncertain;
    }
    static Dispatch stop(void *ctx, const Key &k) {
        auto &a = *static_cast<X9SC8547DOwner *>(ctx);
        __atomic_store_n(&a.armed_, 0, __ATOMIC_RELEASE);
        const Provider &p = a.provider_;
        return p.stopAndRestore(p.context, k, protocol(k)) ?
            Dispatch::Queued : Dispatch::Uncertain;
    }
    static bool sample(void *ctx, const Key &k, Sample &s) {
        return static_cast<X9SC8547DOwner *>(ctx)->collect(k, s);
    }
    bool collect(const Key &k, Sample &s) {
        const Provider &p = provider_;
        const bool draining = phase() == Phase::Stopping || phase() == Phase::Quarantined;
        // Drain is allowed beyond the stop timeout: a fresh positive fence
        // can release an isolated owner. Never start new work on stale proof.
        uint64_t until = draining ? UINT64_MAX :
            phase() == Phase::Idle ? admissionDeadline_ : nextDeadlineMS();
        if (pending_ && pending_->expires < until) until = pending_->expires;
        uint64_t began = p.clockMS(p.context);
        if (began < now_ || began >= until) return false;
        if (pending_) {
            if (draining || port_.usbPriority() || !matches(k, pending_->key)) return false;
            lastIRQ_ = pending_->sequence;
            lastIRQTime_ = pending_->observed;
            auto handler = k.mode == Mode::SuperVOOC ? p.handleVooc : p.handleUfcs;
            handled_ = handler(p.context, *pending_);
            if (!handled_ || port_.usbPriority()) return false;
            const uint64_t after = p.clockMS(p.context);
            if (after < began || after >= until) return false;
            began = after;
        }

        Snapshot f = {};
        if (!p.capture(p.context, k, f)) return false;
        const uint64_t now = p.clockMS(p.context);
        uint8_t id = 0, ctrl = 0, pump = 0;
        const bool trusted = now >= began && now < until &&
            f.plj110 && f.selectedMain && f.exclusive && f.sequence &&
            matches(f.key, k) && f.observed <= now && now < f.expires &&
            port_.owns(k.mode, k.epoch, k.ticket) &&
            (phase() == Phase::Idle || f.observed >= lastIRQTime_);
        // Main only. The slave uses the same address on I2C3. Never read the
        // IRQ flag bank, RX buffer or watchdog; never write the controller.
        const bool permitted = draining || (f.usbIdle && !port_.usbPriority() &&
            f.attachedSink && f.protectionOK && f.thermalOK && !f.fault && f.cpaPermitted);
        const bool measured = trusted && permitted &&
            (bus_ ? bus_->status(port_, k, f.sequence, draining, ctrl, pump) :
            p.readByte(p.context, k, f.sequence, 1, 0x6a, 0x36, id) == 1 && id == 0x49 &&
            p.readByte(p.context, k, f.sequence, 1, 0x6a, 0x2b, ctrl) == 1 &&
            p.readByte(p.context, k, f.sequence, 1, 0x6a, 0x07, pump) == 1);
        if (!p.finish(p.context, k, f.sequence) || !trusted) return false;
        const uint64_t end = p.clockMS(p.context);
        if (end < now || end >= until || end >= f.expires) return false;
        s.key = f.key;
        s.sequence = f.sequence;
        s.observed = f.observed;
        s.expires = f.expires;
        s.attachedSink = f.attachedSink;
        s.usbIdle = f.usbIdle;
        s.exclusive = f.exclusive;
        s.protectionOK = f.protectionOK && f.thermalOK;
        s.fault = f.fault;
        if (!permitted) { s.stage = Stage::Denied; return true; }
        if (!measured || !f.routeVerified || !port_.owns(k.mode, k.epoch, k.ticket))
            return false;
        const bool v = (ctrl & 0x80) != 0, u = f.ufcsPhyActive;
        const bool pumpEnabled = (pump & 0x80) != 0;
        if (v != f.voocphyEnabled || u != f.ufcsEnabled || (v && u)) return false;
        s.cpa = f.cpaAllow == VOOC ? Path::VOOC : f.cpaAllow == UFCS ? Path::UFCS :
            (f.cpaAllow == Invalid || (f.cpaAllow == BC12 && f.bc12Finished)) ?
            Path::Idle : Path::Unknown;
        s.phy = v ? Path::VOOC : u ? Path::UFCS : Path::Idle;
        s.irq = f.voocphyEnabled ? Path::VOOC : f.ufcsEnabled ? Path::UFCS : Path::Idle;
        s.dpdm = f.dpdm == AP ? Path::Idle : f.dpdm == ToVOOC ? Path::VOOC :
            f.dpdm == ToUFCS ? Path::UFCS : Path::Unknown;
        s.powerConfirmed = f.powerConfirmed;
        s.admitted = f.adapterOK && f.cableOK && f.authOK;
        s.pumpOK = pumpEnabled && f.pumpsOK;
        const bool quiet = !pumpEnabled && !f.voocStarted && !f.voocCharging &&
            !f.ufcsCharging && !f.ufcsHandshakeSuccess &&
            !(f.cpaPending & ((1u << VOOC) | (1u << UFCS)));
        if (draining) {
            s.stage = Stage::Ended;
            s.fenced = quiet && f.stopConfirmed && f.workDrained;
        } else if (!f.cpaPermitted || f.stopConfirmed || f.ufcsTestMode) {
            s.stage = Stage::Denied;
        } else if (phase() == Phase::Idle) {
            s.stage = quiet ? Stage::Available : Stage::Denied;
        } else if ((k.mode == Mode::UFCS && f.handshake == Failed) ||
                   (k.mode == Mode::SuperVOOC && f.ufcsHandshakeSuccess)) {
            s.stage = Stage::Denied;
        } else if (f.voocCharging || f.ufcsCharging) {
            s.stage = Stage::Charging;
            if (f.voocCharging && f.voocOnline && f.voocStarted && !f.voocNormalPath &&
                !f.ufcsCharging && (f.voocSID & 0xf) == 3)
                s.negotiated = Mode::SuperVOOC;
            if (f.ufcsCharging && f.ufcsOnline && !f.voocStarted && !f.voocCharging &&
                // ufcs_check_handshake consumes the HAL success indication,
                // restores IDLE and queues ACK. Only the policy engine can
                // then complete PING and publish handshake_success.
                f.handshake == Idle && f.ufcsHandshakeSuccess)
                s.negotiated = Mode::UFCS;
        } else {
            s.stage = Stage::Pending;
        }
        return true;
    }

    X9ChargePortLease &port_;
    const Provider provider_;
    X9MT6993I2C1 *const bus_ = nullptr;
    const bool routedParent_ = false, routeOK_ = false;
    uint64_t armed_ = 0, armedEpoch_ = 0, queued_ = 0, captured_ = 0;
    unsigned armedMode_ = 0;
    Session session_;
    const IRQ *pending_ = nullptr;
    uint64_t lastIRQ_ = 0, lastIRQTime_ = 0, now_ = 0, admissionDeadline_ = 0;
    bool handled_ = false;
};

#endif
