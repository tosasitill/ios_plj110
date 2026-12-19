/*
 * Private PLJ110 parent for the TCPCI sink. Include after PLJ110Gauge.inc to
 * reuse the existing PMIF-P mapping, shared SWINF2 mutex and gr/gw barriers.
 * No mapping, alternate slave, command API, boot switch or implicit owner.
 *
 * OPPO MT6993: drivers/spmi/spmi-mtk-pmif-core.c (mt6xxx_regs,
 * mt6993_pmif_arb and pmif_spmi_{read,write}_cmd); drivers/mfd/mt6379-spmi.c
 * (2-byte transfers and overlapping write/read delay).
 */
#include "PLJ110MT6379PDSink.h"
#include "PLJ110MT6379Route.h"
#include "PLJ110MT6379MFD.h"
#include "PLJ110MT6379ADC.h"
#include "PLJ110MT6379PowerGuard.h"
#include "PLJ110PDCableProof.h"
#include "PLJ110MT6993EINT.h"

class PLJ110MT6379PMIF {
public:
    using Sink = PLJ110MT6379PDSink;
    using Key = Sink::Key;
    using Policy = Sink::Policy;
    using Result = Sink::Result;
    using Error = Sink::Error;
    enum class Access { Status, Receive, Acknowledge, Stage, Trigger, Interrupt, Receiver, RetireMFD, ADCRead, ADCWrite, Charger };
    // Live resource descriptor, supplied by the qualified parent, not GIC
    // numbers to program. PLJ110 live.dts: apirq -> pio -> mt6379@e -> tcpc.
    using Route = PLJ110MT6379Route;
    class Notice {
        friend class PLJ110MT6379PMIF;
        const PLJ110MT6379PMIF *source = nullptr;
        Key key = {};
        uint64_t serial = 0, shot = 0, observed = 0, expires = 0;
        unsigned transaction = 0;
    };
    struct Owner {
        void *context;
        // clockMS and owns must also be safe under PLJ110PMIF: no allocation,
        // sleep, nested regmap access or calls back into the protocol stack.
        uint64_t (*clockMS)(void *);
        bool (*claim)(void *, Key, Sink::Link &, Route &);
        // The physical parent holds the MFD through one serialized batch.
        // It must reserve all live sibling/hardchild consumers before W1C;
        // deliverMFD completes them and applies new protection state before
        // this service can acknowledge or send any TCPCI packet.
        bool (*reserveMFD)(void *, Key, const PLJ110MT6379MFD::Batch &);
        // Always complete a successful reservation, including after a
        // partial abort. false (or a missing receipt) forbids rearming.
        bool (*deliverMFD)(void *, Key, const PLJ110MT6379MFD::Batch &, bool allRetired);
        // Requires the same live one-shot. If bit 0 is set, schedule a
        // qualified bounded follow-up; never re-label the current Notice.
        bool (*finishPD)(void *, Key, uint64_t shot, bool replay);
        bool (*owns)(void *, Key);
        bool (*admit)(void *, Key, Policy::Grant &, PLJ110ChargeFeedback::Frame &);
        // Mandatory nonblocking, serialized board guard. Revalidate live
        // board, IRQ, PM state and the exact request (if present). A trigger
        // additionally needs protected cable/auth/thermal/charger/SinkTxOK
        // admission and transaction association at the point of commitment.
        bool (*permitLocked)(void *, Key, Access, const Policy::Request *);
        bool (*readback)(void *, Key, Policy::PD::Readback &, PLJ110ChargeFeedback::Frame &);
        bool (*quiesce)(void *, Key, Policy::End, Policy::Fence &);
        // Pinned through complete quiescence, including interrupted drains.
        const PLJ110MT6993EINT *domain;
        uint64_t generation;
        // Optional independent converter lock, not just the PMIF lock.
        // Own all ADC channels and pin PM until finish; it must isolate that
        // ADC (and stop unsafe power) if a sequence finishes uncertain.
        bool (*holdADC)(void *, Key, PLJ110MT6379ADC::Channel, uint64_t until) = nullptr;
        bool (*finishADC)(void *, Key, bool clean) = nullptr;
        // Nonblocking access to the same native controller's SOP' reply.
        // No userspace evidence, discovery attempts, VCONN writes or I/O in
        // this callback. Missing proof prohibits high-current requests.
        bool (*cableIdentityLocked)(void *, Key, PLJ110PDCableProof &) = nullptr;
    };
    PLJ110MT6379PMIF(PLJ110ChargePortLease &port, const Owner &owner)
        : owner_(owner), sink_(port, callbacks()) {}
    PLJ110MT6379PMIF(const PLJ110MT6379PMIF &) = delete;
    PLJ110MT6379PMIF &operator=(const PLJ110MT6379PMIF &) = delete;
    // All methods except capture() execute on the serialized Type-C
    // workloop. Keep the one-shot parent masked until attach has returned.
    Result attach(uint64_t epoch, uint64_t at, uint64_t expires) {
        Result r = sink_.attach(epoch, at, expires);
        if (r != Result::Reentered) last_ = r;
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
    bool capture(const void *source, Key k, const PLJ110MT6993EINT::Shot &shot, uint64_t at,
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
        return record(sink_.run([&]() {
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
            PLJ110MT6379MFD::Batch batch = {};
            const auto read8 = [&](unsigned reg, uint8_t &v) { return sink_.read(reg, &v, 1); };
            const auto ack = [&](unsigned reg, uint8_t v) {
                return transfer(n.key, reg, nullptr, &v, 1, nullptr, true) == 1 &&
                       sink_.gate();
            };
            if (!PLJ110MT6379MFD::collect(batch, n.shot, sink_.ioUntil_, read8) ||
                !owner_.reserveMFD(owner_.context, n.key, batch))
                return sink_.stop(sink_.error_ == Error::None ? Error::Ownership : sink_.error_);
            const bool protectionTrip = PLJ110MT6379PowerGuard::pending(batch.raw);
            const bool retired = sink_.gate() && PLJ110MT6379MFD::retire(batch, read8, ack);
            const bool delivered = owner_.deliverMFD(owner_.context, n.key, batch, retired);
            if (!retired || !delivered || !sink_.gate())
                return sink_.stop(sink_.error_ == Error::None ? Error::Ownership : sink_.error_);
            if (protectionTrip) return sink_.stop(Error::Fault);
            // Work woken only by another MFD function cannot certify or
            // renew a contract. PD_STAT, not the PD_EVT bit, gates pd_evt.
            if (!batch.pdStat) return Result::Pending;
            uint8_t replay;
            unsigned raw;
            if (!sink_.alerts(raw) || !receiverReady()) return sink_.stop(sink_.error_);
            if (!raw || (raw & ~Sink::Owned)) return sink_.stop(Error::Unsupported);
            Sink::IRQ irq = {n.key, sink_.irqSerial_ + 1, n.observed, n.expires,
                             raw & Sink::TX ? n.transaction : 0};
            Result r = sink_.handle(irq, &raw);
            if (r == Result::Off || r == Result::Draining) return r;
            if (!sink_.read(0xdf, &replay, 1)) return sink_.stop(sink_.error_);
            if (!owner_.finishPD(owner_.context, n.key, n.shot, (replay & 1u) != 0) ||
                !sink_.gate()) return sink_.stop(Error::Ownership);
            return r;
        }));
    }
    Result tick() {
        if (__atomic_load_n(&captured_, __ATOMIC_ACQUIRE) != serviced_)
            return sink_.cancel(); // missed IRQ: do not renew across a gap
        return record(sink_.tick());
    }
    Result retune(Key k) {
        if (!sink_.matches(k)) return sink_.retune(k); // old key cannot revoke current telemetry
        if (__atomic_load_n(&captured_, __ATOMIC_ACQUIRE) != serviced_)
            return sink_.cancel(); // queued physical delivery outranks a target update
        return record(sink_.retune(k));
    }
    // Run only as a distinct workloop action, never from a protocol callback.
    // Return PMIC sideband, not independently confirmed total USB input.
    bool sampleADC(Key k, PLJ110MT6379ADC::Channel channel, uint64_t expires,
                   PLJ110MT6379ADC::Sample &out) {
        out = {};
        if (adcBusy_ || !owner_.holdADC || !owner_.finishADC ||
            !PLJ110MT6379ADC::supported(channel) || !sink_.matches(k) ||
            !sink_.live_ || !sink_.verified_ || sink_.inCall_ || sink_.awaitingTX_ ||
            !nextWakeMS() || (last_ != Result::PPS && last_ != Result::Fixed)) return false;
        const uint64_t began = sink_.clock();
        const uint64_t until = expires < nextWakeMS() ? expires : nextWakeMS();
        // Conversion, report selection, and PMIF transfers do not belong
        // on an IRQ deadline. Never start into a renewal or a queued IRQ.
        if (until <= began || until-began <= 7 ||
            !adcCurrent(k, began, until)) return false;
        adcBusy_ = true;
        bool clean = true, ok = false;
        uint16_t value = 0;
        if (owner_.holdADC(owner_.context, k, channel, until)) {
            const auto read = [&](unsigned addr, uint8_t *v, unsigned n) {
                return adcTransfer(k, began, until, addr, v, nullptr, n);
            };
            const auto write = [&](unsigned addr, uint8_t v) {
                return adcTransfer(k, began, until, addr, nullptr, &v, 1);
            };
            const auto delay = [&](unsigned usec) {
                if (!adcCurrent(k, began, until)) return false;
                if (usec >= 1000) IOSleep((usec+999)/1000);
                else IODelay(usec);
                return adcCurrent(k, began, until);
            };
            bool dirty = false;
            ok = PLJ110MT6379ADC::run(channel, read, write, delay, dirty, value);
            clean = !dirty && !quarantined_;
            if (!owner_.finishADC(owner_.context, k, clean)) clean = false;
        }
        adcBusy_ = false;
        if (!clean) {
            (void)sink_.cancel();
            return false;
        }
        const uint64_t end = sink_.clock();
        if (!ok || !adcCurrent(k, began, until) || end < began || end >= until) return false;
        out = {channel, k.epoch, k.ticket, began, end, until, value};
        return true;
    }

    Result cancel() { return sink_.cancel(); }
    Result detach(Key k) { return sink_.detach(k); }
    uint64_t nextWakeMS() const { return sink_.nextWakeMS(); }
    Error error() const { return sink_.error(); }
    // Only the serialized Type-C/charge workloop calls this accessor.
    bool matchesSession(Key k) const {
        return (sink_.live_ || sink_.draining_) && sink_.matches(k);
    }
    bool sessionKey(Key &k) const {
        if (!sink_.live_ || !sink_.verified_ || !sink_.key_.ticket) return false;
        k = sink_.key_;
        return true;
    }
    bool quarantined() const { return quarantined_; }

private:
    Result record(Result r) {
        if (r == Result::Reentered) return r;
        last_ = r;
        using Mode = PLJ110ChargePortMode;
        const auto k = sink_.key_;
        const auto data = feedback_.reading(nextWakeMS());
        bool valid = (r == Result::Fixed && data.mode == Mode::PD) ||
                     (r == Result::PPS && data.mode == Mode::PPS);
        if (sink_.live_) {
            sink_.port_.publish(Mode::PD, k.epoch, k.ticket,
                                valid ? data : PLJ110ChargeFeedback::Reading{}, sink_.clock());
            // A report consumer may briefly contend with the gauge. Never
            // rearm or certify a contract after the work item's deadline.
            const uint64_t after = sink_.clock();
            if (after < sink_.lastIO_ || after >= sink_.ioUntil_ ||
                (nextWakeMS() && after >= nextWakeMS()) || !owner_.domain->live(owner_.generation))
                return sink_.cancel();
        }
        return r;
    }
    enum : unsigned {
        ACC = 0x880, WData = 0x884, RData = 0x894, ValidClear = 0x8a4, Status = 0x8a8,
        ErrorBit = 1u << 18, Idle = 0, Valid = 6
    };
    class Lock {
    public:
        Lock() : held(!PLJ110PMIFAcquire()) {}
        ~Lock() { if (held) PLJ110PMIFRelease(); }
        Lock(const Lock &) = delete;
        Lock &operator=(const Lock &) = delete;
        const bool held;
    };
    // Never accept a runtime owner's self-description without independent
    // evidence of this boot's exact LK topology. No lookup in IRQ/PMIF locks.
    static bool bootRoute() {
        static_assert(sizeof(PLJ110MT6379Topology) == PLJ110_MT6379_ROUTE_BYTES, "route ABI");
        DTEntry chosen;
        const void *bytes = nullptr;
        unsigned n = 0;
        if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
            SecureDTGetProperty(chosen, PLJ110_MT6379_ROUTE_KEY, &bytes, &n) != kSuccess ||
            !bytes || n != sizeof(PLJ110MT6379Topology)) return false;
        PLJ110MT6379Topology topology;
        __builtin_memcpy(&topology, bytes, sizeof(topology));
        return plj110_mt6379_topology_valid(&topology);
    }
    bool boardReady() const {
        return !quarantined_ && plj110_board() && gaugePMIF && gaugeType == 0x4231 &&
            plj110_arg("plj110_tcpc_ro", 0) == 0;
    }
    // Keep the existing PLJ110 1 ms per-state bound, not an unbounded wait in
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
        if (!connectorOK([&](unsigned reg,uint8_t &v) { return sink_.read(reg,&v,1); }))
            return sink_.fail(Error::Fault);
        const bool cc1 = cc & 3, cc2 = cc & 12;
        const bool rd = ctrl[1] & 0x40 ? (cc & 0x10) != 0 :
            ((ctrl[1] >> (cc2 ? 2 : 0)) & 3) == 2;
        if ((cc & 0x20) || cc1 == cc2 || !rd || (ctrl[0] & 3) != unsigned(cc2))
            return sink_.fail(Error::Ownership); // toggling, accessory, wrong polarity or BIST
        const unsigned header = 2u | (sink_.link_.dataRoleDFP ? 8u : 0u);
        if (rx[0] != header || rx[1] != 0x21) return sink_.fail(Error::Reset); // SOP + HRST
        return true;
    }
    template<class Read>
    static bool connectorOK(Read read) {
        // tcpc_mt6379.c MTMASK/MTINT/MTST, translated to TCPC bank 0x400.
        // Type-C OTP is in the boot topology; stock always arms VCON faults.
        // Other detector masks are board-policy dependent, so do not program
        // or guess them. Latched/live hazards still veto independent of mask.
        uint8_t v;
        if (!read(0x491,v) || !(v & 0x04) ||
            !read(0x492,v) || (v & 0x37) != 0x37) return false;
        const unsigned regs[] = {0x498,0x499,0x49a,0x49b,0x4a0,0x4a1,0x4a2};
        for (unsigned reg : regs) {
            const uint8_t bad = reg == 0x498 ? 0x04 :
                reg == 0x499 || reg == 0x4a0 ? 0x37 : // VCON protection latched + live
                reg == 0x49a || reg == 0x4a1 ? 0xc0 : // VBUS short to either CC
                0xe2; // FOD OV, LR, HR and discharge failure, not FOD_DONE
            if (!read(reg,v) || (v & bad)) return false;
        }
        return true;
    }
    static bool receiverRegister(unsigned addr, unsigned n) {
        return (n == 1 && (addr == 0x41d || addr == 0x41f || addr == 0x49f ||
                addr == 0x491 || addr == 0x492 || (addr >= 0x498 && addr <= 0x49b) ||
                (addr >= 0x4a0 && addr <= 0x4a2))) ||
               (n == 2 && (addr == 0x419 || addr == 0x42e));
    }
    static bool readable(unsigned addr, unsigned n) {
        if (receiverRegister(addr, n)) return true;
        return (n == 1 && (addr == 0 || addr == 0xdf || PLJ110MT6379MFD::readable(addr))) ||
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
                 unsigned n, const Policy::Request *r, bool mfdAck = false) {
        if (mfdAck && (!working_ || !in || n != 1 || !*in || r ||
            !PLJ110MT6379MFD::eventRegister(addr))) return -1;
        if (!boardReady() || ((out == nullptr) == (in == nullptr)) ||
            (out ? (!readable(addr, n) || (addr && addr < 0x400 && !working_)) :
                   !mfdAck && !writable(addr, in, n, r)) ||
            (r && (r->epoch != key.epoch || r->ticket != key.ticket ||
                   !feedback_.allows(r->mv, r->ma)))) return -1;
        Lock guard;
        if (!guard.held || !sink_.transferCurrent(key) || !(gr(gaugePMIF, 0) & 1)) return -1;
        Access access = mfdAck ? Access::RetireMFD : out && addr && addr < 0x400 ? Access::Interrupt :
            out && receiverRegister(addr, n) ? Access::Receiver :
            out ? (addr >= 0x430 ? Access::Receive : Access::Status) :
            !r ? Access::Acknowledge : addr == 0x450 ? Access::Trigger : Access::Stage;
        bool error = false;
        if (!wait(Idle, error) || error) return uncertain();
        // Recheck after lock contention AND after the final guard callback.
        // Only the in-progress sink callback may use this private adapter.
        if (access == Access::Trigger &&
            (!chargerAvailableLocked(key) || !ccAtTrigger(key,
              r->action == Policy::Action::RetunePPS || r->action == Policy::Action::RefreshPPS)))
            return -1;
        const bool high = access == Access::Trigger && r->ma > 3000;
        PLJ110PDCableProof cable = {};
        if (high && (!owner_.cableIdentityLocked ||
                     !owner_.cableIdentityLocked(owner_.context,key,cable))) return -1;
        if (!sink_.transferCurrent(key) ||
            !owner_.permitLocked(owner_.context, key, access, r) ||
            !sink_.transferCurrent(key) ||
            (high && !cable.allowsAbove3A(key.epoch,key.ticket,feedback_.cableID(),sink_.clock())))
            return -1;
        return commandLocked(addr, out, in, n, access, r);
    }

    bool adcCurrent(Key k, uint64_t began, uint64_t until) const {
        const uint64_t at = sink_.clock();
        return !quarantined_ && at >= began && at < until && at >= sink_.lastIO_ &&
            sink_.live_ && sink_.matches(k) && !sink_.inCall_ && !sink_.awaitingTX_ &&
            sink_.port_.owns(PLJ110ChargePortMode::PD, k.epoch, k.ticket) &&
            !sink_.port_.usbPriority() && owner_.domain->lineMatches(owner_.generation, 61, 0) &&
            __atomic_load_n(&captured_, __ATOMIC_ACQUIRE) == serviced_ &&
            owner_.owns(owner_.context, k);
    }
    bool adcTransfer(Key k, uint64_t began, uint64_t until, unsigned addr,
                     uint8_t *out, const uint8_t *in, unsigned n) {
        using ADC = PLJ110MT6379ADC;
        if (!adcBusy_ || !boardReady() ||
            (out ? (in || !((n == 1 && (addr == ADC::Control || addr == ADC::Select)) ||
                            (n == 2 && addr == ADC::Report))) :
                   (!in || n != 1 || !(addr == ADC::Select ||
                       (addr == ADC::Control && ADC::supported(static_cast<ADC::Channel>(*in)))))))
            return false;
        Lock guard;
        if (!guard.held || !adcCurrent(k, began, until) || !(gr(gaugePMIF, 0) & 1)) return false;
        bool error = false;
        if (!wait(Idle, error) || error) { uncertain(); return false; }
        const Access a = out ? Access::ADCRead : Access::ADCWrite;
        if (!adcCurrent(k, began, until) || !owner_.permitLocked(owner_.context, k, a, nullptr) ||
            !adcCurrent(k, began, until)) return false;
        return commandLocked(addr, out, in, n, a, nullptr) == int(n) &&
               adcCurrent(k, began, until);
    }
    bool chargerAvailable(Key k) {
        if (!boardReady()) return false;
        Lock guard;
        if (!guard.held || !sink_.transferCurrent(k) || !(gr(gaugePMIF,0) & 1))
            return false;
        bool error = false;
        if (!wait(Idle,error) || error) { uncertain(); return false; }
        return chargerAvailableLocked(k);
    }
    bool chargerAvailableLocked(Key k) {
        return PLJ110MT6379PowerGuard::sample([&](unsigned reg,uint8_t &v) {
            return sink_.transferCurrent(k) &&
                owner_.permitLocked(owner_.context,k,Access::Charger,nullptr) &&
                sink_.transferCurrent(k) &&
                commandLocked(reg,&v,nullptr,1,Access::Charger,nullptr)==1;
        }) && sink_.transferCurrent(k);
    }
    bool ccAtTrigger(Key k, bool newAMS) {
        // For an initiated PD 3.x AMS from an explicit contract, the
        // stock TCPM requires Rp 3.0 on the active CC (SinkTxOK). An initial
        // reply to Source_Capabilities is not such an initiation. Re-read
        // the wire-facing state under the same PMIF lock as the TX commit.
        const auto read = [&](unsigned reg,uint8_t &v) {
            return sink_.transferCurrent(k) &&
                owner_.permitLocked(owner_.context,k,Access::Receiver,nullptr) &&
                sink_.transferCurrent(k) &&
                commandLocked(reg,&v,nullptr,1,Access::Receiver,nullptr)==1;
        };
        if (!connectorOK(read)) return false;
        uint8_t cc = 0, ctrl[2] = {}, alert[2] = {};
        if (!owner_.permitLocked(owner_.context, k, Access::Receiver, nullptr) ||
            !sink_.transferCurrent(k) ||
            commandLocked(0x419,ctrl,nullptr,2,Access::Receiver,nullptr)!=2 ||
            commandLocked(0x41d,&cc,nullptr,1,Access::Receiver,nullptr)!=1 ||
            !owner_.permitLocked(owner_.context, k, Access::Status, nullptr) ||
            !sink_.transferCurrent(k) ||
            commandLocked(0x410,alert,nullptr,2,Access::Status,nullptr)!=2) return false;
        const unsigned polarity = ctrl[0] & 1;
        const unsigned active = (cc >> (polarity*2)) & 3;
        const unsigned other = (cc >> ((polarity^1)*2)) & 3;
        const bool rd = ctrl[1] & 0x40 ? (cc & 0x10) != 0 :
                      ((ctrl[1] >> (polarity*2)) & 3) == 2;
        return active && (!newAMS || active == 3u) && !other && rd && !(cc & 0x20) &&
               !(ctrl[0] & 2) && !Sink::word(alert) && sink_.transferCurrent(k);
    }
    int commandLocked(unsigned addr, uint8_t *out, const uint8_t *in, unsigned n,
                      Access access, const Policy::Request *r) {
        bool error = false;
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
            // The next reader might be a different PLJ110PMIF client. Satisfy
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
    static PLJ110MT6379PMIF &self(void *p) { return *static_cast<PLJ110MT6379PMIF *>(p); }
    Sink::Parent callbacks() {
        if (!owner_.domain || !owner_.generation || !owner_.context || !owner_.clockMS || !owner_.claim || !owner_.owns ||
            !owner_.reserveMFD || !owner_.deliverMFD || !owner_.finishPD ||
            !owner_.admit || !owner_.permitLocked || !owner_.readback || !owner_.quiesce)
            return {};
        return {this,
            [](void *p) { auto &o = self(p).owner_; return o.clockMS(o.context); },
            [](void *p, Key key, Sink::Link &link) {
                auto &o = self(p).owner_;
                Route route = {};
                if (!self(p).boardReady() || !bootRoute() || !o.domain->lineMatches(o.generation, 61, 0) ||
                    !o.claim(o.context, key, link, route)) return false;
                // A claim that returned an invalid route must still be fenced.
                self(p).routed_ = plj110_mt6379_route_valid(&route);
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
                PLJ110ChargeFeedback::Frame path = {};
                const auto &current = self(p).sink_.current_;
                if (!self(p).receiverReady() || !self(p).chargerAvailable(key) ||
                    !o.admit(o.context, key, g, path) ||
                    path.observed < g.observed ||
                    !self(p).feedback_.observe(path, key.epoch, key.ticket, o.clockMS(o.context),
                                               current.transaction != 0) ||
                    (current.transaction && !self(p).feedback_.allows(current.mv, current.ma)))
                    return false;
                if (path.expires < g.expires) g.expires = path.expires;
                return true;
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
                PLJ110ChargeFeedback::Frame path = {};
                if (!o.readback(o.context, key, rb, path) || path.observed < rb.observed ||
                    path.inputMA > rb.ma || !self(p).feedback_.observe(path, key.epoch, key.ticket,
                        o.clockMS(o.context), true, rb.selected == Policy::PD::PPS ?
                        PLJ110ChargePortMode::PPS : PLJ110ChargePortMode::PD, rb.transaction) ||
                    !self(p).feedback_.allows(rb.mv, rb.ma)) return false;
                if (path.expires < rb.expires) rb.expires = path.expires;
                if (rb.expires < self(p).sink_.ioUntil_) self(p).sink_.ioUntil_ = rb.expires;
                return true;
            },
            [](void *p, Key key, Policy::End why, Policy::Fence &f) {
                auto &o = self(p).owner_;
                // Parent fence must disable delivery and synchronize all ISR
                // and worker users before granting a new ticket or removal.
                __atomic_store_n(&self(p).armed_, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&self(p).inflight_, 0, __ATOMIC_RELEASE);
                self(p).routed_ = false;
                self(p).sink_.port_.publish(PLJ110ChargePortMode::PD, key.epoch, key.ticket, {}, 0);
                return o.quiesce(o.context, key, why, f);
            }};
    }
    Result last_ = Result::Off;
    PLJ110ChargeFeedback feedback_;
    const Owner owner_;
    uint64_t armed_ = 0, armedEpoch_ = 0, captured_ = 0, serviced_ = 0;
    uint64_t lastEdge_ = 0, lastShot_ = 0, working_ = 0;
    unsigned inflight_ = 0;
    bool routed_ = false, quarantined_ = false, adcBusy_ = false;
    Sink sink_;
};
