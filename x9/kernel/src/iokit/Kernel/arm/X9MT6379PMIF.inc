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

class X9MT6379PMIF {
public:
    using Sink = X9MT6379PDSink;
    using Key = Sink::Key;
    using Policy = Sink::Policy;
    enum class Access { Status, Receive, Acknowledge, Stage, Trigger };
    struct Owner {
        void *context;
        // clockMS and owns must also be safe under X9PMIF: no allocation,
        // sleep, nested regmap access or calls back into the protocol stack.
        uint64_t (*clockMS)(void *);
        bool (*claim)(void *, Key, Sink::Link &);
        bool (*owns)(void *, Key);
        bool (*admit)(void *, Key, Policy::Grant &);
        // Mandatory nonblocking, serialized board guard. Revalidate live
        // board, IRQ, PM state and the exact request (if present). A trigger
        // additionally needs protected cable/auth/thermal/charger/SinkTxOK
        // admission and transaction association at the point of commitment.
        bool (*permitLocked)(void *, Key, Access, const Policy::Request *);
        bool (*readback)(void *, Key, Policy::PD::Readback &);
        bool (*quiesce)(void *, Key, Policy::End, Policy::Fence &);
    };
    X9MT6379PMIF(X9ChargePortLease &port, const Owner &owner)
        : owner_(owner), sink_(port, callbacks()) {}
    X9MT6379PMIF(const X9MT6379PMIF &) = delete;
    X9MT6379PMIF &operator=(const X9MT6379PMIF &) = delete;
    Sink &sink() { return sink_; }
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
    static bool readable(unsigned addr, unsigned n) {
        return (addr == 0 && n == 1) || (n == 2 && (addr == 0x400 || addr == 0x402 ||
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
        Access access = out ? (addr >= 0x430 ? Access::Receive : Access::Status) :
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
            uint32_t data = in[0];
            if (n == 2) data |= (uint32_t)in[1] << 8;
            gw(gaugePMIF, WData, data);
            gw(gaugePMIF, ACC, command | (1u << 29));
            bool done = wait(Idle, error);
            // The next reader might be a different X9PMIF client. Satisfy
            // the MT6379 >=8 us spacing before releasing the shared lock.
            IODelay(9);
            return done && !error ? (int)n : uncertain();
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
        if (!owner_.context || !owner_.clockMS || !owner_.claim || !owner_.owns ||
            !owner_.admit || !owner_.permitLocked || !owner_.readback || !owner_.quiesce)
            return {};
        return {this,
            [](void *p) { auto &o = self(p).owner_; return o.clockMS(o.context); },
            [](void *p, Key key, Sink::Link &link) {
                auto &o = self(p).owner_;
                return self(p).boardReady() && o.claim(o.context, key, link);
            },
            [](void *p, Key key) {
                auto &o = self(p).owner_;
                return !self(p).quarantined_ && o.owns(o.context, key);
            },
            [](void *p, Key key, Policy::Grant &g) {
                auto &o = self(p).owner_;
                return o.admit(o.context, key, g);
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
                return o.quiesce(o.context, key, why, f);
            }};
    }
    const Owner owner_;
    bool quarantined_ = false;
    Sink sink_;
};
