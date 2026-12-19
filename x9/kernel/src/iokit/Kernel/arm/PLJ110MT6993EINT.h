#ifndef PLJ110_MT6993_EINT_H
#define PLJ110_MT6993_EINT_H

#include "PLJ110MT6993EINTLayout.h"

// MT6993 chained IRQ demultiplexer. The caller is the existing shared
// provider (not a leaf). It owns EOI, masking, per-pin resource leases,
// debounce, both-edge handling and wake/suspend. No GIC registration,
// mappings, domain changes or bank-wide writes. See mtk-eint.c:
// mtk_eint_do_init(), mtk_eint_get_offset(), mtk_eint_irq_handler().
class PLJ110MT6993EINT {
public:
    struct Bank {
        unsigned physical, bytes;
        const volatile uint32_t *mapping;
    };
    struct Event {
        uint64_t generation;
        unsigned bank, local, gpio;
        uint32_t stat, mask, sensitivity, polarity, software;
        bool debounceCapable;
        unsigned bit() const { return 1u << (local & 31); }
        bool reserved() const { return gpio == UINT32_MAX; }
        // Observed setting only; a both-edge or wake-only pin can have
        // this same polarity. Never infer ownership from these bits.
        unsigned trigger() const {
            return (sensitivity & bit() ? 4u : 1u) << (polarity & bit() ? 0u : 1u);
        }
    };
    enum class Operation { Mask, Ack, Rearm };
    struct Command {
        Event event;
        uint64_t serial;
        Operation op;
        unsigned byteOffset;
        uint32_t bit;
    };
    class Shot {
        friend class PLJ110MT6993EINT;
        const PLJ110MT6993EINT *source_ = nullptr;
        Event event_ = {};
        uint64_t serial_ = 0;
        uint32_t maskedAfter_ = 0;
    public:
        const Event &event() const { return event_; }
        uint32_t maskedAfter() const { return maskedAfter_; }
        uint64_t serial() const { return serial_; }
    };
    struct Parent {
        void *context;
        // Under parent serialization: all mappings pinned, powered, readable
        // and current. Hard-IRQ safe. Includes every existing sibling owner.
        bool (*holds)(void *, uint64_t);
        // Called once per pending bit, including masked and unknown bits.
        // False leaves the parent responsible for recovery. No reentrancy.
        bool (*deliver)(void *, const Event &);
        // Called after closing delivery. Must synchronize IRQs and workers
        // before any owner/mapping can be released or a new generation bound.
        bool (*fenced)(void *, uint64_t);
        // Optional authorized one-bit write, in the controller's own lock.
        // Each call must confirm actual pin ownership, PM, fixed trigger,
        // no dual-edge/debounce/wake-only use, and the current ticket. For
        // Rearm also require a successful matching worker/platform receipt.
        // A successful write includes the parent's device ordering barrier.
        bool (*issue)(void *, const Command &) = nullptr;
    };
    PLJ110MT6993EINT() = default;
    PLJ110MT6993EINT(const PLJ110MT6993EINT &) = delete;
    PLJ110MT6993EINT &operator=(const PLJ110MT6993EINT &) = delete;

    // Called off IRQ with the parent source parked. No allocation in ISR.
    // Bind/teardown, PM handoff and IRQs are serialized by that same parent.
    bool bind(const Parent &p, uint64_t generation, const Bank (&banks)[PLJ110_EINT_BANKS]) {
        if (running_ || bound_ || !generation || generation <= generation_ ||
            !p.context || !p.holds || !p.deliver || !p.fenced || !bootLayout()) return false;
        for (unsigned i = 0; i < PLJ110_EINT_BANKS; ++i) {
            const Bank &b = banks[i];
            if (!b.mapping || (reinterpret_cast<uintptr_t>(b.mapping) & 3) ||
                b.physical != layout_.base[i] || b.bytes != 0x1000) return false;
            for (unsigned j = 0; j < i; ++j)
                if (banks[j].mapping == b.mapping) return false;
        }
        running_ = true;
        bool ok = p.holds(p.context, generation);
        if (ok) {
            parent_ = p;
            generation_ = generation;
            for (unsigned i = 0; i < PLJ110_EINT_BANKS; ++i) regs_[i] = banks[i].mapping;
            bound_ = true;
            closing_ = false;
            // An observation-only domain may scan, but cannot admit a worker.
            __atomic_store_n(&published_, p.issue ? generation_ : 0, __ATOMIC_RELEASE);
        }
        running_ = false;
        return ok;
    }

    // Audit while the physical source is parked, under exclusive pin/PM
    // serialization. No writes. Unmapped pending/live bits are blockers,
    // not permission to silently treat them as disabled.
    template<class Includes>
    bool checkConsumers(const void *source, uint64_t generation, Includes includes) {
        if (!bound_ || running_ || closing_ || source != parent_.context ||
            generation != generation_ || !live(generation)) return false;
        bool ok = true;
        for (unsigned bank = 0; bank < PLJ110_EINT_BANKS; ++bank) {
            const unsigned count = plj110_eint_count(bank);
            for (unsigned port = 0; port*32 < count; ++port) {
                if (!held()) return false;
                const volatile uint32_t *r = regs_[bank]+port;
                const uint32_t stat = r[0], mask = r[0x080/4];
                uint32_t bits = stat | ~mask;
                while (bits) {
                    const auto shift = unsigned(__builtin_ctz(bits));
                    bits &= bits-1;
                    const auto local = port*32+shift;
                    const unsigned pin = local < count ?
                        layout_.pin[plj110_eint_first(bank)+local] : UINT32_MAX;
                    // On reserved trailing bits only STAT is meaningful.
                    if (pin == UINT32_MAX) {
                        if (stat & (1u << shift)) ok = false;
                    } else if (!includes(pin & ~PLJ110_EINT_DEBOUNCE, bank, local)) {
                        ok = false;
                    }
                }
                if (r[0] != stat || r[0x080/4] != mask) return false;
            }
        }
        return ok && held() && live(generation);
    }

    // Called from the owner's normal chained IRQ callback, not sleh.c.
    // This returns whether *all* handoffs succeeded, never an EOI decision.
    bool dispatch(const void *source, uint64_t generation, unsigned intid) {
        if (!bound_ || running_ || closing_ || source != parent_.context ||
            generation != generation_ || intid != layout_.spi + 32) return false;
        running_ = true;
        bool ok = scan();
        if (!ok) {
            closing_ = true;
            __atomic_store_n(&published_, 0, __ATOMIC_RELEASE);
        }
        running_ = false;
        return ok;
    }
    // Only from deliver(), under the shared provider's IRQ serialization.
    // Mirror handle_level_irq -> mask_ack_irq for fixed single-edge/level
    // children. Do not acknowledge a declined, synthetic or unmapped bit.
    bool take(const void *source, const Event &e, unsigned trigger, Shot &out) {
        out = {};
        if (!active_ || active_ != &e || source != parent_.context || !parent_.issue ||
            e.reserved() || e.debounceCapable || trigger != e.trigger() ||
            ((e.mask | e.software) & e.bit()) || pending(e.gpio) ||
            serial_ >= UINT64_MAX - 1) return false;
        active_ = nullptr; // at most one attempt per actual delivered bit
        uint32_t mask;
        if (!checkLine(e, false, mask)) return false;
        uint64_t serial = ++serial_;
        publish(e.gpio, serial); // uncertain writes park this line until fence
        if (!command(e, serial, Operation::Mask) || !checkLine(e, true, mask) ||
            !command(e, serial, Operation::Ack)) return false;
        out.source_ = this;
        out.event_ = e;
        out.serial_ = serial;
        out.maskedAfter_ = mask;
        window_ = serial;
        return true;
    }
    // The owning parent retains the domain until all children are drained.
    // live() is also safe in a child's bus guard. duringDelivery() belongs
    // only to the serialized IRQ callback before deliver() returns.
    bool live(uint64_t generation) const {
        return generation && __atomic_load_n(&published_, __ATOMIC_ACQUIRE) == generation;
    }
    // Zero is required for attach and timers; only the matching worker
    // may proceed otherwise. A failed rearm poisons this pin until fence,
    // without withdrawing sibling lines. Does not grant pin ownership.
    // Hard-half admission withdrawal even if the controller lock could not
    // be entered. Does not drop the mappings, touch hardware or fence workers.
    void revoke(const void *source, uint64_t generation) {
        if (generation && source == parent_.context)
            __atomic_compare_exchange_n(&published_, &generation, 0, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    bool lineMatches(uint64_t generation, unsigned gpio, uint64_t serial) const {
        return gpio < 276 && serial != UINT64_MAX && live(generation) &&
            pending(gpio) == serial && live(generation);
    }
    bool duringDelivery(const Shot &shot) const {
        return shot.source_ == this && window_ && shot.serial_ == window_ &&
            live(shot.event_.generation);
    }
    // Only on the serialized worker after consuming this exact Shot. Never
    // clear another pending edge while rearming, even when STAT is set.
    bool rearm(const void *source, const Shot &shot) {
        const Event &e = shot.event_;
        if (!bound_ || running_ || closing_ || source != parent_.context ||
            shot.source_ != this || e.generation != generation_ || !shot.serial_ ||
            pending(e.gpio) != shot.serial_) return false;
        running_ = true;
        publish(e.gpio, UINT64_MAX); // consume before any callback (no retry)
        uint32_t mask;
        bool ok = checkLine(e, true, mask) && command(e, shot.serial_, Operation::Rearm) &&
                  checkLine(e, false, mask, false);
        if (ok) publish(e.gpio, 0);
        running_ = false;
        return ok;
    }
    bool stop(const void *source, uint64_t generation) {
        if (!bound_ || running_ || source != parent_.context || generation != generation_)
            return false;
        running_ = closing_ = true;
        __atomic_store_n(&published_, 0, __ATOMIC_RELEASE);
        if (parent_.fenced(parent_.context, generation_)) {
            bound_ = false;
            for (auto &r : regs_) r = nullptr;
            for (auto &s : pending_) __atomic_store_n(&s, 0, __ATOMIC_RELEASE);
            parent_ = {};
        }
        running_ = false;
        return !bound_;
    }

private:
    uint64_t pending(unsigned gpio) const {
        return __atomic_load_n(&pending_[gpio], __ATOMIC_ACQUIRE);
    }
    void publish(unsigned gpio, uint64_t serial) {
        __atomic_store_n(&pending_[gpio], serial, __ATOMIC_RELEASE);
    }
    bool bootLayout() {
        static_assert(sizeof(layout_) == PLJ110_EINT_BYTES, "EINT boot ABI");
        DTEntry chosen;
        const void *bytes = nullptr;
        unsigned n = 0;
        if (!plj110_board() || SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
            SecureDTGetProperty(chosen, PLJ110_EINT_KEY, &bytes, &n) != kSuccess ||
            !bytes || n != sizeof(layout_)) return false;
        __builtin_memcpy(&layout_, bytes, sizeof(layout_));
        return plj110_eint_layout_valid(&layout_);
    }
    bool held() const { return parent_.holds(parent_.context, generation_); }
    bool checkLine(const Event &e, bool masked, uint32_t &mask, bool requireStat = true) {
        if (!held()) return false;
        const volatile uint32_t *r = regs_[e.bank] + e.local / 32;
        uint32_t bit = e.bit();
        mask = r[0x080 / 4];
        return !!(mask & bit) == masked &&
               (masked || !requireStat || (r[0] & bit)) &&
               !((r[0x140 / 4] ^ e.sensitivity) & bit) &&
               !((r[0x300 / 4] ^ e.polarity) & bit) && !(r[0x200 / 4] & bit);
    }
    bool command(const Event &e, uint64_t serial, Operation op) {
        unsigned base = op == Operation::Mask ? 0x0c0u : op == Operation::Ack ? 0x040u : 0x100u;
        Command c = {e, serial, op, base + 4u * (e.local / 32), e.bit()};
        return held() && parent_.issue(parent_.context, c) && held();
    }
    bool scan() {
        bool ok = true;
        // 3+2+2+2+1 STAT words. Regardless of hardware activity, no
        // rescan/spin: newly pending bits belong to the next parent wake.
        for (unsigned bank = 0; bank < PLJ110_EINT_BANKS; ++bank) {
            const unsigned count = plj110_eint_count(bank);
            for (unsigned port = 0; port * 32 < count; ++port) {
                if (!held()) return false;
                const volatile uint32_t *r = regs_[bank] + port;
                uint32_t pending = r[0x000 / 4];
                if (!pending) continue;
                Event e = {generation_, bank, 0, 0, pending, r[0x080 / 4],
                           r[0x140 / 4], r[0x300 / 4], r[0x200 / 4], false};
                while (pending) {
                    unsigned shift = (unsigned)__builtin_ctz(pending);
                    pending &= pending - 1;
                    e.local = 32 * port + shift;
                    e.gpio = UINT32_MAX;
                    e.debounceCapable = false;
                    if (e.local < count) {
                        unsigned pin = layout_.pin[plj110_eint_first(bank) + e.local];
                        e.gpio = pin & ~PLJ110_EINT_DEBOUNCE;
                        e.debounceCapable = (pin & PLJ110_EINT_DEBOUNCE) != 0;
                    }
                    if (!held()) return false;
                    // A declined consumer cannot starve the other banks.
                    active_ = &e;
                    if (!parent_.deliver(parent_.context, e)) ok = false;
                    active_ = nullptr;
                    window_ = 0;
                }
            }
        }
        return held() && ok;
    }

    Parent parent_ = {};
    PLJ110EINTLayout layout_ = {};
    const volatile uint32_t *regs_[PLJ110_EINT_BANKS] = {};
    const Event *active_ = nullptr;
    uint64_t generation_ = 0, serial_ = 0, pending_[276] = {}, published_ = 0, window_ = 0;
    bool running_ = false, bound_ = false, closing_ = false;
};
#endif
