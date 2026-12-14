#ifndef X9_CHARGE_PORT_LEASE_H
#define X9_CHARGE_PORT_LEASE_H

#include <stdint.h>

enum class X9ChargePortMode : uint8_t { None, PD, PPS, SuperVOOC, UFCS };

// One per physical port, shared by *all* protocol clients. All calls, including
// USB notifications, must be serialized on the same owner workloop. This is
// not a hardware lock. The trusted owner must still atomically verify ownership
// and protect its PHY before acting. An epoch comes from that owner's attach
// timeline, never a local protocol restart counter or a wire message ID.
class X9ChargePortLease {
public:
    X9ChargePortLease() = default;
    X9ChargePortLease(const X9ChargePortLease &) = delete;
    X9ChargePortLease &operator=(const X9ChargePortLease &) = delete;

    // Unknown USB state blocks admission. Once preempted, the old client
    // must stop even if a later event clears priority before its next tick.
    void setUsbPriority(bool requested) {
        usb_ = requested;
        if (requested && busy()) preempted_ = true;
    }
    bool usbPriority() const { return usb_ || preempted_; }
    bool busy() const { return mode_ != X9ChargePortMode::None; }

    uint64_t acquire(X9ChargePortMode mode, uint64_t epoch) {
        if (busy() || usbPriority() || !epoch || epoch < epoch_ ||
            (retired_ && epoch == epoch_) ||
            mode < X9ChargePortMode::PD || mode > X9ChargePortMode::UFCS ||
            ticket_ == UINT64_MAX) return 0;
        mode_ = mode;
        epoch_ = epoch;
        retired_ = false;
        return ++ticket_;
    }

    // Ownership persists while draining. It is NOT permission to proceed:
    // clients must observe usbPriority() separately and initiate teardown.
    bool owns(X9ChargePortMode mode, uint64_t epoch, uint64_t ticket) const {
        return busy() && mode == mode_ && epoch == epoch_ && ticket == ticket_;
    }

    // Only after confirmed quiescence (or a definite no-side-effect refusal).
    // Never transfer the lines merely because of timeout, detach or USB demand.
    bool release(X9ChargePortMode mode, uint64_t epoch, uint64_t ticket) {
        if (!owns(mode, epoch, ticket)) return false;
        mode_ = X9ChargePortMode::None;
        preempted_ = false;
        return true;
    }

    // Only a keyed, explicit physical detach retires an attach generation.
    // An ordinary stop may hand off to another protocol on the same cable.
    // This still requires the independent quiescence proof used by release.
    bool releaseAfterDetach(X9ChargePortMode mode, uint64_t epoch, uint64_t ticket) {
        if (!release(mode, epoch, ticket)) return false;
        retired_ = true;
        return true;
    }

private:
    X9ChargePortMode mode_ = X9ChargePortMode::None;
    uint64_t epoch_ = 0, ticket_ = 0;
    bool usb_ = true, preempted_ = false, retired_ = false;
};

#endif
