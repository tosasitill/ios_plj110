#ifndef PLJ110_CHARGE_PORT_LEASE_H
#define PLJ110_CHARGE_PORT_LEASE_H

#include "PLJ110ChargeFeedback.h"

// One per physical port, shared by *all* protocol clients. All calls, including
// USB notifications, must be serialized on the same owner workloop. This is
// not a hardware lock. The trusted owner must still atomically verify ownership
// and protect its PHY before acting. An epoch comes from that owner's attach
// timeline, never a local protocol restart counter or a wire message ID.
class PLJ110ChargePortLease {
public:
    // The optional consumer receives *samples*, never authority to draw
    // power. Workloop only; copy under its lock without reentering the lease.
    using Report = void (*)(const PLJ110ChargeFeedback::Reading &);
    explicit PLJ110ChargePortLease(Report report = nullptr) : report_(report) {}
    PLJ110ChargePortLease(const PLJ110ChargePortLease &) = delete;
    PLJ110ChargePortLease &operator=(const PLJ110ChargePortLease &) = delete;

    // Unknown USB state blocks admission. Once preempted, the old client
    // must stop even if a later event clears priority before its next tick.
    void setUsbPriority(bool requested) {
        usb_ = requested;
        if (requested && busy()) {
            preempted_ = true;
            if (report_) report_({});
        }
    }
    // PM parking is not just a transient USB demand. Stop the incumbent,
    // retire the generation and require a new attach *and* USB arbitration
    // on wake. The parent must fence live work before actually powering down.
    void suspend() {
        suspended_ = true;
        retired_ = true;
        setUsbPriority(true);
    }
    bool resume() {
        if (!suspended_ || busy()) return false;
        suspended_ = false;
        usb_ = true;
        return true;
    }
    bool usbPriority() const { return suspended_ || usb_ || preempted_; }
    bool busy() const { return mode_ != PLJ110ChargePortMode::None; }

    uint64_t acquire(PLJ110ChargePortMode mode, uint64_t epoch) {
        if (busy() || usbPriority() || !epoch || epoch < epoch_ ||
            (retired_ && epoch == epoch_) ||
            mode < PLJ110ChargePortMode::PD || mode > PLJ110ChargePortMode::UFCS ||
            ticket_ == UINT64_MAX) return 0;
        mode_ = mode;
        epoch_ = epoch;
        retired_ = false;
        return ++ticket_;
    }

    // Ownership persists while draining. It is NOT permission to proceed:
    // clients must observe usbPriority() separately and initiate teardown.
    bool owns(PLJ110ChargePortMode mode, uint64_t epoch, uint64_t ticket) const {
        return busy() && mode == mode_ && epoch == epoch_ && ticket == ticket_;
    }

    // Only after confirmed quiescence (or a definite no-side-effect refusal).
    // Never transfer the lines merely because of timeout, detach or USB demand.
    bool release(PLJ110ChargePortMode mode, uint64_t epoch, uint64_t ticket) {
        if (!owns(mode, epoch, ticket)) return false;
        if (report_) report_({});
        mode_ = PLJ110ChargePortMode::None;
        preempted_ = false;
        return true;
    }

    // Only a keyed, explicit physical detach retires an attach generation.
    // An ordinary stop may hand off to another protocol on the same cable.
    // This still requires the independent quiescence proof used by release.
    bool releaseAfterDetach(PLJ110ChargePortMode mode, uint64_t epoch, uint64_t ticket) {
        if (!release(mode, epoch, ticket)) return false;
        retired_ = true;
        return true;
    }

private:
    friend class PLJ110MT6379PMIF;
    friend class PLJ110SC8547DOwner;
    void publish(PLJ110ChargePortMode protocol, uint64_t epoch, uint64_t ticket,
                 const PLJ110ChargeFeedback::Reading &r, uint64_t now) {
        if (!report_ || !owns(protocol, epoch, ticket)) return;
        const bool matches = r.mode == protocol ||
            (protocol == PLJ110ChargePortMode::PD && r.mode == PLJ110ChargePortMode::PPS);
        if (matches && !usbPriority() && r.valid(now)) report_(r);
        else report_({});
    }
    const Report report_;
    PLJ110ChargePortMode mode_ = PLJ110ChargePortMode::None;
    uint64_t epoch_ = 0, ticket_ = 0;
    bool usb_ = true, preempted_ = false, retired_ = false, suspended_ = false;
};

#endif
