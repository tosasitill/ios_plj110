// Host substitutes for XNU objects and physical MMIO only. The production
// binding, native GIC/EINT template, PPS/worker classes and PM state machine
// are unchanged here. Nothing in this file is in the kernel overlay.
#include <new>
using IOReturn = int;
using IOPMPowerFlags = unsigned;
static constexpr IOReturn kIOPMAckImplied=0, kIOReturnNotReady=-1, kIOReturnUnsupported=-2;
static constexpr IOPMPowerFlags kIOPMPowerOn=2;
struct IOService : OSObject {
    unsigned refs = 1, acks = 0;
    IOService *interested = nullptr;
    IOPMPowerFlags state = kIOPMPowerOn;
    bool concurrentSleep = false;
    void retain() { ++refs; }
    void release() override { --refs; }
    IOPMPowerFlags registerInterestedDriver(IOService *d) {
        assert(!interested); interested=d;
        if (concurrentSleep) assert(d->powerStateWillChangeTo(0,0,this)==0);
        return state;
    }
    IOReturn deRegisterInterestedDriver(IOService *d) { assert(interested==d); interested=nullptr; return 0; }
    IOReturn acknowledgePowerChange(IOService *d) { assert(interested==d); ++acks; return 0; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) { return 0; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) { return 0; }
};
class IOCommandGate {
    using Action = IOReturn (*)(OSObject *,void *,void *,void *,void *);
    OSObject *owner;
public:
    static IOWorkLoop *loop;
    explicit IOCommandGate(OSObject *o): owner(o) {}
    static IOCommandGate *commandGate(OSObject *o) { return new IOCommandGate(o); }
    void release() { delete this; }
    IOReturn runAction(Action a,void *v) {
        const bool was = loop->gated;
        loop->gated = true;
        const int r = a(owner,v,nullptr,nullptr,nullptr);
        loop->gated = was;
        return r;
    }
};
IOWorkLoop *IOCommandGate::loop;
class PLJ110BatteryChargePort : public PLJ110ChargePortLease {
public: PLJ110BatteryChargePort() : PLJ110ChargePortLease(report) {}
};
class PLJ110MT6993NativeEINT {
public:
    using Parent = NativeEINT;
    static Fixture *f;
    static PLJ110MT6993GICLease *hook;
    Parent &parent() { return p_; }
    bool bind(Parent::Owner o, uint32_t gen, uint64_t aff) {
        Fixture &b = *f;
        assert(!hook);
        NativeEINT::Resources r = {0x6800000,0x40000,b.gic,aff,{}};
        b.gic[0] = 0x12; b.gic[1] = 14;
        for (unsigned i=0;i<PLJ110_EINT_BANKS;++i) {
            r.banks[i] = b.banks[i];
            for (unsigned j=0;j<3;++j) b.regs[i][0x80/4+j]=~0u;
        }
        const bool ok = p_.bind(hook_,o,gen,r);
        if (ok) { b.externalDomain = &p_.domain(); hook = &hook_; }
        return ok;
    }
private:
    PLJ110MT6993GICLease hook_;
    Parent p_;
};
Fixture *PLJ110MT6993NativeEINT::f;
PLJ110MT6993GICLease *PLJ110MT6993NativeEINT::hook;
#include "PLJ110PPSNativeBinding.inc"

static void nativeBinding() {
    using B = PLJ110PPSNativeBinding;
    for (unsigned problem=0;problem<=6;++problem) {
        Fixture f;
        IOWorkLoop loop;
        B p;
        IOService provider, stranger;
        PLJ110PPSPowerInterest interest;
        PLJ110MT6993NativeEINT::f=&f;
        IOCommandGate::loop=&loop;
        struct State {
            Fixture &f;
            bool ready = true, parked = true, canArm = true, latch = true;
            unsigned claims = 0, arms = 0, siblings = 0, faults = 0;
        } s{f};
        const B::Board b = {
            &s, &loop, &provider,
            {&s,
              [](void *,uint32_t gen) { return gen==17; },
              [](void *,uint32_t gen) { return gen==17; },
              [](void *,uint32_t) {},
              [](void *v,const PLJ110MT6993EINT::Event &) { ++static_cast<State *>(v)->siblings; return true; },
              [](void *,unsigned gpio,unsigned bank,unsigned local) {
                  return gpio==61 && bank==2 && local==28;
              },
              [](void *v,const PLJ110MT6993EINT::Command &c) {
                  return c.event.gpio==61 && !static_cast<State *>(v)->parked;
              },
              [](void *v,uint32_t) {
                  auto &x = *static_cast<State *>(v); ++x.faults; x.f.nativePark();
              },
              [](void *v,uint32_t) { return static_cast<State *>(v)->f.fenced; }},
            f.owner(),
            [](void *v) { auto &s = *static_cast<State *>(v); s.parked = true; return true; },
            [](void *v,uint64_t,uint64_t &a,uint64_t &e) {
                auto &s = *static_cast<State *>(v); assert(s.parked);
                ++s.claims; a=bus.now; e=a+18; return true;
            },
            [](void *v,B::Key k) {
                auto &s = *static_cast<State *>(v);
                ++s.arms; assert(k.ticket && k.ticket==s.f.session.ticket);
                if (!s.canArm) return false;
                s.parked=false; s.f.regs[2][0x80/4] &= ~(1u<<28);
                return true;
            },
            [](void *v,const PLJ110MT6993EINT::Shot &shot,B::Key k,uint64_t &a,uint64_t &e) {
                auto &s = *static_cast<State *>(v);
                assert(shot.event().gpio==61 && k.ticket==s.f.session.ticket && !bus.lock);
                a=bus.now; e=a+6; return s.latch;
            },
            [](void *v) { return static_cast<State *>(v)->ready; },
            [](void *v) { static_cast<State *>(v)->f.nativePark(); return true; }
        };
        auto native = b; native.pmic.domain = nullptr; native.pmic.generation=0;
        assert(p.bind(b,17,0)==B::Bound::Absent); // no caller-supplied synthetic domain
        if (problem==1) {
            s.ready=false;
            assert(p.bind(native,17,0)==B::Bound::Absent && !PLJ110MT6993NativeEINT::hook);
            continue;
        }
        assert(p.bind(native,17,0)==B::Bound::Parked && loop.n==2);
        assert(!p.connected(1) && !s.arms && !bus.commands);
        if (problem==2) provider.state=0;
        if (problem==6) provider.concurrentSleep=true;
        loop.gated=false;
        assert(!interest.listen(&stranger,&loop,p,25000) && loop.n==2);
        assert(interest.listen(&provider,&loop,p,25000) && loop.n==3);
        assert(interest.powerStateWillChangeTo(0,0,&stranger)==0);
        loop.gated=true;
        p.usbPriority(false);
        if (problem==2 || problem==6) {
            assert(!p.connected(1));
            loop.gated=false;
            assert(interest.powerStateDidChangeTo(kIOPMPowerOn,1,&provider)==0);
            loop.gated=true;
            p.usbPriority(false);
        }
        s.canArm=problem!=3;
        assert(p.connected(1)==s.canArm && s.claims==1 && s.arms==1);
        if (s.canArm) {
            const uint8_t buf[]={11,0,0xa1,0x21,0x32,0x90,0x01,0,0x0a,0x21,0x76,0xc0};
            memcpy(bus.pmic+0x430,buf,sizeof(buf));
            ++bus.now;
            bus.pmic[0x8a]=1; bus.pmic[0x410]=4;
            f.gic[0x100/4+13]=f.gic[0x300/4+13]=1u<<30;
            f.regs[2][0]=1u<<28;
            s.latch=problem!=4;
            assert(PLJ110MT6993NativeEINT::hook->handle(446));
            f.gic[0x300/4+13]=0;
            assert(!bus.triggers);
            auto *irq = IOEventSource::current;
            if (s.latch) { irq->fire(); assert(bus.triggers==1 && !s.faults); }
            else assert(s.faults==1 && !bus.triggers);
        } else assert(!bus.triggers && s.parked);
        loop.gated=false;
        if (problem!=3) {
            f.fenced=false;
            assert(interest.powerStateWillChangeTo(0,0,&provider)==25000);
            assert(!interest.terminal() && !provider.acks);
            if (problem==5)
                assert(interest.powerStateDidChangeTo(0,0,&provider)==0);
            f.fenced=true;
            assert(interest.terminal()==(problem!=5) && provider.acks==(problem==5?0u:1u));
            assert(!interest.terminal());
            assert(interest.powerStateDidChangeTo(kIOPMPowerOn,1,&provider)==0);
            loop.gated=true;
            p.usbPriority(false);
            assert(!p.connected(1)); // a parked generation isn't an attachment
            loop.gated=false;
        }
        assert(interest.unlisten() && !provider.interested && provider.refs==1 && loop.n==2);
        loop.gated=true;
        assert(p.unbind() && !loop.n && loop.refs==1);
        assert(!PLJ110MT6993NativeEINT::hook->handle(446));
        PLJ110MT6993NativeEINT::hook=nullptr;
    }
}
