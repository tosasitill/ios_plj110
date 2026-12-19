// IOKit test double has no device. Run production queue/worker against
// the live PMIF transport fixture, replacing only scheduler/clock primitives
// and the separately tested vendor leaf.
#define OSTypeAlloc(T) new T
#define OSDeclareDefaultStructors(T)
#define OSDefineMetaClassAndStructors(T, Base)
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
struct OSObject {
    virtual ~OSObject() = default;
    virtual bool init() { return true; }
    virtual void release() { delete this; }
};
static uint64_t batteryNowNS() { return bus.now * 1000000ULL; }
static constexpr int kIOReturnSuccess = 0;
struct IOTimerEventSource {
    using Action = void (*)(OSObject *, IOTimerEventSource *);
    OSObject *o;
    Action a;
    unsigned delay = 0;
    bool fail = false;
    static IOTimerEventSource *current;
    static IOTimerEventSource *timerEventSource(OSObject *o, Action a) {
        assert(!current);
        return current = new IOTimerEventSource{o,a};
    }
    void cancelTimeout() { delay = 0; }
    int setTimeoutMS(uint32_t ms) { if (fail) return -1; delay = ms; return 0; }
    void release() { current = nullptr; delete this; }
    void fire() { bus.now += delay; delay = 0; a(o,this); }
};
IOTimerEventSource *IOTimerEventSource::current;
struct IOEventSource {
    OSObject *owner = nullptr;
    bool enabled = true;
    unsigned pending = 0;
    static IOEventSource *current;
    virtual ~IOEventSource() = default;
    bool init(OSObject *o) { assert(!current); owner = o; current = this; return true; }
    void release() { current = nullptr; delete this; }
    void signalWorkAvailable() { ++pending; }
    void fire() {
        assert(pending);
        for (unsigned i=0;i<4;++i) {
            pending = 0;
            if (!checkForWork()) return;
        }
        assert(false && "unbounded workloop re-signal");
    }
    virtual bool checkForWork() = 0;
};
IOEventSource *IOEventSource::current;
struct IOWorkLoop {
    bool gated = true, failRemove = false;
    unsigned refs = 1, n = 0;
    bool inGate() { return gated; }
    template<class T> int addEventSource(T *) { ++n; return 0; }
    template<class T> int removeEventSource(T *) {
        if (failRemove) return -1;
        assert(n); --n; return 0;
    }
    void retain() { ++refs; }
    void release() { --refs; }
};
// The real SC8547D leaf has an independent full transport and IRQ suite.
class PLJ110SC8547DOwner {
public:
    struct Key { PLJ110ChargePortMode mode; };
    struct Notice {};
    struct Edge {};
    Key key() { return {PLJ110ChargePortMode::UFCS}; }
    bool capture(const void *, Key, const PLJ110MT6993EINT::Shot &, const Edge &, Notice &) { return false; }
    bool service(const Notice &, uint64_t) { return false; }
    void service(uint64_t) {}
    void cancel(Key, uint64_t) {}
    uint64_t nextDeadlineMS() const { return 0; }
};
#include "PLJ110ChargeWorker.inc"

static void slot() {
    struct Edge { unsigned ticket; };
    PLJ110ChargeIRQSlot<Edge> q;
    Edge out = {};
    assert(!q.queue([](Edge &) { assert(false); return true; }) && !q.failed());
    assert(q.open());
    assert(q.queue([&](Edge &e) {
        assert(q.publishing() && !q.take(out) && !q.closeFenced());
        e.ticket = 17; return true;
    }));
    assert(q.take(out) && out.ticket == 17);
    assert(!q.take(out) && !q.queue([](Edge &) { assert(false); return true; }));
    assert(q.failed() && q.retire() && q.closeFenced());
    assert(q.open() && !q.failed() && !q.take(out));
    assert(!q.queue([](Edge &) { return false; }) && q.failed() && q.closeFenced());
}
static void worker() {
    slot();
    for (unsigned fault = 0; fault < 5; ++fault) {
        const bool native = fault == 0 || fault == 2;
        Fixture f(false,native);
        PLJ110SC8547DOwner v;
        PLJ110ChargeWorker w;
        IOWorkLoop l;
        struct Gate { Fixture &f; bool ready = true, park = true; unsigned visits = 0; };
        Gate g{f};
        PLJ110ChargeWorker::Board b = {&g,
            [](void *p) {
                auto &s = *static_cast<Gate *>(p);
                if (s.park && s.f.nativePath) s.f.nativePark();
                return s.park;
            },
            [](void *p) { return static_cast<Gate *>(p)->ready; },
            [](void *p, const PLJ110MT6993EINT::Shot &s, PLJ110ChargePortMode m) {
                auto &g = *static_cast<Gate *>(p);
                assert(m == PLJ110ChargePortMode::PD);
                ++g.visits;
                return g.f.nativePath ? g.f.nativeBoard.rearm(s) : g.f.softDomain.rearm(&g.f,s);
            }};
        assert(!w.bind(&l,f.port,nullptr,nullptr,b));
        assert(w.bind(&l,f.port,&f.parent, fault ? &v : nullptr,b) && f.port.usbPriority() && l.refs == 2 && l.n == 2);
        g.ready = false;
        assert(!w.resume());
        g.ready = true;
        assert(w.resume() && f.port.usbPriority());
        f.port.setUsbPriority(false);
        auto *irq = IOEventSource::current;
        auto *timer = IOTimerEventSource::current;
        f.worker = &w;
        f.delegate = [](Fixture &f) {
            return static_cast<PLJ110ChargeWorker *>(f.worker)->queuePD(&f,f.session,f.active,
                                                                   bus.now,bus.now+5);
        };
        assert(f.start() == R::Pending);
        // IOKit event uses the one-shot descriptor, not the event count.
        const uint8_t frame[] = {11, 0, 0xa1, 0x21, 0x32, 0x90, 0x01, 0, 0x0a, 0x21, 0x76, 0xc0};
        ++bus.now;
        memcpy(bus.pmic+0x430,frame,sizeof(frame));
        bus.pmic[0x8a] = 1; bus.pmic[0x410] = 4; f.regs[2][0] = 1u << 28;
        assert((native ? f.nativeIRQ() : f.softDomain.dispatch(&f,17,446)) && irq->pending == 1);
        assert(!bus.triggers && f.domain.lineMatches(17,61,f.active.serial()));
        if (fault == 1) {
            assert(!w.queuePD(&f,f.session,f.active,bus.now,bus.now+5) && irq->pending == 2);
        }
        if (fault == 2) f.allowRearm = false;
        if (fault == 3) timer->fail = true;
        irq->fire();
        assert(bus.triggers == (fault == 1 ? 0u : 1u));
        assert(g.visits == (fault == 1 ? 0u : 1u));
        if (fault == 1 || fault == 2 || fault == 3)
            assert(!f.port.busy() && f.port.usbPriority() && !timer->delay);
        if (fault == 0) {
            assert(timer->delay == 7 && f.port.busy() && !f.port.usbPriority());
            const uint8_t accept[] = {3,0,0xa3,3}, ready[] = {3,0,0xa6,5};
            for (unsigned i = 0; i < 2; ++i) {
                ++bus.now;
                memcpy(bus.pmic+0x430,i ? ready : accept,sizeof(ready));
                bus.pmic[0x410] |= i ? 4 : 0x44;
                assert(f.nativeIRQ()); irq->fire();
            }
            assert(g.visits == 3 && NativeIRQRegisters::writes == 9);
            assert(published.mode == PLJ110ChargePortMode::PPS && published.valid(bus.now));
            assert(published.microwatts() == 1767900 && bus.triggers == 1);
        }
        if (fault == 4) {
            assert(timer->delay == 7 && f.port.busy() && !f.port.usbPriority());
            timer->fire(); // dropped TX physically, deadline stops safe
            assert(!f.port.busy() && f.stops == 1 && !timer->delay);
        }
        if (fault == 4) {
            l.failRemove = true;
            assert(!w.unbind() && l.n == 2 && l.refs == 2);
            l.failRemove = false;
        }
        assert(w.unbind() && !l.n && l.refs == 1 && !IOEventSource::current);
    }
}
#include "test_pps_native_binding.inc"
#undef OSSafeReleaseNULL
#undef OSDefineMetaClassAndStructors
#undef OSDeclareDefaultStructors
#undef OSTypeAlloc
