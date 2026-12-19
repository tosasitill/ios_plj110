/* Board-owned kernel glue for the demonstrated PPS-only path. The object
 * remains pinned until a true independent teardown. It never translates an
 * IORegistry property, boot arg or fixture into a hardware provider. */
#if defined(KERNEL)
#include <IOKit/IOCommandGate.h>
#include <libkern/c++/safe_allocation.h>
#endif

class PLJ110PPSNativeBinding {
    using Native = PLJ110MT6993NativeEINT;
    using E = PLJ110MT6993EINT;
    using PD = PLJ110MT6379PMIF;
public:
    using Key = PD::Key;
    enum class Bound { Absent, Parked, NeedsFence };
    struct Board {
        void *context;
        IOWorkLoop *workloop; // same loop owns Type-C, PD, safety and every PM request
        IOService *powerProvider; // actual controller power parent, not a guessed root domain
        Native::Parent::Owner eint;
        PD::Owner pmic;
        // Keeps GPIO61 delivery parked and synchronizes any ISR for this
        // leaf. Must not park/clear other shared GPIOs.
        bool (*parkPD)(void *);
        // Exact qualified new attachment, including preinitialized TCPC,
        // physical role, protected limits, cable and hardware lifetimes.
        bool (*candidate)(void *,uint64_t epoch,uint64_t &observed,uint64_t &expires);
        // Only the actual parent registers/unmasks either half of GPIO61.
        // Once this returns, a matched hard IRQ may immediately arrive.
        bool (*armPD)(void *,Key);
        // Native IRQ clock and finite packet deadline, no bus I/O.
        bool (*stamp)(void *,const E::Shot &,Key,uint64_t &observed,uint64_t &expires);
        // Awake PM requalification and verified autonomous protection even
        // if OS power management later times out.
        bool (*ready)(void *);
        // Full shared source parked/fenced before releasing the GIC lease.
        bool (*parkAll)(void *);
    };
    PLJ110PPSNativeBinding() = default;
    PLJ110PPSNativeBinding(const PLJ110PPSNativeBinding &) = delete;
    PLJ110PPSNativeBinding &operator=(const PLJ110PPSNativeBinding &) = delete;

    Bound bind(Board b, uint32_t generation, uint64_t affinity) {
        if (claimed_ || !generation || !b.context || !b.workloop || !b.workloop->inGate() ||
            !b.powerProvider || !b.pmic.context || !b.pmic.clockMS || !b.pmic.claim || !b.pmic.owns ||
            !b.pmic.reserveMFD || !b.pmic.deliverMFD || !b.pmic.finishPD || !b.pmic.admit ||
            !b.pmic.readback || !b.pmic.permitLocked || !b.pmic.quiesce ||
            b.pmic.domain || b.pmic.generation ||
            !b.eint.context || !b.eint.held || !b.eint.enterIRQ || !b.eint.leaveIRQ ||
            !b.eint.deliver || !b.eint.covers || !b.eint.allow || !b.eint.faultIRQ ||
            !b.eint.fenced || !b.parkPD || !b.candidate || !b.armPD || !b.stamp ||
            !b.ready || !b.parkAll || !b.ready(b.context) ||
            !b.parkPD(b.context) || !b.parkAll(b.context)) return Bound::Absent;
        b_ = b;
        claimed_ = true;
        const Native::Parent::Owner delegate = {this,
            [](void *p,uint32_t g) { auto &e = self(p).b_.eint; return e.held(e.context,g); },
            [](void *p,uint32_t g) { auto &e = self(p).b_.eint; return e.enterIRQ(e.context,g); },
            [](void *p,uint32_t g) { auto &e = self(p).b_.eint; e.leaveIRQ(e.context,g); },
            [](void *p,const E::Event &ev) { return self(p).deliver(ev); },
            [](void *p,unsigned gpio,unsigned bank,unsigned local) {
                auto &e = self(p).b_.eint; return e.covers(e.context,gpio,bank,local);
            },
            [](void *p,const E::Command &c) { auto &e = self(p).b_.eint; return e.allow(e.context,c); },
            [](void *p,uint32_t g) {
                auto &s = self(p); auto &e = s.b_.eint;
                __atomic_store_n(&s.ticket_,0,__ATOMIC_RELEASE);
                e.faultIRQ(e.context,g);
            },
            [](void *p,uint32_t g) { auto &e = self(p).b_.eint; return e.fenced(e.context,g); }};
        const bool native = eint_.bind(delegate,generation,affinity);
        domainBound_ = eint_.parent().retainsOwner();
        if (!native) return unbind() ? Bound::Absent : Bound::NeedsFence;

        PD::Owner o = b_.pmic;
        o.domain = &eint_.parent().domain(); o.generation = generation;
        pd_ = new (pdStorage_) PD(port_,o);
        worker_ = OSTypeAlloc(PLJ110ChargeWorker);
        if (!worker_ || !worker_->init()) return unbind() ? Bound::Absent : Bound::NeedsFence;
        const PLJ110ChargeWorker::Board w = {this,
            [](void *p) {
                auto &s = self(p);
                __atomic_store_n(&s.ticket_,0,__ATOMIC_RELEASE);
                return s.b_.parkPD(s.b_.context);
            },
            [](void *p) { auto &s = self(p); return s.b_.ready(s.b_.context); },
            [](void *p,const E::Shot &shot,PLJ110ChargePortMode mode) {
                auto &s = self(p);
                return mode == PLJ110ChargePortMode::PD && s.onPDKey() &&
                    s.eint_.parent().rearm(shot);
            }};
        workerBound_ = worker_->bind(b_.workloop,port_,pd_,nullptr,w);
        if (!workerBound_) return unbind() ? Bound::Absent : Bound::NeedsFence;
        return Bound::Parked; // no attach, no charge session, no IRQ unmask
    }

    bool sleep() {
        if (!gate() || !workerBound_) return false;
        __atomic_store_n(&ticket_,0,__ATOMIC_RELEASE);
        stopPending_ = !worker_->suspend();
        return !stopPending_;
    }

    // Called only by the physical Type-C owner on the same workloop after
    // independent USB arbitration and qualified sink/cable initialization.
    bool connected(uint64_t epoch) {
        uint64_t at = 0, until = 0;
        if (!gate() || !workerBound_ || stopPending_ || port_.busy() || !epoch ||
            port_.usbPriority() || !b_.ready(b_.context) || !b_.parkPD(b_.context) ||
            !b_.candidate(b_.context,epoch,at,until)) return false;
        if (pd_->attach(epoch,at,until) != PD::Result::Pending) return false;
        Key k;
        if (!pd_->sessionKey(k)) { (void)sleep(); return false; }
        __atomic_store_n(&epoch_,k.epoch,__ATOMIC_RELAXED);
        __atomic_store_n(&ticket_,k.ticket,__ATOMIC_RELEASE);
        if (!b_.armPD(b_.context,k)) { (void)sleep(); return false; }
        worker_->wake();
        return true;
    }
    void usbPriority(bool request) {
        if (!gate() || !workerBound_) return;
        port_.setUsbPriority(request);
        worker_->wake();
    }
    void disconnected(Key k) {
        if (!gate() || !workerBound_ || !pd_->matchesSession(k)) return;
        __atomic_store_n(&ticket_,0,__ATOMIC_RELEASE);
        (void)b_.parkPD(b_.context);
        (void)pd_->detach(k);
        worker_->wake(); // a failed real fence retains the old lease
    }
    bool sessionKey(Key &k) const { return gate() && pd_ && pd_->sessionKey(k); }
    bool unbind() {
        if (!gate()) return false;
        __atomic_store_n(&ticket_,0,__ATOMIC_RELEASE);
        if (!b_.parkPD(b_.context)) return false;
        if (workerBound_) {
            if (!worker_->unbind()) return false;
            workerBound_ = false;
        }
        if (!b_.parkAll(b_.context)) return false;
        if (domainBound_) {
            if (!eint_.parent().stop()) return false;
            domainBound_ = false;
        }
        if (pd_) { pd_->~PD(); pd_ = nullptr; }
        OSSafeReleaseNULL(worker_);
        b_ = {};
        claimed_ = stopPending_ = false;
        return true;
    }

private:
    friend class PLJ110PPSPowerInterest;
    // Normal operation can leave Parked only via this bound PM observer.
    bool awake() {
        return gate() && workerBound_ && !stopPending_ && worker_->resume();
    }
    bool registeredPowerParent(IOService *p,IOWorkLoop *l) const {
        return claimed_ && workerBound_ && b_.powerProvider == p && b_.workloop == l;
    }
    static PLJ110PPSNativeBinding &self(void *p) { return *static_cast<PLJ110PPSNativeBinding *>(p); }
    bool gate() const { return claimed_ && b_.workloop->inGate(); }
    bool onPDKey() const { return __atomic_load_n(&ticket_,__ATOMIC_ACQUIRE) != 0; }
    bool matches(Key k) const {
        return k.ticket && __atomic_load_n(&ticket_,__ATOMIC_ACQUIRE) == k.ticket &&
            __atomic_load_n(&epoch_,__ATOMIC_RELAXED) == k.epoch;
    }
    bool deliver(const E::Event &ev) {
        // Default routing still belongs to the shared owner's existing
        // siblings while no protected PD client owns this connection.
        const uint64_t armed = __atomic_load_n(&ticket_,__ATOMIC_ACQUIRE);
        const Key k = {__atomic_load_n(&epoch_,__ATOMIC_RELAXED),armed};
        if (ev.gpio != 61 || !k.ticket) return b_.eint.deliver(b_.eint.context,ev);
        uint64_t at = 0, until = 0;
        E::Shot shot;
        return matches(k) && eint_.parent().take(ev,8,shot) &&
            b_.stamp(b_.context,shot,k,at,until) && at < until &&
            worker_->queuePD(b_.pmic.context,k,shot,at,until);
    }
    Board b_ = {};
    Native eint_;
    PLJ110BatteryChargePort port_;
    alignas(PD) uint8_t pdStorage_[sizeof(PD)];
    PD *pd_ = nullptr;
    PLJ110ChargeWorker *worker_ = nullptr;
    uint64_t ticket_ = 0, epoch_ = 0;
    bool claimed_ = false, workerBound_ = false, domainBound_ = false, stopPending_ = false;
};

// Register as an interested child of the actual provider, not the desktop
// root domain. Nothing here requests power or claims a PM veto. The
// provider's autonomous hardware protection is a prerequisite, including
// when macOS times out an interested driver's acknowledgement.
class PLJ110PPSPowerInterest : public IOService {
    OSDeclareDefaultStructors(PLJ110PPSPowerInterest);
    enum class Action : uint8_t { Sleep, Wake, InitialWake, DidSleep, Terminal, Close };
    struct Work { Action action; bool ack = false; };
public:
    // Called outside the provider workloop, by a retained physical owner.
    bool listen(IOService *actualPowerProvider, IOWorkLoop *loop,
                PLJ110PPSNativeBinding &binding, unsigned maxFenceUS) {
        if (used_ || parent_ || !actualPowerProvider || !loop || loop->inGate() ||
            !maxFenceUS || maxFenceUS > INT32_MAX ||
            !binding.registeredPowerParent(actualPowerProvider,loop)) return false;
        gate_ = IOCommandGate::commandGate(this);
        if (!gate_ || loop->addEventSource(gate_) != kIOReturnSuccess) {
            OSSafeReleaseNULL(gate_);
            return false;
        }
        loop_ = loop; loop_->retain();
        parent_ = actualPowerProvider; parent_->retain();
        binding_ = &binding;
        limit_ = maxFenceUS; // native worst-case fence bound, never a wait in ISR
        used_ = listening_ = true;
        const auto initial = parent_->registerInterestedDriver(this);
        // Zero can mean the real driver has not registered PM yet.
        if (initial & kIOPMPowerOn) (void)run(Action::InitialWake);
        return true;
    }
    IOReturn powerStateWillChangeTo(IOPMPowerFlags flags, unsigned long,
                                    IOService *device) override {
        if (device != parent_ || (flags & kIOPMPowerOn)) return kIOPMAckImplied;
        return run(Action::Sleep) ? kIOPMAckImplied : static_cast<IOReturn>(limit_);
    }
    IOReturn powerStateDidChangeTo(IOPMPowerFlags flags, unsigned long,
                                   IOService *device) override {
        if (device == parent_)
            (void)run((flags & kIOPMPowerOn) ? Action::Wake : Action::DidSleep);
        return kIOPMAckImplied; // no fresh hardware claim made by notification alone
    }
    // Called outside the gate on a real stop completion. Do not acknowledge
    // a stale request, OS timeout, software cancel or failed physical drain.
    bool terminal() {
        if (!parent_ || loop_->inGate()) return false;
        Work w{Action::Terminal};
        return gate_->runAction(work,&w) == kIOReturnSuccess && w.ack &&
               parent_->acknowledgePowerChange(this) == kIOReturnSuccess;
    }
    bool unlisten() {
        // Deregistration synchronizes PM callouts; a held workloop gate
        // here would deadlock outstanding calls that need that gate.
        if (!parent_ || loop_->inGate() || !run(Action::Close)) return false;
        if (listening_) (void)parent_->deRegisterInterestedDriver(this);
        listening_ = false;
        if (loop_->removeEventSource(gate_) != kIOReturnSuccess) return false;
        binding_ = nullptr;
        OSSafeReleaseNULL(parent_);
        OSSafeReleaseNULL(gate_);
        OSSafeReleaseNULL(loop_);
        return true;
    }
private:
    bool run(Action a) {
        Work w{a};
        return gate_ && gate_->runAction(work,&w) == kIOReturnSuccess;
    }
    static IOReturn work(OSObject *o, void *arg, void *,void *,void *) {
        auto &s = *static_cast<PLJ110PPSPowerInterest *>(o);
        auto &w = *static_cast<Work *>(arg);
        if (s.closing_) return w.action == Action::Close ? kIOReturnSuccess : kIOReturnNotReady;
        switch (w.action) {
            case Action::Sleep:
                s.sawPM_ = true;
                if (s.binding_->sleep()) { s.awaiting_ = false; return kIOReturnSuccess; }
                s.awaiting_ = true;
                return kIOReturnNotReady;
            case Action::DidSleep:
                s.sawPM_ = true;
                if (s.awaiting_) { s.awaiting_ = false; s.missed_ = true; }
                return kIOReturnSuccess;
            case Action::InitialWake:
                // Registration's initial state may already have been
                // superseded by a concurrent native PM notification.
                if (s.sawPM_) return kIOReturnNotReady;
                [[fallthrough]];
            case Action::Wake:
                s.sawPM_ = true;
                if (s.awaiting_ || s.missed_) return kIOReturnNotReady;
                return s.binding_->awake() ? kIOReturnSuccess : kIOReturnNotReady;
            case Action::Terminal:
                if (!s.awaiting_ || s.missed_ || !s.binding_->sleep()) return kIOReturnNotReady;
                s.awaiting_ = false;
                w.ack = true;
                return kIOReturnSuccess;
            case Action::Close:
                if (s.awaiting_ || !s.binding_->sleep()) return kIOReturnNotReady;
                s.closing_ = true;
                return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
    IOService *parent_ = nullptr;
    IOWorkLoop *loop_ = nullptr;
    IOCommandGate *gate_ = nullptr;
    PLJ110PPSNativeBinding *binding_ = nullptr;
    unsigned limit_ = 0;
    bool used_ = false, listening_ = false, sawPM_ = false;
    bool awaiting_ = false, missed_ = false, closing_ = false;
};
OSDefineMetaClassAndStructors(PLJ110PPSPowerInterest, IOService)
