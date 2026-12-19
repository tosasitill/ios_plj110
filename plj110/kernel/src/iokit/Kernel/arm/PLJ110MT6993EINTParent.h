#ifndef PLJ110_MT6993_EINT_PARENT_H
#define PLJ110_MT6993_EINT_PARENT_H

#include "PLJ110MT6993EINT.h"
#include "PLJ110MT6993GICLease.h"

// A real EINT register backend for an existing qualified shared owner.
// No default mapping, GIC initialization, OSService matching, hostile IRQ
// filtering or registration of a leaf as owner of the entire shared SPI.
template<class MMIO>
class PLJ110MT6993EINTParent {
public:
    using E = PLJ110MT6993EINT;
    using Hook = PLJ110MT6993GICLease;
    struct Resources {
        unsigned gicBase, gicBytes;
        const volatile uint32_t *gic;
        uint64_t cpuAffinity; // obtained by the owner, not an affinity to program
        E::Bank banks[PLJ110_EINT_BANKS];
    };
    struct Owner {
        void *context;
        // Under the provider's real controller serialization. Must pin
        // PM, GIC and all bank mappings, and own ALL GPIO sibling consumers.
        bool (*held)(void *, uint32_t generation);
        // Nonblocking hard-half serialization (must not wait on a stopped
        // CPU). For a declared pin, deliver can take and queue its Shot;
        // forward all others to the corresponding native consumer.
        bool (*enterIRQ)(void *, uint32_t generation);
        void (*leaveIRQ)(void *, uint32_t generation);
        bool (*deliver)(void *, const E::Event &);
        // Independently confirm actual consumer for each currently enabled
        // or pending child; pinning must also prevent unowned late unmask.
        bool (*covers)(void *, unsigned gpio, unsigned bank, unsigned local);
        // In the controller lock, certify lease, fixed trigger, and PM.
        // Rearm additionally requires matched successful completion.
        bool (*allow)(void *, const E::Command &);
        // Must park the provider's physical source on uncertain hard-half
        // completion. No sleeping, unbounded retry or forwarding stale data.
        void (*faultIRQ)(void *, uint32_t generation);
        // Physical source parked and drained: no IRQ or owner worker can
        // still access mappings or prepared work/receipts.
        bool (*fenced)(void *, uint32_t generation);
    };

    PLJ110MT6993EINTParent() = default;
    PLJ110MT6993EINTParent(const PLJ110MT6993EINTParent &) = delete;
    PLJ110MT6993EINTParent &operator=(const PLJ110MT6993EINTParent &) = delete;

    bool bind(Hook &hook, Owner o, uint32_t generation, const Resources &r) {
        if (hook_ || !generation || !o.context || !o.held || !o.enterIRQ ||
            !o.leaveIRQ || !o.deliver || !o.covers || !o.allow || !o.fenced || !o.faultIRQ ||
            !o.held(o.context,generation) || !o.fenced(o.context,generation) ||
            r.gicBase != 0x06800000 || r.gicBytes != 0x40000 || !r.gic ||
            (reinterpret_cast<uintptr_t>(r.gic) & 7) || (r.cpuAffinity & ~AffinityMask))
            return false;
        r_ = r;
        if (!gicParked()) return false;
        o_ = o; generation_ = generation;
        __atomic_store_n(&faulted_,0u,__ATOMIC_RELEASE);
        const E::Parent p = {this, held, deliver, fenced, issue};
        if (!domain_.bind(p, generation, r_.banks)) return false;
        const bool covered = domain_.checkConsumers(this,generation,[&](unsigned gpio,
                unsigned bank,unsigned local) { return o.covers(o.context,gpio,bank,local); });
        if (!covered || !gicParked() || !hook.publish({this, irq}, generation)) {
            // If a fence was unexpectedly withdrawn mid-attach, retain
            // resources for an independent unbind retry.
            unpublished_ = true;
            if (!domain_.stop(this,generation)) hook_ = &hook;
            return false;
        }
        unpublished_ = false;
        hook_ = &hook;
        return true;
    }
    bool stop() {
        if (!hook_ || !o_.held(o_.context,generation_) ||
            !gicParked() || !o_.fenced(o_.context,generation_)) return false;
        if (!unpublished_ && !hook_->withdraw(this,generation_)) return false;
        if (!domain_.stop(this,generation_)) return false;
        if (!unpublished_ && !hook_->release(this,generation_)) return false;
        hook_ = nullptr;
        return true;
    }
    // Parent serialization required; the class deliberately cannot enable
    // the GIC SPI. Driver owns the interrupt gate before bind/stop.
    bool take(const E::Event &e, unsigned type, E::Shot &n) {
        return domain_.take(this,e,type,n);
    }
    bool rearm(const E::Shot &n) {
        return healthy() && domain_.rearm(this,n);
    }
    const E &domain() const { return domain_; }
    bool retainsOwner() const { return hook_ != nullptr; }

private:
    static constexpr uint64_t AffinityMask = 0xff00ffffffULL;
    static constexpr unsigned IntID = Hook::IntID, Index = IntID/32, Bit = 1u << (IntID % 32);
    static constexpr unsigned Enabled = 0x100, Pending = 0x200, Active = 0x300;
    unsigned gic(unsigned offset) const { return MMIO::read32(r_.gic,offset); }
    bool gicRoute() const {
        // PLJ110 Non-secure GICD view: ARE_NS and Group 1 Enable. Do not
        // infer access/ownership from IGROUPR (RAZ in observed NS view).
        const uint32_t ctl = gic(0);
        return (ctl & 0x12) == 0x12 && !(ctl & (1u<<31)) &&
            ((gic(4) & 31u)+1)*32 > IntID &&
            !(gic(0xc00+(IntID/16)*4) & (2u << ((IntID%16)*2))) &&
            MMIO::read64(r_.gic,0x6000+8*IntID) == r_.cpuAffinity;
    }
    bool gicParked() const {
        return gicRoute() && !((gic(Enabled+4*Index) | gic(Pending+4*Index) |
                               gic(Active+4*Index)) & Bit);
    }
    bool healthy() const { return !__atomic_load_n(&faulted_, __ATOMIC_ACQUIRE); }
    static PLJ110MT6993EINTParent &self(void *v) { return *static_cast<PLJ110MT6993EINTParent *>(v); }
    static bool held(void *v, uint64_t gen) {
        auto &p = self(v);
        return gen == p.generation_ && p.healthy() && p.o_.held(p.o_.context,p.generation_);
    }
    static bool fenced(void *v, uint64_t gen) {
        auto &p = self(v);
        return gen == p.generation_ && p.o_.fenced(p.o_.context,p.generation_);
    }
    static bool deliver(void *v, const E::Event &e) {
        auto &p = self(v);
        return p.o_.deliver(p.o_.context,e);
    }
    static bool issue(void *v, const E::Command &c) {
        auto &p = self(v);
        const auto &e = c.event;
        if (!held(v,e.generation) || e.bank >= PLJ110_EINT_BANKS ||
            e.local >= plj110_eint_count(e.bank) || c.bit != e.bit() || !c.serial ||
            c.op > E::Operation::Rearm) return false;
        // mtk-eint.c MASK_SET, ACK and MASK_CLR, at exactly this port and bit.
        // The shared parent's authorization is not implied by the topology.
        const unsigned base = c.op == E::Operation::Mask ? 0x0c0 :
                              c.op == E::Operation::Ack ? 0x040 : 0x100;
        if (c.byteOffset != base+4*(e.local/32) || !p.o_.allow(p.o_.context,c) ||
            !held(v,e.generation)) return false;
        MMIO::writeOne(p.r_.banks[e.bank].mapping,c.byteOffset,c.bit);
        return held(v,e.generation);
    }
    static void irq(void *v) {
        auto &p = self(v);
        const bool entered = p.o_.enterIRQ(p.o_.context,p.generation_);
        const bool ok = entered && held(v,p.generation_) && p.gicRoute() &&
            (MMIO::affinity() & AffinityMask) == p.r_.cpuAffinity &&
            (p.gic(Enabled+4*Index) & Bit) && (p.gic(Active+4*Index) & Bit) &&
            p.domain_.dispatch(&p,p.generation_,IntID);
        if (!ok) {
            __atomic_store_n(&p.faulted_, 1u, __ATOMIC_RELEASE);
            p.domain_.revoke(&p,p.generation_);
            p.o_.faultIRQ(p.o_.context,p.generation_);
        }
        if (entered) p.o_.leaveIRQ(p.o_.context,p.generation_);
    }
    Hook *hook_ = nullptr;
    Owner o_ = {};
    Resources r_ = {};
    uint32_t generation_ = 0;
    unsigned faulted_ = 0;
    bool unpublished_ = false;
    E domain_;
};

#endif
