#ifndef PLJ110_CHARGE_IRQ_SLOT_H
#define PLJ110_CHARGE_IRQ_SLOT_H
#include <stdint.h>

// Single serialized EINT producer and serialized workloop consumer. The
// leaf is one-shot masked, so slot occupancy is a handoff invariant, not
// permission to merge or ignore notifications.
template<class Message>
class PLJ110ChargeIRQSlot {
public:
    bool open() {
        // Called only while hardware producer is independently fenced.
        if (__atomic_load_n(&state_, __ATOMIC_ACQUIRE) != Closed) return false;
        __atomic_store_n(&lost_, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&state_, Empty, __ATOMIC_RELEASE);
        return true;
    }
    bool closeFenced() {
        // Native parent must have synchronized the ISR first. The worker
        // never blocks waiting for a partly published descriptor.
        unsigned state = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
        if (state == Writing || state == Reading) return false;
        __atomic_store_n(&state_, Closed, __ATOMIC_RELEASE);
        return true;
    }
    template<class Capture>
    bool queue(Capture capture) {
        static_assert(__atomic_always_lock_free(sizeof(unsigned),nullptr), "ISR atomics");
        unsigned expected = Empty;
        if (!__atomic_compare_exchange_n(&state_, &expected, Writing, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            if (expected != Closed) fault();
            return false;
        }
        const bool ok = !failed() && capture(message_);
        if (!ok) fault();
        __atomic_store_n(&state_, ok ? Ready : Empty, __ATOMIC_RELEASE);
        return ok;
    }
    bool take(Message &out) {
        unsigned expected = Ready;
        if (!__atomic_compare_exchange_n(&state_, &expected, Reading, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
        out = message_;
        return true;
    }
    bool retire() {
        unsigned expected = Reading;
        return __atomic_compare_exchange_n(&state_, &expected, Empty, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    bool publishing() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE) == Writing; }
    bool failed() const { return __atomic_load_n(&lost_, __ATOMIC_ACQUIRE); }
    void fault() { __atomic_store_n(&lost_, 1u, __ATOMIC_RELEASE); }

private:
    enum : unsigned { Closed, Empty, Writing, Ready, Reading };
    unsigned state_ = Closed, lost_ = 0;
    Message message_ = {};
};
#endif
