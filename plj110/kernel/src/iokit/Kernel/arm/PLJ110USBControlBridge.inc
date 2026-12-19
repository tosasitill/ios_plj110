#include "PLJ110USBControlBridge.h"
#include "PLJ110USBNativeControlAdapter.h"
#include "PLJ110USBNativeControlGlue.h"
#include <IOKit/IOEventSource.h>
static LCK_GRP_DECLARE(plj110_usb_control_group, "plj110_usb_control");
static LCK_MTX_DECLARE(plj110_usb_control_lock, &plj110_usb_control_group);
static PLJ110USBControlBridge *plj110_usb_control_bridge;
static bool plj110_usb_control_installing;
uint8_t PLJ110USBControlBridge::out[PLJ110_USB_EP0_CAPACITY] = {};
static PLJ110USBControlBridge *usb_control_registry()
{
    lck_mtx_lock(&plj110_usb_control_lock);
    auto *b = plj110_usb_control_bridge;
    lck_mtx_unlock(&plj110_usb_control_lock); return b; // permanent boot retain
}
class PLJ110USBControlSource final : public IOEventSource {
    OSDeclareDefaultStructors(PLJ110USBControlSource);
    PLJ110USBControlBridge *bridge = nullptr;
public:
    bool initWithBridge(PLJ110USBControlBridge *b)
    { if (!IOEventSource::init(b)) return false; bridge = b; return true; }
    bool checkForWork() APPLE_KEXT_OVERRIDE { return bridge && bridge->drain(); }
    void notify() { signalWorkAvailable(); }
};
OSDefineMetaClassAndStructors(PLJ110USBControlSource, IOEventSource);
OSDefineMetaClassAndStructors(PLJ110USBControlBridge, OSObject);
bool PLJ110USBControlBridge::installedFor(IOWorkLoop *loop, void *controller)
{
    auto *b = usb_control_registry();
    return loop && controller && b && b->loop == loop && b->controller == controller;
}
IOReturn PLJ110USBControlBridge::controlReady(IOWorkLoop *loop, bool rearm)
{
    if (!loop || !loop->inGate()) return kIOReturnNotPermitted;
    auto *b = usb_control_registry();
    if (!b) return kIOReturnSuccess;
    if (b->loop != loop) return kIOReturnNotReady;
    if (b->draining) return kIOReturnBusy;
    if (!rearm) return kIOReturnSuccess;
    IOReturn result = PLJ110USBNativeControlAdapter::rearmReady(b->controller);
    return result == kIOReturnSuccess && b->ready ? b->ready(b->controller) : result;
}
IOReturn PLJ110USBControlBridge::install(IOWorkLoop *loop, void *controller, Handler handler, Ready ready)
{
    if (!loop || !controller || !handler) return kIOReturnBadArgument;
    if (!loop->inGate()) return kIOReturnNotPermitted;
    if (!PLJ110USBRequestBridge::installedOn(loop)) return kIOReturnNotReady;
    lck_mtx_lock(&plj110_usb_control_lock);
    if (plj110_usb_control_bridge || plj110_usb_control_installing) {
        lck_mtx_unlock(&plj110_usb_control_lock); return kIOReturnExclusiveAccess;
    }
    plj110_usb_control_installing = true;
    lck_mtx_unlock(&plj110_usb_control_lock);
    auto *b = new PLJ110USBControlBridge;
    IOReturn result = kIOReturnNoMemory;
    if (b && b->init()) {
        b->loop = loop; loop->retain(); b->controller = controller; b->handler = handler; b->ready = ready;
        b->source = new PLJ110USBControlSource;
        if (b->source && b->source->initWithBridge(b)) result = loop->addEventSource(b->source);
    }
    lck_mtx_lock(&plj110_usb_control_lock);
    if (result == kIOReturnSuccess) { b->registered = true; plj110_usb_control_bridge = b; }
    plj110_usb_control_installing = false;
    lck_mtx_unlock(&plj110_usb_control_lock);
    if (result != kIOReturnSuccess && b) b->release();
    return result;
}
void PLJ110USBControlBridge::free()
{
    if (registered) panic("PLJ110 USB: freeing registered EP0 gate");
    if (source) { source->release(); source = nullptr; }
    if (loop) { loop->release(); loop = nullptr; }
    OSObject::free();
}
IOReturn PLJ110USBControlBridge::reply(uint64_t ticket, unsigned kind, const void *bytes, uint32_t n)
{
    auto *b = usb_control_registry();
    if (!b) return kIOReturnNotReady;
    if (!b->loop->inGate()) return kIOReturnNotPermitted;
    return usb_return(plj110_usb_native_ep0_reply(ticket, kind, bytes, n));
}
IOReturn PLJ110USBControlBridge::cancel(uint64_t ticket, int error)
{
    auto *b = usb_control_registry();
    if (!b) return kIOReturnNotReady;
    if (!b->loop->inGate()) return kIOReturnNotPermitted;
    return usb_return(plj110_usb_native_ep0_cancel(ticket, error));
}
bool PLJ110USBControlBridge::drain()
{
    if (!loop->inGate()) panic("PLJ110 USB: EP0 callback outside controller gate");
    if (draining) return false;
    plj110_usb_ep0_event event = {};
    if (plj110_usb_native_ep0_claim(&event, out, sizeof(out))) return false;
    draining = true;
    /* Neither usb_lock nor registry lock held. Snapshot remains pinned until
     * this callback returns, including reentrant gate calls and reset races. */
    PLJ110USBNativeControlGlue::observe(controller, event);
    if (!PLJ110USBNativeControlAdapter::event(controller, event))
        handler(controller, event, (event.kind == PLJ110_EP0_OUT_DATA || event.kind == PLJ110_EP0_OUT_PACKET) ? out : nullptr);
    if (plj110_usb_native_ep0_ack(event.sequence)) panic("PLJ110 USB: lost EP0 gate event");
    draining = false;
    return plj110_usb_native_ep0_pending() != 0;
}
void PLJ110USBControlBridge::notify()
{
    auto *b = usb_control_registry();
    if (b && plj110_usb_native_ep0_pending()) b->source->notify();
}
extern "C" void plj110_usb_native_control_notify(void) { PLJ110USBControlBridge::notify(); }
