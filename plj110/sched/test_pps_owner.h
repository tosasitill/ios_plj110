// Memory-only owner. Synthetic 5V / 500mA fixtures, compressed fake clock.
// No USB, PMIF or device access.
#ifndef TEST_PPS_OWNER_H
#define TEST_PPS_OWNER_H
#include "PLJ110PPSPolicy.h"
#include <cassert>

struct FakePD {
    using Policy = PLJ110PPSPolicy;
    using PD = Policy::PD;
    using R = Policy::Result;
    using A = Policy::Action;
    using S = Policy::Submit;
    using End = Policy::End;
    PLJ110ChargePortLease &port;
    uint64_t now = 1, epoch = 1, sequence = 0, ticket = 0;
    Policy::Grant grant = {1, 2, 1000, 5000, 500, 5000, 500, 500, 40, 60, true, true, true};
    PD::Capability caps[3] = {
        {PD::Fixed, 5000, 5000, 500}, {PD::PPS, 3300, 5900, 500},
        {PD::Unknown, 0, 0, 0}
    };
    unsigned claims = 0, sends = 0, quiesces = 0, checks = 0;
    bool acceptClaim = true, validGrant = true, validProof = true;
    bool quiet = true, reenter = false, preempt = false;
    bool deadlineExpired = false, staleReadback = false;
    unsigned badFence = 0, delayed = 0;
    S ppsResult = S::Queued, fixedResult = S::Queued;
    End reason = End::Cancel;
    Policy::Request last = {};
    Policy policy;
    explicit FakePD(PLJ110ChargePortLease &p) : port(p), policy(port, ops()) {}

    Policy::Owner ops() {
        return {this,
            [](void *ptr) { return static_cast<FakePD *>(ptr)->now; },
            [](void *ptr, uint64_t e, uint64_t t) {
                auto &f = *static_cast<FakePD *>(ptr);
                ++f.claims;
                assert(f.port.owns(PLJ110ChargePortMode::PD, e, t));
                f.ticket = t;
                return f.acceptClaim;
            },
            [](void *ptr, uint64_t e, uint64_t t, Policy::Grant &g) {
                auto &f = *static_cast<FakePD *>(ptr);
                assert(f.port.owns(PLJ110ChargePortMode::PD, e, t));
                g = f.grant;
                if (f.delayed == 1) f.now = g.expires;
                return f.validGrant;
            },
            [](void *ptr, const Policy::Request &r, uint64_t &deadline) {
                auto &f = *static_cast<FakePD *>(ptr);
                assert(f.port.owns(PLJ110ChargePortMode::PD, r.epoch, r.ticket));
                assert(!f.port.usbPriority() && r.mv <= f.grant.ceilingMV &&
                       r.ma <= f.grant.ceilingMA && f.grant.protectedPath);
                assert(r.ticket == f.ticket && r.transaction && r.epoch == f.epoch);
                ++f.sends;
                f.last = r;
                deadline = f.now + (f.deadlineExpired ? 0 : 10);
                if (f.reenter) assert(f.policy.tick(f.now) == R::Reentered);
                if (f.preempt) f.port.setUsbPriority(true);
                if (f.delayed == 2) f.now = deadline;
                return r.action == A::Fixed ? f.fixedResult : f.ppsResult;
            },
            [](void *ptr, uint64_t e, uint64_t t, PD::Readback &rb) {
                auto &f = *static_cast<FakePD *>(ptr);
                assert(f.port.owns(PLJ110ChargePortMode::PD, e, t));
                ++f.checks;
                rb = {e, f.now, f.staleReadback ? f.now : 1000,
                      f.last.transaction, f.last.position, f.last.mv, f.last.ma,
                      f.last.action == A::Fixed ? PD::Fixed : PD::PPS,
                      true, f.validProof};
                if (f.delayed == 3) f.now = rb.expires;
                return true;
            },
            [](void *ptr, uint64_t e, uint64_t t, End reason, Policy::Fence &receipt) {
                auto &f = *static_cast<FakePD *>(ptr);
                assert(f.port.owns(PLJ110ChargePortMode::PD, e, t));
                ++f.quiesces;
                f.reason = reason;
                receipt = {e, t, f.now, f.now + 10, true};
                switch (f.badFence) {
                    case 1: ++receipt.epoch; break;
                    case 2: ++receipt.ticket; break;
                    case 3: --receipt.observed; break;
                    case 4: ++receipt.observed; break;
                    case 5: receipt.expires = f.now; break;
                    case 6: receipt.quiescent = false; break;
                    case 7: assert(f.policy.stop() == R::Reentered); break;
                }
                return f.quiet;
            }};
    }
    PD::Message message(PD::Event type) {
        ++now;
        return {type, epoch, ++sequence, now, 1000, last.transaction,
                last.position, last.mv, last.ma};
    }
    R send(PD::Event type) {
        const auto m = message(type);
        return policy.receive(this, now, m);
    }
    R attach() { sequence = 0; return send(PD::AttachSink); }
    R offer(unsigned count = 2) {
        const auto m = message(PD::SourceCaps);
        return policy.receive(this, now, m, caps, count);
    }
    R tick(uint64_t at) { now = at; return policy.tick(now); }
    void start() {
        assert(attach() == R::Pending);
        assert(offer() == R::Pending);
        assert(last.action == A::StartPPS && last.position == 2 &&
               last.mv == grant.ppsMV && last.ma == grant.ppsMA);
    }
    R complete() {
        assert(send(PD::RequestSent) == R::Pending);
        assert(send(PD::Accepted) == R::Pending);
        return send(PD::PowerReady);
    }
};
#endif
