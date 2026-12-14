#ifndef X9_MT6993_EINT_H
#define X9_MT6993_EINT_H

#include "X9MT6993EINTLayout.h"

// MT6993 chained IRQ demultiplexer. The caller is the existing shared
// provider (not a leaf). It owns EOI, masking, per-pin resource leases,
// debounce, both-edge handling and wake/suspend. No GIC registration,
// mappings, domain changes or bank-wide writes. See mtk-eint.c:
// mtk_eint_do_init(), mtk_eint_get_offset(), mtk_eint_irq_handler().
class X9MT6993EINT {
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
    };
    X9MT6993EINT() = default;
    X9MT6993EINT(const X9MT6993EINT &) = delete;
    X9MT6993EINT &operator=(const X9MT6993EINT &) = delete;

    // Called off IRQ with the parent source parked. No allocation in ISR.
    // Bind/teardown, PM handoff and IRQs are serialized by that same parent.
    bool bind(const Parent &p, uint64_t generation, const Bank (&banks)[X9_EINT_BANKS]) {
        if (running_ || bound_ || !generation || generation <= generation_ ||
            !p.context || !p.holds || !p.deliver || !p.fenced || !bootLayout()) return false;
        for (unsigned i = 0; i < X9_EINT_BANKS; ++i) {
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
            for (unsigned i = 0; i < X9_EINT_BANKS; ++i) regs_[i] = banks[i].mapping;
            bound_ = true;
            closing_ = false;
        }
        running_ = false;
        return ok;
    }

    // Called from the owner's normal chained IRQ callback, not sleh.c.
    // This returns whether *all* handoffs succeeded, never an EOI decision.
    bool dispatch(const void *source, uint64_t generation, unsigned intid) {
        if (!bound_ || running_ || closing_ || source != parent_.context ||
            generation != generation_ || intid != layout_.spi + 32) return false;
        running_ = true;
        bool ok = scan();
        if (!ok) closing_ = true;
        running_ = false;
        return ok;
    }
    bool stop(const void *source, uint64_t generation) {
        if (!bound_ || running_ || source != parent_.context || generation != generation_)
            return false;
        running_ = closing_ = true;
        if (parent_.fenced(parent_.context, generation_)) {
            bound_ = false;
            for (auto &r : regs_) r = nullptr;
            parent_ = {};
        }
        running_ = false;
        return !bound_;
    }

private:
    bool bootLayout() {
        static_assert(sizeof(layout_) == X9_EINT_BYTES, "EINT boot ABI");
        DTEntry chosen;
        const void *bytes = nullptr;
        unsigned n = 0;
        if (!sweet_board_x9() || SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
            SecureDTGetProperty(chosen, X9_EINT_KEY, &bytes, &n) != kSuccess ||
            !bytes || n != sizeof(layout_)) return false;
        __builtin_memcpy(&layout_, bytes, sizeof(layout_));
        return x9_eint_layout_valid(&layout_);
    }
    bool held() const { return parent_.holds(parent_.context, generation_); }
    bool scan() {
        bool ok = true;
        // 3+2+2+2+1 STAT words. Regardless of hardware activity, no
        // rescan/spin: newly pending bits belong to the next parent wake.
        for (unsigned bank = 0; bank < X9_EINT_BANKS; ++bank) {
            const unsigned count = x9_eint_count(bank);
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
                        unsigned pin = layout_.pin[x9_eint_first(bank) + e.local];
                        e.gpio = pin & ~X9_EINT_DEBOUNCE;
                        e.debounceCapable = (pin & X9_EINT_DEBOUNCE) != 0;
                    }
                    if (!held()) return false;
                    // A declined consumer cannot starve the other banks.
                    if (!parent_.deliver(parent_.context, e)) ok = false;
                }
            }
        }
        return held() && ok;
    }

    Parent parent_ = {};
    X9EINTLayout layout_ = {};
    const volatile uint32_t *regs_[X9_EINT_BANKS] = {};
    uint64_t generation_ = 0;
    bool running_ = false, bound_ = false, closing_ = false;
};
#endif
