/* Own-code iOS-facing MTU3 transport. Does not masquerade as AppleUSBXDCI,
 * IOUSBDeviceController, or AppleUSBDeviceMux. ECM feeds native BSD networking.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <IOKit/IORegistryEntry.h>
#include <sys/errno.h>
#include "../../../bsd/dev/plj110_usb_device.h"
#include "../../../bsd/dev/plj110_usb_native_qmu.h"
#include "PLJ110USBRequestOwner.inc"
#include "PLJ110USBRequestBridge.inc"
extern "C" int plj110_early_is(void);
extern "C" int plj110_arg(const char *, int);
static IOReturn usb_return(int);
#include "PLJ110USBMTU3Backend.inc"
#include "PLJ110USBNativeRequestAdapter.inc"
#include "PLJ110USBControlBridge.inc"
#include "PLJ110USBNativeControlAdapter.inc"
#include "PLJ110USBNativeControlGlue.inc"

/* Only the device worker allocates these. Keep prepared pages wired until
 * reboot even if a QMU STOP times out. No other device's carve-out is borrowed. */
extern "C" int plj110_usb_dma_alloc(void **va, uint64_t *pa)
{
    static IOBufferMemoryDescriptor *pinned[5];
    static unsigned count;
    if (!va || !pa || count >= 5) return EINVAL;
    auto *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
        16384, 0xfffffc000ULL);
    if (!m) return ENOMEM;
    IOByteCount contiguous = 0;
    auto physical = m->getPhysicalSegment(0, &contiguous);
    if (!physical || (physical & 0x3fff) || contiguous < 16384 || physical >= (1ULL << 36) - 16383) {
        m->release(); return EFAULT;
    }
    if (m->prepare(kIODirectionInOut) != kIOReturnSuccess) { m->release(); return EIO; }
    *va = m->getBytesNoCopy(); *pa = physical;
    bzero(*va, 16384); pinned[count++] = m;
    return 0;
}

/* Read the real lockdownd UDID captured for this device. Its USB string
 * descriptor is separate from IOPlatformSerialNumber. */
extern "C" int plj110_usb_lockdown_udid(char *out, unsigned capacity)
{
    constexpr unsigned length = 40;
    if (!out || capacity <= length) return EINVAL;
    auto *entry = IORegistryEntry::fromPath("IODeviceTree:/chosen");
    if (!entry) return ENOENT;
    auto *data = OSDynamicCast(OSData, entry->getProperty("plj110-usb-lockdown-udid"));
    int error = ENOENT;
    if (data && data->getLength() == length + 1) {
        const char *value = static_cast<const char *>(data->getBytesNoCopy());
        error = value[length] ? EINVAL : 0;
        for (unsigned i = 0; !error && i < length; i++) {
            char ch = value[i];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                  (ch >= 'A' && ch <= 'F')))
                error = EINVAL;
        }
        if (!error) memcpy(out, value, length + 1);
    }
    entry->release();
    return error;
}

/* Hardware serial fallback for an enumeration-only mux candidate. The
 * platform expert publishes it on its provider or on the ADT root. */
extern "C" int plj110_platform_serial(char *out, unsigned capacity)
{
    if (!out || capacity < 2) return EINVAL;
    char value[32] = {};
    IOService *platform = IOService::getPlatform();
    OSObject *serial_prop = platform ?
        platform->getProperty("IOPlatformSerialNumber") : nullptr;
    if (!serial_prop && platform && platform->getProvider())
        serial_prop = platform->getProvider()->getProperty(
            "IOPlatformSerialNumber");
    auto *serial = OSDynamicCast(OSString, serial_prop);
    if (serial && serial->getLength() && serial->getLength() < sizeof(value))
        memcpy(value, serial->getCStringNoCopy(), serial->getLength() + 1);
    if (!value[0]) {
        IORegistryEntry *entry = IORegistryEntry::fromPath("IODeviceTree:/");
        auto *data = entry ? OSDynamicCast(OSData,
            entry->getProperty("serial-number")) : nullptr;
        /* mkadt emits serial-number as the ASCII serial NUL-padded to
         * exactly 32 bytes (product_identity.serial_property), so a strict
         * length < sizeof(value) rejects every real unit. Accept the full
         * buffer; the NUL scan below still bounds the copied string. */
        if (data && data->getLength() && data->getLength() <= sizeof(value)) {
            const char *bytes = (const char *)data->getBytesNoCopy();
            unsigned n = 0;
            while (n < data->getLength() && bytes[n]) n++;
            if (n && n < sizeof(value)) { memcpy(value, bytes, n); value[n] = 0; }
        }
        if (entry) entry->release();
    }
    unsigned n = 0;
    while (value[n]) {
        if ((uint8_t)value[n] < 0x20 || (uint8_t)value[n] > 0x7e) return EINVAL;
        n++;
    }
    if (!n || n + 1 > capacity) return ENOENT;
    memcpy(out, value, n + 1);
    return 0;
}
class PLJ110USBDevice : public IOService {
    OSDeclareDefaultStructors(PLJ110USBDevice);
public:
    IOService *probe(IOService *, SInt32 *) APPLE_KEXT_OVERRIDE;
    bool start(IOService *) APPLE_KEXT_OVERRIDE;
    IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PLJ110USBDevice, IOService);
IOService *PLJ110USBDevice::probe(IOService *p, SInt32 *score)
{
    int mode = plj110_arg("plj110_usb", 0);
    if (!plj110_early_is() || (mode != 1 && mode != 2 && mode != 3)) return nullptr;
    return IOService::probe(p, score);
}
bool PLJ110USBDevice::start(IOService *p)
{
    if (!IOService::start(p)) return false;
    setName(PLJ110_USB_SERVICE);
    if (!setProperty(kIOUserClientClassKey, "PLJ110USBUserClient") ||
        !setProperty("PLJ110USBABIVersion", PLJ110_USB_ABI, 32) ||
        !setProperty("PLJ110USBPhysicalTransport", "MT6993-MTU3-QMU36") ||
        !setProperty("PLJ110USBRole", "device") ||
        !setProperty("PLJ110USBNetworkInterface", "ue0") ||
        !setProperty("PLJ110USBAppleNativeStack", kOSBooleanFalse) ||
        !setProperty("PLJ110USBControllerBusCommands", kOSBooleanTrue) ||
        !setProperty("PLJ110USBDescriptionMetadata", kOSBooleanTrue) ||
        !setProperty("PLJ110USBTrackedTXABIVersion", PLJ110_USB_TX_ABI, 32) ||
        !setProperty("PLJ110USBSuperSpeed", kOSBooleanFalse)) return false;
    if (plj110_arg("plj110_usb", 0) == 3)
        setProperty("PLJ110USBNetworkInterface", "none-usbmux-profile");
    /* BSD starts the only MMIO worker after proc0 is ready. Service discovery
     * is not a statement that enumeration or a DMA transfer has succeeded. */
    registerService();
    IOLog("PLJ110 USB: own ABI v1 registered; status=type0, admin bulk=type1; hardware starts at BSD init\n");
    return true;
}
static bool usb_ascii(OSObject *object, char *out)
{
    auto *s = OSDynamicCast(OSString, object);
    if (!s || !s->getLength() || s->getLength() >= PLJ110_USB_STRING_CAPACITY) return false;
    const char *p = s->getCStringNoCopy();
    for (unsigned i = 0; i < s->getLength(); i++)
        if ((uint8_t)p[i] < 0x20 || (uint8_t)p[i] > 0x7e) return false;
    memcpy(out, p, s->getLength()); out[s->getLength()] = 0;
    return true;
}
static IOReturn usb_description(OSObject *parameter)
{
    /* Native20H392 createUSBDevice checks this entitlement. Keep that check
     * AND the PLJ110 administrator policy; no daemon entitlement bypass. */
    OSObject *entitlement = IOUserClient::copyClientEntitlement(current_task(),
        "com.apple.private.usbdevice.setdescription");
    bool allowed = entitlement == kOSBooleanTrue;
    if (entitlement) entitlement->release();
    if (!allowed) return kIOReturnNotPrivileged;
    auto *d = OSDynamicCast(OSDictionary, parameter);
    if (!d || d->getCount() != 12) return kIOReturnBadArgument;
    plj110_usb_description v = {}; v.version = PLJ110_USB_DESCRIPTION_ABI;
    const char *keys[] = { "vendorID", "productID", "deviceID", "deviceClass",
        "deviceSubClass", "deviceProtocol", "BcdUSBVersion" };
    uint32_t *values[] = { &v.vendor_id, &v.product_id, &v.device_id, &v.device_class,
        &v.device_subclass, &v.device_protocol, &v.bcd_usb };
    for (unsigned i = 0; i < 7; i++) {
        auto *n = OSDynamicCast(OSNumber, d->getObject(keys[i]));
        if (!n || n->unsigned64BitValue() > 0xffff) return kIOReturnBadArgument;
        *values[i] = (uint32_t)n->unsigned64BitValue();
    }
    if (!usb_ascii(d->getObject("manufacturerString"), v.manufacturer) ||
        !usb_ascii(d->getObject("productString"), v.product) ||
        !usb_ascii(d->getObject("serialNumber"), v.serial)) return kIOReturnBadArgument;
    if (d->getObject("AllowMultipleCreates") != kOSBooleanTrue) return kIOReturnBadArgument;
    auto *configs = OSDynamicCast(OSArray, d->getObject("ConfigurationDescriptors"));
    if (!configs || configs->getCount() != 1) return kIOReturnUnsupported;
    auto *config = OSDynamicCast(OSDictionary, configs->getObject(0));
    if (!config || config->getCount() != 5 ||
        config->getObject("DefaultConfiguration") != kOSBooleanTrue) return kIOReturnUnsupported;
    auto *label = OSDynamicCast(OSString, config->getObject("Description"));
    if (!label || !label->isEqualTo("PLJ110 ECM transport")) return kIOReturnUnsupported;
    auto *attributes = OSDynamicCast(OSNumber, config->getObject("Attributes"));
    auto *power = OSDynamicCast(OSNumber, config->getObject("MaxPower"));
    /* Existing ECM descriptor policy only. Do not silently accept configs
     * requiring mux, PTPSync, alternate endpoint allocation or USB3. */
    if (!attributes || attributes->unsigned64BitValue() != 0x80 ||
        !power || power->unsigned64BitValue() != 250) return kIOReturnUnsupported;
    auto *interfaces = OSDynamicCast(OSArray, config->getObject("Interfaces"));
    plj110_usb_status status; plj110_usb_get_status(&status);
    unsigned count = status.mode == 2 ? 2 : 1;
    if (!interfaces || interfaces->getCount() != count) return kIOReturnUnsupported;
    auto *ecm = OSDynamicCast(OSString, interfaces->getObject(0));
    if (!ecm || !ecm->isEqualTo("PLJ110USBECM")) return kIOReturnUnsupported;
    if (count == 2) {
        auto *bulk = OSDynamicCast(OSString, interfaces->getObject(1));
        if (!bulk || !bulk->isEqualTo("PLJ110USBBulk")) return kIOReturnUnsupported;
    }
    return usb_return(plj110_usb_set_description(&v));
}
IOReturn PLJ110USBDevice::setProperties(OSObject *properties)
{
    /* Exact 20H392 IOKit property-command envelope, not an Apple C++ vtable.
     * Original CreateWithService/ForceOffBus/GoOffAndOnBus can address this
     * explicitly selected service. Do not publish IOUSBDeviceController or
     * return success for an unimplemented mux configuration. */
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    auto *d = OSDynamicCast(OSDictionary, properties);
    auto *command = d ? OSDynamicCast(OSString, d->getObject("USBDeviceCommand")) : nullptr;
    if (!command || d->getCount() > 2) return kIOReturnBadArgument;
    auto *parameter = d->getObject("USBDeviceCommandParameter");
    if (d->getCount() != (parameter ? 2u : 1u)) return kIOReturnBadArgument;
    if (command->isEqualTo("SetDeviceDescription")) return usb_description(parameter);
    unsigned op;
    uint32_t delay = 0;
    if (command->isEqualTo("ForceOffBusEnable")) op = PLJ110_USB_BUS_OFF;
    else if (command->isEqualTo("ForceOffBusDisable")) op = PLJ110_USB_BUS_ON;
    else if (command->isEqualTo("GoOffAndOnBus") || command->isEqualTo("PLJ110GoOffAndOnBus")) {
        op = PLJ110_USB_BUS_CYCLE;
        auto *number = OSDynamicCast(OSNumber, parameter);
        if (!number) return kIOReturnBadArgument;
        /* 20H392 gated_setProperties ignores the integer; slot199 dispatches
         * a thread-call that sleeps exactly50ms. Custom delay is PLJ110-only. */
        if (command->isEqualTo("GoOffAndOnBus")) delay = PLJ110_USB_NATIVE_CYCLE_MS;
        else {
            if (number->unsigned64BitValue() > 1000) return kIOReturnBadArgument;
            delay = (uint32_t)number->unsigned64BitValue();
        }
    } else return kIOReturnUnsupported;
    if (op != PLJ110_USB_BUS_CYCLE && parameter) return kIOReturnBadArgument;
    return usb_return(plj110_usb_bus_command(op, delay));
}
class PLJ110USBUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PLJ110USBUserClient);
    bool raw = false;
    uint64_t token = 0;
    void releaseLease() { if (token) { plj110_usb_release(token); token = 0; } }
public:
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) APPLE_KEXT_OVERRIDE;
    bool start(IOService *) APPLE_KEXT_OVERRIDE;
    void stop(IOService *) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *,
                           OSObject *, void *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(PLJ110USBUserClient, IOUserClient);
bool PLJ110USBUserClient::initWithTask(task_t t, void *id, UInt32 type, OSDictionary *props)
{
    if (type > 1 || !IOUserClient::initWithTask(t, id, type, props)) return false;
    raw = type == 1;
    return !raw || clientHasPrivilege(t, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
}
bool PLJ110USBUserClient::start(IOService *p)
{
    if (!IOUserClient::start(p)) return false;
    return !raw || plj110_usb_claim(&token) == 0;
}
void PLJ110USBUserClient::stop(IOService *p)
{ releaseLease(); IOUserClient::stop(p); }
IOReturn PLJ110USBUserClient::clientClose(void)
{ releaseLease(); terminate(); return kIOReturnSuccess; }
static IOReturn usb_return(int e)
{
    switch (e) {
    case 0: return kIOReturnSuccess;
    case EINVAL: return kIOReturnBadArgument;
    case EPERM: return kIOReturnNotPermitted;
    case EAGAIN: return kIOReturnNotReady;
    case ESTALE: return kIOReturnAborted;
    case ENXIO: return kIOReturnOffline;
    case EMSGSIZE: return kIOReturnNoSpace;
    case EBUSY: return kIOReturnExclusiveAccess;
    case ETIMEDOUT: return kIOReturnTimeout;
    case ENOTSUP: return kIOReturnUnsupported;
    case ENOENT: return kIOReturnNotFound;
    case EOVERFLOW: return kIOReturnNoResources;
    default: return kIOReturnIOError;
    }
}
IOReturn PLJ110USBUserClient::externalMethod(uint32_t sel, IOExternalMethodArguments *a,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    (void)dispatch; (void)target; (void)reference;
    if (!a || isInactive()) return kIOReturnNotReady;
    if (a->structureInputDescriptor || a->structureOutputDescriptor || a->asyncWakePort ||
        (a->scalarOutputCount && (sel != PLJ110_USB_SEND_TRACKED ||
         a->scalarOutputCount != 1 || !a->scalarOutput))) return kIOReturnBadArgument;
    if (sel == PLJ110_USB_STATUS) {
        if (a->scalarInputCount || a->structureInputSize || !a->structureOutput ||
            a->structureOutputSize < sizeof(plj110_usb_status)) return kIOReturnBadArgument;
        plj110_usb_status s; plj110_usb_get_status(&s);
        memcpy(a->structureOutput, &s, sizeof(s)); a->structureOutputSize = sizeof(s);
        return kIOReturnSuccess;
    }
    if (sel == PLJ110_USB_GET_DESCRIPTION) {
        if (a->scalarInputCount || a->structureInputSize || !a->structureOutput ||
            a->structureOutputSize < sizeof(plj110_usb_description_status)) return kIOReturnBadArgument;
        plj110_usb_description_status s; plj110_usb_get_description(&s);
        memcpy(a->structureOutput, &s, sizeof(s)); a->structureOutputSize = sizeof(s);
        return kIOReturnSuccess;
    }
    if (!raw || !token) return kIOReturnNotPrivileged;
    if (sel == PLJ110_USB_TX_RESULT) {
        if (a->scalarInputCount != 3 || a->scalarInput[0] > UINT32_MAX ||
            !a->scalarInput[1] || a->scalarInput[2] > 1 || a->structureInputSize ||
            !a->structureOutput || a->structureOutputSize < sizeof(plj110_usb_tx_result))
            return kIOReturnBadArgument;
        plj110_usb_tx_result result = {};
        int error = plj110_usb_get_tx_result(token, (uint32_t)a->scalarInput[0],
            a->scalarInput[1], (unsigned)a->scalarInput[2], &result);
        if (error) { a->structureOutputSize = 0; return usb_return(error); }
        memcpy(a->structureOutput, &result, sizeof(result));
        a->structureOutputSize = sizeof(result);
        return kIOReturnSuccess;
    }
    if (a->scalarInputCount != 1 || a->scalarInput[0] > UINT32_MAX) return kIOReturnBadArgument;
    if (sel == PLJ110_USB_SEND_TRACKED) {
        if (!a->structureInput || !a->structureInputSize || a->structureInputSize > PLJ110_USB_CHUNK ||
            a->structureOutputSize || a->scalarOutputCount != 1 || !a->scalarOutput)
            return kIOReturnBadArgument;
        uint64_t request = 0;
        int error = plj110_usb_send_tracked(token, (uint32_t)a->scalarInput[0], a->structureInput,
            (uint32_t)a->structureInputSize, &request);
        a->scalarOutput[0] = request;
        return usb_return(error);
    }
    if (sel == PLJ110_USB_SEND) {
        if (!a->structureInput || !a->structureInputSize || a->structureInputSize > PLJ110_USB_CHUNK ||
            a->structureOutputSize) return kIOReturnBadArgument;
        return usb_return(plj110_usb_send(token, (uint32_t)a->scalarInput[0], a->structureInput,
                                     (uint32_t)a->structureInputSize));
    }
    if (sel == PLJ110_USB_RECEIVE) {
        if (a->structureInputSize || !a->structureOutput || !a->structureOutputSize ||
            a->structureOutputSize > PLJ110_USB_CHUNK) return kIOReturnBadArgument;
        uint32_t n = (uint32_t)a->structureOutputSize;
        int error = plj110_usb_receive(token, (uint32_t)a->scalarInput[0], a->structureOutput, &n);
        a->structureOutputSize = n;
        return usb_return(error);
    }
    return kIOReturnUnsupported;
}
