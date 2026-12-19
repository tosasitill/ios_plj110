/* PLJ110 native IRQ parent. No instance with binding, device or hardware
 * operation at boot. A future qualified owner must park SPI446, attest all
 * siblings and PM, and call bind on its serialized lifecycle path. */
#include "PLJ110MT6993EINTParent.h"

static PLJ110MT6993GICLease plj110EINTLease;
extern "C" bool plj110_eint_irq_filter(uint32_t);
extern "C" bool plj110_eint_irq_filter(uint32_t intid) { return plj110EINTLease.handle(intid); }

struct PLJ110MT6993DeviceIRQIO {
    static uint32_t read32(const volatile uint32_t *r, unsigned off) { return r[off/4]; }
    static uint64_t read64(const volatile uint32_t *r, unsigned off) {
        return *reinterpret_cast<const volatile uint64_t *>(
            reinterpret_cast<const volatile uint8_t *>(r) + off);
    }
    static void writeOne(const volatile uint32_t *mapping, unsigned offset, uint32_t bit) {
        const_cast<volatile uint32_t *>(mapping)[offset/4] = bit;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    static uint64_t affinity() { return __builtin_arm_rsr64("MPIDR_EL1"); }
};

class PLJ110MT6993NativeEINT {
public:
    using Parent = PLJ110MT6993EINTParent<PLJ110MT6993DeviceIRQIO>;
    // The passed affinity is the currently allocated interrupt target from
    // the platform owner. It is compared to IROUTER, never written there.
    bool bind(Parent::Owner o, uint32_t generation, uint64_t affinity) {
        DTEntry chosen;
        const void *bytes = nullptr;
        unsigned size = 0;
        PLJ110EINTLayout d = {};
        if (!plj110_board() || !generation || !o.context || !o.held || !o.fenced ||
            !o.held(o.context,generation) || !o.fenced(o.context,generation) ||
            SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
            SecureDTGetProperty(chosen, PLJ110_EINT_KEY, &bytes, &size) != kSuccess ||
            !bytes || size != sizeof(d)) return false;
        __builtin_memcpy(&d,bytes,sizeof(d));
        if (!plj110_eint_layout_valid(&d)) return false;
        // Fixed SoC MMIO in the verified handoff; the device mappings are
        // permanent on PLJ110. Do not use arbitrary caller-supplied VAs.
        if (!r_.gic) r_.gic = reinterpret_cast<volatile uint32_t *>(ml_io_map(d.gicd,0x40000));
        if (!r_.gic) return false;
        r_.gicBase = d.gicd; r_.gicBytes = 0x40000; r_.cpuAffinity = affinity;
        for (unsigned i = 0; i < PLJ110_EINT_BANKS; ++i) {
            auto &b = r_.banks[i];
            if (!b.mapping) b = {d.base[i],0x1000,
                reinterpret_cast<volatile uint32_t *>(ml_io_map(d.base[i],0x1000))};
            if (!b.mapping || b.physical != d.base[i]) return false;
        }
        return parent_.bind(plj110EINTLease,o,generation,r_);
    }
    Parent &parent() { return parent_; }
private:
    Parent::Resources r_ = {};
    Parent parent_;
};
