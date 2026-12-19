#ifndef PLJ110_MT6379_PD_SINK_H
#define PLJ110_MT6379_PD_SINK_H

#include "PLJ110PPSPolicy.h"

// MT6379 TCPCI v1, SOP SPR sink subset. See tcpc_mt6379.c:rg_xlate,
// mt6379_get_message/mt6379_transmit, inc/{pd_core,tcpci_event,std_tcpci_v10}.h.
// One serialized parent workloop. No PMIC mapping, IRQ installation, role,
// reset, power path, protection or authentication programming here.
class PLJ110MT6379PDSink {
public:
    using Policy = PLJ110PPSPolicy;
    using PD = Policy::PD;
    using Result = Policy::Result;
    enum class Error { None, Ownership, Identity, Bus, Time, Stale, Fault, Detached,
        Reset, Overflow, Mask, InvalidFrame, Unsupported, Conflict, Failed,
        Discarded, Reentered };
    struct Key { uint64_t epoch, ticket; };
    struct Link {
        // From the live, qualified owner, not guesses from the partner.
        unsigned sid, revision, nextTX, nextRX;
        bool plj110, pmifP, exclusiveIRQ, protectedSink, dataRoleDFP;
        bool usbCommunication, noSuspend;
        unsigned txMS, responseMS, transitionMS, contractMS;
    };
    struct IRQ {
        Key key;
        uint64_t serial, observed, expires;
        // Stamped at IRQ capture against the one in-flight descriptor.
        // Zero on RX-only IRQs; this is not a three-bit PD MessageID.
        unsigned completedTransaction;
    };
    struct Parent {
        void *context;
        uint64_t (*clockMS)(void *);
        // Claim only after parent has fenced earlier work, initialized RX,
        // GoodCRC, alert delivery and link roles. False = NO side effects.
        bool (*claim)(void *, Key, Link &);
        bool (*owns)(void *, Key);
        bool (*admit)(void *, Key, Policy::Grant &);
        // Exact byte count or error. Parent holds the serialized regmap over
        // IRQ service, implements MT6379 spacing, validates key on every op.
        int (*read)(void *, Key, unsigned, uint8_t *, unsigned);
        // Non-null request for TX staging/trigger. Before trigger atomically
        // verify this exact target, cable, charger, protections and SinkTxOK;
        // never issue the command if admission or ownership has changed.
        int (*write)(void *, Key, unsigned, const uint8_t *, unsigned, const Policy::Request *);
        bool (*readback)(void *, Key, PD::Readback &);
        bool (*quiesce)(void *, Key, Policy::End, Policy::Fence &);
    };

    PLJ110MT6379PDSink(PLJ110ChargePortLease &port, const Parent &parent)
        : port_(port), hw_(parent), policy_(port, callbacks()) {}
    Error error() const { return error_; }
    uint64_t nextWakeMS() const { return policy_.nextWakeMS(); }

    Result attach(uint64_t epoch, uint64_t observed, uint64_t expires) {
        return run([&]() {
            if (!complete() || !epoch || live_ || draining_) return stop(Error::Ownership);
            error_ = Error::None;
            key_ = {epoch, 0};
            messages_ = irqSerial_ = 0;
            lastIRQ_ = lastIO_ = observed;
            awaitingTX_ = haveRX_ = verified_ = false;
            current_ = {};
            ioUntil_ = expires;
            return deliver(PD::AttachSink, observed, expires);
        });
    }
    Result service(const IRQ &irq) { return run([&]() { return handle(irq); }); }
    Result tick() {
        return run([&]() {
            if (!complete()) return Result::Off;
            ioUntil_ = UINT64_MAX;
            if (live_ && !draining_ && !gate()) return stop(Error::Ownership);
            return policy_.tick(clock());
        });
    }
    Result retune(Key key) {
        return run([&]() {
            if (!matches(key)) return draining_ ? Result::Draining : live_ ? Result::Pending : Result::Off;
            if (draining_ || !live_) return policy_.stop();
            ioUntil_ = UINT64_MAX;
            if (!gate()) return stop(Error::Ownership);
            return policy_.retune(this, key.epoch, key.ticket, clock());
        });
    }
    Result detach(Key key) {
        return run([&]() {
            if (!matches(key)) return draining_ ? Result::Draining : live_ ? Result::Pending : Result::Off;
            if (draining_) return deliver(PD::Detached, clock(), UINT64_MAX);
            return stop(Error::Detached);
        });
    }
    // Drain to Off before removing either this object or its parent.
    Result cancel() { return run([&]() { return policy_.stop(); }); }

private:
    friend class PLJ110MT6379PMIF;
    // A sleeping SWINF lock acquisition may outlive the pre-callback check.
    bool transferCurrent(Key key) { return inCall_ && matches(key) && gate(); }

    enum : unsigned {
        Alert = 0x410, RXCount = 0x430, Transmit = 0x450, TXCount = 0x451,
        RX = 1u << 2, HardReset = 1u << 3, Failed = 1u << 4,
        Discarded = 1u << 5, Success = 1u << 6, Fault = 1u << 9,
        Overflow = 1u << 10, Disconnect = 1u << 11,
        TX = Failed | Discarded | Success, Owned = TX | RX,
        Unsafe = HardReset | Fault | Overflow | Disconnect
    };
    struct Frame {
        uint8_t bytes[32];
        PD::Event type;
        PD::Capability caps[7];
        unsigned count, id;
        bool duplicate;
    };
    template<class F> Result run(F fn) {
        if (inCall_) { interrupted_ = true; return Result::Reentered; }
        inCall_ = true;
        interrupted_ = false;
        Result r = fn();
        if (interrupted_ && r != Result::Draining && r != Result::Off)
            r = stop(Error::Reentered);
        draining_ = r == Result::Draining;
        if (draining_ || r == Result::Off) live_ = verified_ = awaitingTX_ = false;
        inCall_ = false;
        return r;
    }
    bool complete() const {
        return hw_.context && hw_.clockMS && hw_.claim && hw_.owns && hw_.admit &&
            hw_.read && hw_.write && hw_.readback && hw_.quiesce;
    }
    uint64_t clock() const { return hw_.clockMS(hw_.context); }
    bool matches(Key k) const { return k.epoch == key_.epoch && k.ticket == key_.ticket; }
    bool gate() {
        if (!live_ || interrupted_ || !port_.owns(PLJ110ChargePortMode::PD, key_.epoch, key_.ticket) ||
            port_.usbPriority() || !hw_.owns(hw_.context, key_)) return false;
        uint64_t at = clock();
        if (at < lastIO_ || at >= ioUntil_ || interrupted_ || port_.usbPriority()) return false;
        lastIO_ = at;
        return true;
    }
    static unsigned word(const uint8_t *p) { return p[0] | ((unsigned)p[1] << 8); }
    static uint64_t until(uint64_t at, unsigned interval) {
        return UINT64_MAX - at < interval ? 0 : at + interval;
    }
    bool fail(Error reason) { error_ = reason; return false; }
    Result stop(Error reason) {
        error_ = reason;
        if (!live_ || draining_) return policy_.stop();
        PD::Event e = reason == Error::Detached ? PD::Detached :
            reason == Error::Reset ? PD::Reset :
            reason == Error::Time ? PD::TimedOut : PD::Fault;
        return deliver(e, clock(), UINT64_MAX);
    }
    // Parent MT6379 SPMI regmap max_raw_read/max_raw_write = 2.
    bool read(unsigned reg, uint8_t *out, unsigned n) {
        while (n) {
            unsigned count = n > 2 ? 2 : n;
            if (!gate()) return fail(Error::Ownership);
            if (hw_.read(hw_.context, key_, reg, out, count) != (int)count)
                return fail(Error::Bus);
            reg += count; out += count; n -= count;
        }
        return gate() || fail(Error::Ownership);
    }
    bool write(unsigned reg, const uint8_t *in, unsigned n, const Policy::Request *r) {
        // Exactly one W1C mask, a one-object Request, or the final trigger.
        if (!verified_ || !((reg == Alert && !r && n == 2 && word(in) &&
                              !(word(in) & ~Owned)) ||
                             (reg == TXCount && r && n == 7 && in[0] == 6) ||
                             (reg == Transmit && r && n == 1 && in[0] == retry())))
            return fail(Error::Ownership);
        while (n) {
            unsigned count = n > 2 ? 2 : n;
            if (!gate()) return fail(Error::Ownership);
            if (hw_.write(hw_.context, key_, reg, in, count, r) != (int)count)
                return fail(Error::Bus);
            reg += count; in += count; n -= count;
        }
        return gate() || fail(Error::Ownership);
    }
    bool alerts(unsigned &raw) {
        uint8_t a[4];
        if (!read(Alert, a, sizeof(a))) return false;
        raw = word(a);
        if ((word(a + 2) & Owned) != Owned) return fail(Error::Mask);
        if (raw & Unsafe) return fail((raw & Disconnect) ? Error::Detached :
            (raw & Fault) ? Error::Fault : (raw & HardReset) ? Error::Reset : Error::Overflow);
        return true;
    }
    bool idleTX() {
        unsigned raw;
        if (!alerts(raw)) return false;
        return !(raw & Owned) || fail(Error::Conflict);
    }
    bool identify() {
        if (!link_.plj110 || !link_.pmifP || link_.sid != 14 || !link_.exclusiveIRQ ||
            !link_.protectedSink || (link_.revision != 1 && link_.revision != 2) ||
            link_.nextTX > 7 || link_.nextRX > 7 || !link_.txMS ||
            !link_.responseMS || !link_.transitionMS || !link_.contractMS)
            return fail(Error::Ownership);
        uint8_t dev, id[4];
        if (!read(0, &dev, 1)) return false;
        if (dev != 0x75) return fail(Error::Identity);
        if (!read(0x400, id, 4)) return false;
        if (word(id) != 0x29cf || word(id + 2) != 0x6379) return fail(Error::Identity);
        unsigned raw;
        if (!alerts(raw)) return false;
        return !(raw & TX) || fail(Error::Conflict);
    }
    uint8_t retry() const { return link_.revision == 2 ? 0x20 : 0x30; }
    Policy::Submit transmit(const Policy::Request &r, uint64_t &deadline) {
        using S = Policy::Submit;
        if (!verified_ || awaitingTX_ || !matches({r.epoch, r.ticket}) ||
            !r.position || r.position > 7 || !r.transaction || !idleTX()) return S::Unknown;
        // Normal SPR fields only. Control flags reflect actual local capability.
        unsigned header = 2u | (link_.dataRoleDFP ? 32u : 0u) |
            (link_.revision << 6) | (link_.nextTX << 9) | (1u << 12);
        uint32_t rdo = (r.position << 28) | (link_.usbCommunication ? 1u << 25 : 0) |
            (link_.noSuspend ? 1u << 24 : 0);
        if (r.action == Policy::Action::Fixed) {
            if (r.position != 1 || r.mv != 5000 || r.ma % 10) return S::Unknown;
            rdo |= ((r.ma / 10) << 10) | (r.ma / 10);
        } else {
            if (link_.revision != 2 || r.mv % 20 || r.ma % 50) return S::Unknown;
            rdo |= ((r.mv / 20) << 9) | (r.ma / 50);
        }
        uint8_t packet[7] = {6, (uint8_t)header, (uint8_t)(header >> 8)};
        for (unsigned i = 0; i < 4; ++i) packet[i + 3] = (uint8_t)(rdo >> (8 * i));
        if (!write(TXCount, packet, sizeof(packet), &r) || !idleTX()) return S::Unknown;
        issued_ = clock();
        deadline = until(issued_, link_.txMS);
        uint8_t command = retry(); // TCPC_TX_SOP == 0
        if (!deadline || !write(Transmit, &command, 1, &r)) return S::Unknown;
        current_ = r;
        txDeadline_ = deadline;
        awaitingTX_ = true;
        return S::Queued;
    }
    bool decode(Frame &f) {
        const uint8_t *b = f.bytes;
        unsigned h = word(b + 2), type = h & 31;
        f.count = (h >> 12) & 7;
        f.id = (h >> 9) & 7;
        if (b[0] != 3 + 4 * f.count || b[1] != 0 || h & 0x8000 ||
            !(h & 0x100) || !!(h & 32) == link_.dataRoleDFP ||
            ((h >> 6) & 3) != link_.revision) return fail(Error::InvalidFrame);
        if (f.id != link_.nextRX) {
            if (!haveRX_ || f.id != ((link_.nextRX + 7) & 7)) return fail(Error::Stale);
            for (unsigned i = 0; i <= b[0]; ++i)
                if (previousRX_[i] != b[i]) return fail(Error::Stale);
            f.duplicate = true;
            return true;
        }
        if (!f.count) {
            if (type == 13) return fail(Error::Reset);
            if (type == 3) f.type = PD::Accepted;
            else if (type == 4) f.type = PD::Rejected;
            else if (type == 6) f.type = PD::PowerReady;
            else return fail(Error::Unsupported);
            return true;
        }
        if (type != 1) return fail(Error::Unsupported);
        f.type = PD::SourceCaps;
        for (unsigned i = 0; i < f.count; ++i) {
            const uint8_t *p = b + 4 + 4 * i;
            uint32_t obj = word(p) | ((uint32_t)word(p + 2) << 16);
            if (!(obj >> 30)) {
                unsigned v = ((obj >> 10) & 0x3ff) * 50;
                f.caps[i] = {PD::Fixed, v, v, (obj & 0x3ff) * 10};
            } else if ((obj >> 28) == 12) {
                // Reject nonstandard extended PPS encodings and reserved bits.
                if (link_.revision != 2 || (obj & 0x06010080u)) return fail(Error::InvalidFrame);
                // A power-limited APDO additionally needs the supplier PDP.
                // Without that admission evidence, skip it rather than use
                // its current field as a blanket authorization.
                if (obj & (1u << 27)) continue;
                f.caps[i] = {PD::PPS, ((obj >> 8) & 255) * 100,
                    ((obj >> 17) & 255) * 100, (obj & 127) * 50};
            } // retain positions of unknown/unsupported PDOs
        }
        return true;
    }
    Result deliver(PD::Event type, uint64_t at, uint64_t expires, const Frame *f = nullptr) {
        if (expires < ioUntil_) ioUntil_ = expires;
        PD::Message m = {type, key_.epoch, ++messages_, at, expires, current_.transaction,
                         current_.position, current_.mv, current_.ma};
        return policy_.receive(this, clock(), m, f ? f->caps : nullptr, f ? f->count : 0);
    }
    Result handle(const IRQ &irq, const unsigned *snapshot = nullptr) {
        if (!live_ || draining_ || !verified_ || !matches(irq.key) ||
            !irq.serial || irq.serial != irqSerial_ + 1 || irq.observed < lastIRQ_ ||
            irq.observed > clock() || clock() >= irq.expires) return stop(Error::Stale);
        irqSerial_ = irq.serial; lastIRQ_ = irq.observed; ioUntil_ = irq.expires;
        if (awaitingTX_) {
            if (clock() >= txDeadline_) return stop(Error::Time);
            if (txDeadline_ < ioUntil_) ioUntil_ = txDeadline_;
        }
        unsigned raw;
        if (!alerts(raw)) return stop(error_);
        if (snapshot && *snapshot != raw) return stop(Error::Conflict);
        const unsigned tx = raw & TX;
        if ((tx && (!awaitingTX_ || irq.completedTransaction != current_.transaction ||
                    irq.observed < issued_ || (tx & (tx - 1)))) ||
            (!tx && irq.completedTransaction)) return stop(Error::Conflict);
        if (!(raw & Owned)) return policy_.tick(clock());
        Frame f = {};
        // Copy before W1C. Do not consume data that is outside our SOP subset.
        bool rx = (raw & RX) && (!tx || tx == Success);
        if (rx && (!read(RXCount, f.bytes, sizeof(f.bytes)) || !decode(f))) return stop(error_);
        unsigned check;
        if (!alerts(check)) return stop(error_);
        if ((check & Owned) != (raw & Owned) || (snapshot && check != raw))
            return stop(Error::Conflict);
        uint8_t consumed[] = {(uint8_t)(tx | (rx ? RX : 0)), 0};
        if (!write(Alert, consumed, 2, nullptr)) return stop(error_);
        if (tx == Discarded || tx == Failed)
            return stop(tx == Failed ? Error::Failed : Error::Discarded);
        Result result = Result::Pending;
        if (tx == Success) {
            awaitingTX_ = false;
            link_.nextTX = (link_.nextTX + 1) & 7;
            result = deliver(PD::RequestSent, issued_, until(issued_, link_.responseMS));
            if (result != Result::Pending) return result;
        }
        if (!rx || f.duplicate) return tx ? result : policy_.tick(clock());
        haveRX_ = true;
        for (unsigned i = 0; i <= f.bytes[0]; ++i) previousRX_[i] = f.bytes[i];
        link_.nextRX = (link_.nextRX + 1) & 7;
        unsigned wait = f.type == PD::Accepted ? link_.transitionMS :
            f.type == PD::PowerReady ? link_.contractMS : link_.responseMS;
        return deliver(f.type, irq.observed, until(irq.observed, wait), &f);
    }
    Policy::Owner callbacks() {
        return {this,
            [](void *p) { return self(p).clock(); },
            [](void *p, uint64_t e, uint64_t t) {
                auto &s = self(p);
                s.key_ = {e, t};
                s.link_ = {};
                if (!s.hw_.claim(s.hw_.context, s.key_, s.link_)) return false;
                s.live_ = true;
                s.verified_ = s.identify();
                // Even a failed probe after a successful claim must be fenced.
                return true;
            },
            [](void *p, uint64_t, uint64_t, Policy::Grant &g) {
                auto &s = self(p);
                if (!s.verified_ || !s.gate() || !s.hw_.admit(s.hw_.context, s.key_, g) ||
                    !s.gate()) return false;
                if (g.expires < s.ioUntil_) s.ioUntil_ = g.expires;
                return true;
            },
            [](void *p, const Policy::Request &r, uint64_t &deadline) {
                return self(p).transmit(r, deadline);
            },
            [](void *p, uint64_t, uint64_t, PD::Readback &r) {
                auto &s = self(p);
                return s.gate() && s.hw_.readback(s.hw_.context, s.key_, r) && s.gate();
            },
            [](void *p, uint64_t, uint64_t, Policy::End why, Policy::Fence &f) {
                auto &s = self(p);
                // A previous nested operation can still be drained. Reentry
                // during *this* fence, however, cannot establish quiescence.
                if (s.interrupted_) s.error_ = Error::Reentered;
                s.interrupted_ = false;
                return s.hw_.quiesce(s.hw_.context, s.key_, why, f) && !s.interrupted_;
            }};
    }
    static PLJ110MT6379PDSink &self(void *p) { return *static_cast<PLJ110MT6379PDSink *>(p); }

    PLJ110ChargePortLease &port_;
    const Parent hw_;
    Policy policy_;
    Link link_ = {};
    Key key_ = {};
    Policy::Request current_ = {};
    Error error_ = Error::None;
    uint64_t irqSerial_ = 0, messages_ = 0, lastIRQ_ = 0, issued_ = 0, ioUntil_ = 0;
    uint64_t txDeadline_ = 0, lastIO_ = 0;
    uint8_t previousRX_[32] = {};
    bool verified_ = false, live_ = false, awaitingTX_ = false, haveRX_ = false;
    bool draining_ = false, inCall_ = false, interrupted_ = false;
};
#endif
