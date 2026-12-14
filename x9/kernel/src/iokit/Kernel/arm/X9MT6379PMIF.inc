/*
 * Private PLJ110 parent for the TCPCI sink. Include after X9Gauge.inc to
 * reuse the existing PMIF-P mapping, shared SWINF2 mutex and gr/gw barriers.
 * No mapping, alternate slave, command API, boot switch or implicit owner.
 *
 * OPPO MT6993: drivers/spmi/spmi-mtk-pmif-core.c (mt6xxx_regs,
 * mt6993_pmif_arb and pmif_spmi_{read,write}_cmd); drivers/mfd/mt6379-spmi.c
 * (2-byte transfers and overlapping write/read delay).
 */
#include "X9MT6379PDSink.h"
#include "X9MT6379Route.h"
#include "X9MT6993EINT.h"

class X9MT6379PMIF {
public:
    using Sink = X9MT6379PDSink;
    using Key = Sink::Key;
    using Policy = Sink::Policy;
    using Result = Sink::Result;
    using Error = Sink::Error;
    enum class Access { Status, Receive, Acknowledge, Stage, Trigger, Interrupt, Receiver };
    // Live resource descriptor, supplied by the qualified parent, not GIC
    // numbers to program. PLJ110 live.dts: apirq -> pio -> mt6379@e -> tcpc.
    using Route = X9MT6379Route;
    class Notice {
        friend class X9MT6379PMIF;
        const X9MT6379PMIF *source = nullptr;
        Key key = {};
        uint64_t serial = 0, shot = 0, observed = 0, expires = 0;
        unsigned transaction = 0;
    };
    struct Owner {
        void *context;
        // clockMS and owns must also be safe under X9PMIF: no allocation,
        // sleep, nested regmap access or calls back into the protocol stack.
        uint64_t (*clockMS)(void *);
        bool (*claim)(void *, Key, Sink::Link &, Route &);
        // The shared MFD parent owns GPIO EOI and 0x6a. On replay it
        // must retire 0xdf bit 0 and schedule a fresh, bounded capture.
        bool (*finishPD)(void *, Key, uint8_t parentEvents, bool replay);
        bool (*owns)(void *, Key);
        bool (*admit)(void *, Key, Policy::Grant &);
        // Mandatory nonblocking, serialized board guard. Revalidate live
        // board, IRQ, PM state and the exact request (if present). A trigger
        // additionally needs protected cable/auth/thermal/charger/SinkTxOK
        // admission and transaction association at the point of commitment.
        bool (*permitLocked)(void *, Key, Access, const Policy::Request *);
        bool (*readback)(void *, Key, Policy::PD::Readback &);
        bool (*quiesce)(void *, Key, Policy::End, Policy::Fence &);
        // Pinned through complete quiescence, including interrupted drains.
        const X9MT6993EINT *domain;
        uint64_t generation;
    };
    X9MT6379PMIF(X9ChargePortLease &port, const Owner &owner)
        : owner_(owner), sink_(port, callbacks()) {}
    X9MT6379PMIF(const X9MT6379PMIF &) = delete;
    X9MT6379PMIF &operator=(const X9MT6379PMIF &) = delete;
    // All methods except capture() execute on the serialized Type-C
    // workloop. Keep the one-shot parent masked until attach has returned.
    Result attach(uint64_t epoch, uint64_t at, uint64_t expires) {
        Result r = sink_.attach(epoch, at, expires);
        if (r == Result::Pending) {
            serviced_ = 0;
            lastEdge_ = at;
            __atomic_store_n(&captured_, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&armedEpoch_, sink_.key_.epoch, __ATOMIC_RELAXED);
            __atomic_store_n(&armed_, sink_.key_.ticket, __ATOMIC_RELEASE);
        }
        return r;
    }
    // Hard IRQ half: no locks, PMIF, callbacks or allocation. The parent
    // supplies its current masked EINT-W Shot and queues this descriptor by
    // value. A new Request can never re-label an older queued interrupt.
    bool capture(const void *source, Key k, const X9MT6993EINT::Shot &shot, uint64_t at,
                 uint64_t expires, Notice &n) {
        static_assert(__atomic_always_lock_free(8, nullptr), "IRQ needs native atomics");
        n = {};
        const auto &e = shot.event();
        if (!source || source != owner_.context || !k.ticket ||
            __atomic_load_n(&armed_, __ATOMIC_ACQUIRE) != k.ticket ||
            __atomic_load_n(&armedEpoch_, __ATOMIC_RELAXED) != k.epoch ||
            !owner_.domain || !owner_.domain->duringDelivery(shot) ||
            e.generation != owner_.generation || e.gpio != 61 || e.bank != 2 ||
            e.local != 28 || e.trigger() != 8 || !(shot.maskedAfter() & e.bit()))
            return false;
        // The parent serializes capture. An MFD fan-out may never enqueue
        // the same pd_evt twice or move it to the next TX descriptor.
        if (shot.serial() <= lastShot_) return false;
        lastShot_ = shot.serial();
        n.key = k;
        n.shot = shot.serial();
        n.observed = at;
        n.expires = expires;
        n.transaction = __atomic_load_n(&inflight_, __ATOMIC_ACQUIRE);
        n.serial = __atomic_add_fetch(&captured_, 1, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&armed_, __ATOMIC_ACQUIRE) != k.ticket) return false;
        n.source = this;
        return true;
    }
    // One descriptor per wake, never a busy loop over a shared interrupt.
    Result service(const Notice &n) {
        return sink_.run([&]() {
            if (n.source != this || !sink_.live_ || !sink_.verified_ ||
                !sink_.matches(n.key) || !n.serial || n.serial != serviced_ + 1 ||
                n.observed < lastEdge_ || n.observed > sink_.clock() ||
                sink_.clock() >= n.expires) return sink_.stop(Error::Stale);
            // The parent keeps this one-shot masked through the whole
            // serialized service. No other wake or timer inherits admission.
            if (!n.shot || !owner_.domain->lineMatches(owner_.generation, 61, n.shot))
                return sink_.stop(Error::Ownership);
            struct Clear { uint64_t &slot; ~Clear() { slot = 0; } } clear{working_};
            working_ = n.shot;
            serviced_ = n.serial;
            lastEdge_ = n.observed;
            sink_.ioUntil_ = n.expires;
            if (sink_.awaitingTX_ && sink_.txDeadline_ < sink_.ioUntil_)
                sink_.ioUntil_ = sink_.txDeadline_;
            // mt6379_irq_handler fans *every* PMIC IRQ out to pd_evt.
            // Its threaded MFD sibling may already have W1C'd 0x6a.
            // mt6379_pd_evt_handler gates on PD_STAT, not PD_EVT alone.
            uint8_t events, status, replay;
            if (!sink_.read(0x6a, &events, 1) || !sink_.read(0x8a, &status, 1))
                return sink_.stop(sink_.error_);
            if (!status) return Result::Pending; // foreign wake; never renew from it
            unsigned raw;
            if (!sink_.alerts(raw) || !receiverReady()) return sink_.stop(sink_.error_);
            if (!raw || (raw & ~Sink::Owned)) return sink_.stop(Error::Unsupported);
            Sink::IRQ irq = {n.key, sink_.irqSerial_ + 1, n.observed, n.expires,
                             raw & Sink::TX ? n.transaction : 0};
            Result r = sink_.handle(irq, &raw);
            if (r == Result::Off || r == Result::Draining) return r;
            if (!sink_.read(0xdf, &replay, 1)) return sink_.stop(sink_.error_);
            if (!owner_.finishPD(owner_.context, n.key, events, (replay & 1u) != 0) ||
                !sink_.gate()) return sink_.stop(Error::Ownership);
            return r;
        });
    }
    Result tick() {
        if (__atomic_load_n(&captured_, __ATOMIC_ACQUIRE) != serviced_)
            return sink_.cancel(); // missed IRQ: do not renew across a gap
        return sink_.tick();
    }
    Result cancel() { return sink_.cancel(); }
    Result detach(Key k) { return sink_.detach(k); }
    uint64_t nextWakeMS() const { return sink_.nextWakeMS(); }
    Error error() const { return sink_.error(); }
    bool quarantined() const { return quarantined_; }

private:
    enum : unsigned {
        ACC = 0x880, WData = 0x884, RData = 0x894, ValidClear = 0x8a4, Status = 0x8a8,
        ErrorBit = 1u << 18, Idle = 0, Valid = 6
    };
    class Lock {
    public:
        Lock() : held(!X9PMIFAcquire()) {}
        ~Lock() { if (held) X9PMIFRelease(); }
        Lock(const Lock &) = delete;
        Lock &operator=(const Lock &) = delete;
        const bool held;
    };
    // Never accept a runtime owner's self-description without independent
    // evidence of this boot's exact LK topology. No lookup in IRQ/PMIF locks.
    static bool bootRoute() {
        static_assert(sizeof(X9MT6379Topology) == X9_MT6379_ROUTE_BYTES, "route ABI");
        DTEntry chosen;
        const void *bytes = nullptr;
        unsigned n = 0;
        if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
            SecureDTGetProperty(chosen, X9_MT6379_ROUTE_KEY, &bytes, &n) != kSuccess ||
            !bytes || n != sizeof(X9MT6379Topology)) return false;
        X9MT6379Topology topology;
        __builtin_memcpy(&topology, bytes, sizeof(topology));
        return x9_mt6379_topology_valid(&topology);
    }
    bool boardReady() const {
        return !quarantined_ && sweet_board_x9() && gaugePMIF && gaugeType == 0x4231 &&
            sweet_x9_arg("x9_tcpc_ro", 0) == 0;
    }
    // Keep the existing X9 1 ms per-state bound, not an unbounded wait in
    // the shared PMIF critical section. Never retire another user's read.
    bool wait(unsigned expected, bool &error) {
        for (unsigned i = 0; i < 1000; ++i) {
            uint32_t s = gr(gaugePMIF, Status);
            error = (s & ErrorBit) != 0;
            if (((s >> 1) & 7u) == expected) return true;
            if (error) return false;
            IODelay(1);
        }
        return false;
    }
    // Match the already initialized, protected receiver, never program it.
    // TCPCI v1 MSG_HDR_INFO_SET in OPPO std_tcpci_v10.h uses PD_REV20
    // (1), even when the negotiated Request header uses PD_REV30. Do not
    // infer initialization order, GoodCRC delivery or a contract from this.
    bool receiverReady() {
        uint8_t ctrl[2], cc, fault, mtst, rx[2], mask[2];
        if (!sink_.read(0x419, ctrl, 2) || !sink_.read(0x41d, &cc, 1) ||
            !sink_.read(0x41f, &fault, 1) || !sink_.read(0x49f, &mtst, 1) ||
            !sink_.read(0x42e, rx, 2) || !sink_.read(0x412, mask, 2)) return false;
        // mt6379_init_alert_mask: require safety, CC and vendor alerts too.
        const unsigned required = Sink::Owned | Sink::Unsafe | 0x8001u;
        if ((Sink::word(mask) & required) != required) return sink_.fail(Error::Mask);
        if (fault || (mtst & 4)) return sink_.fail(Error::Fault); // Type-C OTP
        if ((mtst & 0x22) != 0x20) return sink_.fail(Error::Detached); // VBUSVALID, !VBUS80
        const bool cc1 = cc & 3, cc2 = cc & 12;
        const bool rd = ctrl[1] & 0x40 ? (cc & 0x10) != 0 :
            ((ctrl[1] >> (cc2 ? 2 : 0)) & 3) == 2;
        if ((cc & 0x20) || cc1 == cc2 || !rd || (ctrl[0] & 3) != unsigned(cc2))
            return sink_.fail(Error::Ownership); // toggling, accessory, wrong polarity or BIST
        const unsigned header = 2u | (sink_.link_.dataRoleDFP ? 8u : 0u);
        if (rx[0] != header || rx[1] != 0x21) return sink_.fail(Error::Reset); // SOP + HRST
        return true;
    }
    static bool receiverRegister(unsigned addr, unsigned n) {
        return (n == 1 && (addr == 0x41d || addr == 0x41f || addr == 0x49f)) ||
               (n == 2 && (addr == 0x419 || addr == 0x42e));
    }
    static bool readable(unsigned addr, unsigned n) {
        if (receiverRegister(addr, n)) return true;
        return (n == 1 && (addr == 0 || addr == 0x6a || addr == 0x8a || addr == 0xdf)) ||
            (n == 2 && (addr == 0x400 || addr == 0x402 ||
            addr == 0x410 || addr == 0x412 ||
            (addr >= 0x430 && addr <= 0x44e && !(addr & 1))));
    }
    static bool writable(unsigned addr, const uint8_t *data, unsigned n,
                         const Policy::Request *r) {
        if (!r) return addr == 0x410 && n == 2 && data[0] &&
            !(data[0] & ~0x74u) && !data[1];
        return (addr == 0x450 && n == 1 && (data[0] == 0x20 || data[0] == 0x30)) ||
            (addr == 0x451 && n == 2 && data[0] == 6) ||
            ((addr == 0x453 || addr == 0x455) && n == 2) || (addr == 0x457 && n == 1);
    }
    int uncertain() {
        quarantined_ = true; // no retries, force-idle or W1C recovery
        return -1;
    }
    int transfer(Key key, unsigned addr, uint8_t *out, const uint8_t *in,
                 unsigned n, const Policy::Request *r) {
        if (!boardReady() || ((out == nullptr) == (in == nullptr)) ||
            (out ? !readable(addr, n) : !writable(addr, in, n, r)) ||
            (r && (r->epoch != key.epoch || r->ticket != key.ticket))) return -1;
        Lock guard;
        if (!guard.held || !sink_.transferCurrent(key) || !(gr(gaugePMIF, 0) & 1)) return -1;
        Access access = out && addr && addr < 0x400 ? Access::Interrupt :
            out && receiverRegister(addr, n) ? Access::Receiver :
            out ? (addr >= 0x430 ? Access::Receive : Access::Status) :
            !r ? Access::Acknowledge : addr == 0x450 ? Access::Trigger : Access::Stage;
        bool error = false;
        if (!wait(Idle, error) || error) return uncertain();
        // Recheck after lock contention AND after the final guard callback.
        // Only the in-progress sink callback may use this private adapter.
        if (!sink_.transferCurrent(key) ||
            !owner_.permitLocked(owner_.context, key, access, r) ||
            !sink_.transferCurrent(key)) return -1;
        uint32_t command = (3u << 30) | (14u << 24) | ((n - 1) << 16) | addr;
        if (in) {
            if (r && __atomic_load_n(&captured_, __ATOMIC_ACQUIRE) != serviced_) return -1;
            uint32_t data = in[0];
            if (n == 2) data |= (uint32_t)in[1] << 8;
            gw(gaugePMIF, WData, data);
            if (access == Access::Trigger)
                __atomic_store_n(&inflight_, r->transaction, __ATOMIC_RELEASE);
            gw(gaugePMIF, ACC, command | (1u << 29));
            bool done = wait(Idle, error);
            // The next reader might be a different X9PMIF client. Satisfy
            // the MT6379 >=8 us spacing before releasing the shared lock.
            IODelay(9);
            if (!done || error) return uncertain();
            if (access == Access::Acknowledge && (data & Sink::TX))
                __atomic_store_n(&inflight_, 0, __ATOMIC_RELEASE);
            return (int)n;
        }
        gw(gaugePMIF, ACC, command);
        if (!wait(Valid, error)) return uncertain();
        // Only our completed read is retired. Even a completed NACK must
        // release SWINF valid, but the returned bytes must never escape.
        uint32_t data = gr(gaugePMIF, RData);
        gw(gaugePMIF, ValidClear, 1);
        bool failedRead = error;
        if (!wait(Idle, error) || failedRead || error) return uncertain();
        out[0] = (uint8_t)data;
        if (n == 2) out[1] = (uint8_t)(data >> 8);
        return (int)n;
    }
    static X9MT6379PMIF &self(void *p) { return *static_cast<X9MT6379PMIF *>(p); }
    Sink::Parent callbacks() {
        if (!owner_.domain || !owner_.generation || !owner_.context || !owner_.clockMS || !owner_.claim || !owner_.owns ||
            !owner_.finishPD || !owner_.admit || !owner_.permitLocked || !owner_.readback || !owner_.quiesce)
            return {};
        return {this,
            [](void *p) { auto &o = self(p).owner_; return o.clockMS(o.context); },
            [](void *p, Key key, Sink::Link &link) {
                auto &o = self(p).owner_;
                Route route = {};
                if (!self(p).boardReady() || !bootRoute() || !o.domain->lineMatches(o.generation, 61, 0) ||
                    !o.claim(o.context, key, link, route)) return false;
                // A claim that returned an invalid route must still be fenced.
                self(p).routed_ = x9_mt6379_route_valid(&route);
                return true;
            },
            [](void *p, Key key) {
                auto &o = self(p).owner_;
                return self(p).routed_ && !self(p).quarantined_ &&
                    o.domain->lineMatches(o.generation, 61, self(p).working_) && o.owns(o.context, key);
            },
            [](void *p, Key key, Policy::Grant &g) {
                auto &o = self(p).owner_;
                // Recheck on attach, protocol advancement and scheduled renewals.
                return self(p).receiverReady() && o.admit(o.context, key, g);
            },
            [](void *p, Key key, unsigned addr, uint8_t *out, unsigned n) {
                return self(p).transfer(key, addr, out, nullptr, n, nullptr);
            },
            [](void *p, Key key, unsigned addr, const uint8_t *in, unsigned n,
               const Policy::Request *r) {
                return self(p).transfer(key, addr, nullptr, in, n, r);
            },
            [](void *p, Key key, Policy::PD::Readback &rb) {
                auto &o = self(p).owner_;
                return o.readback(o.context, key, rb);
            },
            [](void *p, Key key, Policy::End why, Policy::Fence &f) {
                auto &o = self(p).owner_;
                // Parent fence must disable delivery and synchronize all ISR
                // and worker users before granting a new ticket or removal.
                __atomic_store_n(&self(p).armed_, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&self(p).inflight_, 0, __ATOMIC_RELEASE);
                self(p).routed_ = false;
                return o.quiesce(o.context, key, why, f);
            }};
    }
    const Owner owner_;
    uint64_t armed_ = 0, armedEpoch_ = 0, captured_ = 0, serviced_ = 0;
    uint64_t lastEdge_ = 0, lastShot_ = 0, working_ = 0;
    unsigned inflight_ = 0;
    bool routed_ = false, quarantined_ = false;
    Sink sink_;
};
