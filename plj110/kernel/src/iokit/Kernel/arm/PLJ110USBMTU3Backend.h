/* Current-layout ordinary bulk scheduler; not an Apple controller class. */
#ifndef PLJ110_USB_MTU3_BACKEND_H
#define PLJ110_USB_MTU3_BACKEND_H
#include "PLJ110USBRequestBridge.h"
#include "../../../bsd/dev/plj110_usb_native_qmu.h"
class PLJ110USBMTU3Backend final {
public:
    /* Boot-static context, install at most once, only AFTER native ABI,
     * controller workloop and exclusive native endpoint control plane qualify.
     * Getting operations does not enable/install/configure anything. */
    static PLJ110USBRequestBridge::Backend operations();
private:
    struct Entry {
        bool occupied, active;
        uint32_t endpoint, requested, progressed;
        PLJ110USBRequestOwner::Ticket ticket;
        PLJ110USBRequestOwner::Chunk chunk;
        plj110_usb_qmu_ticket physical;
    } entries[PLJ110USBRequestOwner::Capacity] = {};
    struct Commit {
        PLJ110USBRequestOwner *owner;
        PLJ110USBRequestOwner::Chunk chunk;
        uint64_t nowNS;
        IOReturn result;
    };
    static PLJ110USBMTU3Backend instance;
    static int commit(void *);
    static IOReturn validate(void *, uint32_t, const PLJ110USBRequestOwner::Input &);
    static void poll(void *, PLJ110USBRequestBridge &, PLJ110USBRequestOwner &, bool, uint64_t);
    static IOReturn rearm(void *, PLJ110USBRequestOwner &);
    void run(PLJ110USBRequestBridge &, PLJ110USBRequestOwner &, bool, uint64_t);
};
#endif
