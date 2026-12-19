#ifndef PLJ110_MT6993_GIC_LEASE_H
#define PLJ110_MT6993_GIC_LEASE_H
#include <stdint.h>

// Narrow hand-off at PLJ110's existing IRQ vector. No GIC programming,
// IAR read or EOI; the caller owns the enclosing interrupt lifetime.
// Once published, only the authorized shared parent may consume 446.
class PLJ110MT6993GICLease {
public:
    static constexpr unsigned IntID = 446;
    struct Endpoint { void *context; void (*irq)(void *); };

    // One writer, under the qualified parent's configuration lock, while
    // the physical SPI is parked and all sibling activity is fenced.
    bool publish(Endpoint e, uint32_t generation) {
        uint64_t s = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        if ((s & UINT32_MAX) || uint32_t(s >> 32) >= generation || !e.context || !e.irq)
            return false;
        endpoint_ = e;
        __atomic_store_n(&state_, ((uint64_t)generation << 32) | Bound | Open, __ATOMIC_RELEASE);
        return true;
    }
    // Stop admitting, then wait externally for active callbacks. None of
    // the endpoint or mappings may be freed without drained=true.
    bool withdraw(void *ctx, uint32_t generation) {
        const uint64_t s = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        if (!ctx || (s >> 32) != generation || endpoint_.context != ctx) return false;
        if (!(s & Bound)) return false;
        const uint64_t before = __atomic_fetch_and(&state_, ~Open, __ATOMIC_ACQ_REL);
        return (before & Readers) == 0;
    }
    // Keep publication claimed even after drain until teardown of the
    // shared EINT domain succeeded. No competing endpoint can steal it.
    bool release(void *ctx, uint32_t generation) {
        uint64_t expected = ((uint64_t)generation << 32) | Bound;
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) != expected ||
            !ctx || endpoint_.context != ctx) return false;
        return __atomic_compare_exchange_n(&state_, &expected, (uint64_t)generation << 32,
                                           false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    bool handle(unsigned intid) {
        static_assert(__atomic_always_lock_free(8, nullptr), "Native IRQ atomics required");
        if (intid != IntID) return false;
        uint64_t s = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        const auto generation = s >> 32;
        // Bound the hard half. Normally only one CPU can be delivered this
        // fixed-affinity SPI. A retired generation may not consume its heir.
        for (unsigned i = 0; i < 4; ++i) {
            if ((s >> 32) != generation || !(s & Open)) return false;
            if ((s & Readers) == Readers) return true;
            if (__atomic_compare_exchange_n(&state_, &s, s+1, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {
                endpoint_.irq(endpoint_.context);
                __atomic_sub_fetch(&state_, 1, __ATOMIC_RELEASE);
                return true;
            }
        }
        // Another reader owns the published dispatcher, do not give this
        // SPI to an unrelated default endpoint on contention.
        return (s >> 32) == generation && (s & Open);
    }
private:
    static constexpr uint64_t Open = 1u << 31, Bound = 1u << 30, Readers = Bound - 1;
    uint64_t state_ = 0;
    Endpoint endpoint_ = {};
};
#endif
