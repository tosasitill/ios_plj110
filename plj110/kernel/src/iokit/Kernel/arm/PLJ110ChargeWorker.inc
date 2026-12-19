/* Compile after the PLJ110 charge leaves. This software event source
 * cannot reserve or program an INTID. Its IRQ producer is the qualified
 * shared provider after take(); no leaf may register the physical SPI. */
#if defined(KERNEL)
#include <IOKit/IOEventSource.h>
#endif
#include "PLJ110ChargeIRQSlot.h"

// Native IOInterruptEventSource uses a plain producerCount increment. Here
// an IRQ and a policy notification can race, and the typed slot carries the
// meaning. Use a coalesced atomic wake bit rather than sharing that counter.
class PLJ110ChargeSignal : public IOEventSource {
    OSDeclareDefaultStructors(PLJ110ChargeSignal);
public:
    using Fire = void (*)(OSObject *);
    bool configure(OSObject *o, Fire f) {
        if (!f || !IOEventSource::init(o)) return false;
        fire_ = f;
        return true;
    }
    void notify() {
        __atomic_store_n(&pending_, 1u, __ATOMIC_RELEASE);
        signalWorkAvailable();
    }
    bool checkForWork() override {
        if (enabled && __atomic_exchange_n(&pending_, 0u, __ATOMIC_ACQ_REL)) fire_(owner);
        return enabled && __atomic_load_n(&pending_, __ATOMIC_ACQUIRE) != 0;
    }
private:
    Fire fire_ = nullptr;
    unsigned pending_ = 0;
};
OSDefineMetaClassAndStructors(PLJ110ChargeSignal, IOEventSource)

class PLJ110ChargeWorker : public OSObject {
    OSDeclareDefaultStructors(PLJ110ChargeWorker);
    using E = PLJ110MT6993EINT;
    using Port = PLJ110ChargePortLease;
    using PD = PLJ110MT6379PMIF;
    using Vendor = PLJ110SC8547DOwner;
    using Mode = PLJ110ChargePortMode;
    struct Item {
        Mode mode;
        E::Shot shot;
        PD::Notice pd;
        Vendor::Notice vendor;
    };
public:
    struct Board {
        void *context;
        // Success means the actual shared owner masked the relevant leaves,
        // halted queued root deliveries and synchronized all ISR callers.
        bool (*park)(void *);
        // Qualify the parent, routes and PM state after park, no negotiation.
        // Must keep children masked until client attach/begin succeeds.
        bool (*ready)(void *);
        // In the controller lock, verify the same shot, child/sibling
        // receipt, replay/line state and deadline before EINT::rearm().
        bool (*rearm)(void *, const E::Shot &, Mode);
    };
    // PPS can qualify independently while the proprietary native provider
    // is unavailable; never install an untrusted pretend vendor owner.
    bool init() override { return OSObject::init(); }
    bool bind(IOWorkLoop *loop, Port &port, PD *pd, Vendor *vendor, const Board &board) {
        if (loop_ || !loop || !loop->inGate() || (!pd && !vendor) || !board.context || !board.park ||
            !board.ready || !board.rearm || !board.park(board.context) || port.busy())
            return false;
        irq_ = OSTypeAlloc(PLJ110ChargeSignal);
        if (!irq_ || !irq_->configure(this, onIRQ)) {
            OSSafeReleaseNULL(irq_);
            return false;
        }
        timer_ = IOTimerEventSource::timerEventSource(this, onTimer);
        if (!irq_ || !timer_ || loop->addEventSource(irq_) != kIOReturnSuccess) {
            OSSafeReleaseNULL(irq_); OSSafeReleaseNULL(timer_);
            return false;
        }
        if (loop->addEventSource(timer_) != kIOReturnSuccess) {
            loop->removeEventSource(irq_);
            OSSafeReleaseNULL(irq_); OSSafeReleaseNULL(timer_);
            return false;
        }
        loop_ = loop; loop_->retain();
        board_ = board;
        port_ = &port;
        pd_ = pd;
        vendor_ = vendor;
        port_->suspend();
        parked_ = true;
        irqAdded_ = timerAdded_ = true;
        return true; // parked until explicitly resumed, USB still unknown
    }
    // Called by the qualified shared EINT provider in deliver(), from within
    // the actual take() window. No locks, I2C/PMIF, allocation or clock read.
    bool queuePD(const void *parent, PD::Key key, const E::Shot &shot,
                 uint64_t observed, uint64_t expires) {
        const bool ok = slot_.queue([&](Item &i) {
            i = {};
            i.mode = Mode::PD; i.shot = shot;
            return pd_ && pd_->capture(parent, key, shot, observed, expires, i.pd);
        });
        signal(); // include failure: park and drain rather than lose an edge
        return ok;
    }
    bool queueVendor(const void *parent, Vendor::Key key, const E::Shot &shot,
                     const Vendor::Edge &edge) {
        const bool ok = slot_.queue([&](Item &i) {
            i = {};
            i.mode = key.mode; i.shot = shot;
            return vendor_ && vendor_->capture(parent, key, shot, edge, i.vendor);
        });
        signal();
        return ok;
    }
    // Outside the EINT IRQ path, the authenticated provider may signal a
    // sleep/USB/temperature/terminal event after updating owner state on the
    // same workloop. On attach, call this to arm the first protocol deadline.
    void wake() {
        if (loop_ && loop_->inGate()) { __atomic_store_n(&wake_, 1u, __ATOMIC_RELEASE); signal(); }
    }
    // Retain this until unbind succeeds. PM acknowledgments and unbind
    // require positive drain, not just no
    // timeout scheduled. Caller retains the object and physical providers if
    // a fence is missing; call again on the independent terminal event.
    bool suspend() {
        if (!loop_ || !loop_->inGate()) return false;
        timer_->cancelTimeout();
        port_->suspend();
        const bool parked = board_.park(board_.context) && slot_.closeFenced();
        stopAndDrain();
        parked_ = parked && !port_->busy();
        return parked_;
    }
    bool resume() {
        if (!loop_ || !loop_->inGate() || !parked_ || port_->busy() || !board_.ready(board_.context) ||
            !port_->resume()) return false;
        if (!slot_.open()) {
            port_->suspend();
            return false;
        }
        parked_ = false;
        return true;
    }
    bool unbind() {
        if (!suspend()) return false;
        if (timerAdded_) {
            if (loop_->removeEventSource(timer_) != kIOReturnSuccess) return false;
            timerAdded_ = false;
        }
        if (irqAdded_) {
            if (loop_->removeEventSource(irq_) != kIOReturnSuccess) return false;
            irqAdded_ = false;
        }
        OSSafeReleaseNULL(timer_); OSSafeReleaseNULL(irq_);
        OSSafeReleaseNULL(loop_);
        pd_ = nullptr; vendor_ = nullptr; port_ = nullptr;
        board_ = {};
        return true;
    }
private:
    static uint64_t now() { return batteryNowNS() / 1000000ULL; }
    void signal() {
        // Both sources are pinned through park and synchronization; this
        // software source has no IOService provider and cannot mask GIC.
        if (irq_) irq_->notify();
    }
    static void onIRQ(OSObject *o) {
        static_cast<PLJ110ChargeWorker *>(o)->run(false);
    }
    static void onTimer(OSObject *o, IOTimerEventSource *) { static_cast<PLJ110ChargeWorker *>(o)->run(true); }
    void stopAndDrain() {
        if (pd_) (void)pd_->cancel();
        if (vendor_) {
            vendor_->cancel(vendor_->key(), now());
            vendor_->service(now());
        }
    }
    void run(bool fromTimer) {
        if (!loop_ || !loop_->inGate()) return;
        if (slot_.failed()) { (void)suspend(); return; }
        const bool policyWake = __atomic_exchange_n(&wake_, 0u, __ATOMIC_ACQ_REL);
        Item i = {};
        const bool queued = slot_.take(i);
        if (!queued && slot_.publishing()) {
            if (policyWake) __atomic_store_n(&wake_, 1u, __ATOMIC_RELEASE);
            return; // the ISR will signal again after publishing
        }
        if (queued) {
            bool ok;
            if (i.mode == Mode::PD) {
                const auto result = pd_->service(i.pd);
                ok = result == PD::Result::Pending || result == PD::Result::Fixed ||
                     result == PD::Result::PPS;
            } else {
                ok = vendor_->service(i.vendor, now());
            }
            if (!slot_.retire() || !ok || slot_.failed() ||
                !board_.rearm(board_.context, i.shot, i.mode)) {
                slot_.fault();
                (void)suspend();
                return;
            }
        } else if (fromTimer || policyWake) {
            if (pd_) (void)pd_->tick();
            if (vendor_) vendor_->service(now());
        }
        timer_->cancelTimeout();
        if (queued && policyWake) {
            __atomic_store_n(&wake_, 1u, __ATOMIC_RELEASE);
            signal();
        }
        uint64_t at = pd_ ? pd_->nextWakeMS() : 0;
        const uint64_t v = vendor_ ? vendor_->nextDeadlineMS() : 0;
        if (v && (!at || v < at)) at = v;
        if (!at) return;
        const uint64_t t = now();
        const uint64_t delay = at > t ? at - t : 1;
        if (timer_->setTimeoutMS(delay > UINT32_MAX ? UINT32_MAX : uint32_t(delay)) != kIOReturnSuccess) {
            slot_.fault();
            (void)suspend();
        }
    }
    PLJ110ChargeIRQSlot<Item> slot_;
    unsigned wake_ = 0;
    bool parked_ = false, irqAdded_ = false, timerAdded_ = false;
    IOWorkLoop *loop_ = nullptr;
    PLJ110ChargeSignal *irq_ = nullptr;
    IOTimerEventSource *timer_ = nullptr;
    Board board_ = {};
    Port *port_ = nullptr;
    PD *pd_ = nullptr;
    Vendor *vendor_ = nullptr;
};
OSDefineMetaClassAndStructors(PLJ110ChargeWorker, OSObject)
