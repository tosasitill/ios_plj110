#include "plj110usb.h"
#include <string.h>
_Static_assert(sizeof(struct plj110_usb_status) == 128, "PLJ110 USB ABI v1 size");
_Static_assert(sizeof(struct plj110_usb_description_status) == 240, "PLJ110 USB description ABI size");
_Static_assert(sizeof(struct plj110_usb_description) == 224, "PLJ110 USB description size");
_Static_assert(sizeof(struct plj110_usb_tx_result) == 64, "PLJ110 USB TX result size");
kern_return_t plj110usb_get_description(io_connect_t c, struct plj110_usb_description_status *out)
{
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out)); size_t n = sizeof(*out);
    kern_return_t e = IOConnectCallStructMethod(c, PLJ110_USB_GET_DESCRIPTION, NULL, 0, out, &n);
    if (!e && (n != sizeof(*out) || out->version != PLJ110_USB_DESCRIPTION_ABI ||
        out->description.version != PLJ110_USB_DESCRIPTION_ABI)) return kIOReturnUnsupported;
    return e;
}
kern_return_t plj110usb_open(bool bulk, io_connect_t *out)
{
    if (!out) return kIOReturnBadArgument;
    *out = IO_OBJECT_NULL;
    io_service_t s = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(PLJ110_USB_SERVICE));
    if (!s) return kIOReturnNotFound;
    kern_return_t e = IOServiceOpen(s, mach_task_self(), bulk ? 1 : 0, out);
    IOObjectRelease(s);
    if (!e) {
        struct plj110_usb_status status;
        e = plj110usb_status(*out, &status);
        if (e) { IOServiceClose(*out); *out = IO_OBJECT_NULL; }
    }
    return e;
}
kern_return_t plj110usb_status(io_connect_t c, struct plj110_usb_status *out)
{
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out)); size_t n = sizeof(*out);
    kern_return_t e = IOConnectCallStructMethod(c, PLJ110_USB_STATUS, NULL, 0, out, &n);
    if (!e && (n != sizeof(*out) || out->version != PLJ110_USB_ABI)) return kIOReturnUnsupported;
    return e;
}
kern_return_t plj110usb_send(io_connect_t c, uint32_t generation, const void *bytes, size_t n)
{
    if (!bytes || !n || n > PLJ110_USB_CHUNK) return kIOReturnBadArgument;
    uint64_t input = generation;
    return IOConnectCallMethod(c, PLJ110_USB_SEND, &input, 1, bytes, n, NULL, NULL, NULL, NULL);
}
kern_return_t plj110usb_receive(io_connect_t c, uint32_t generation, void *bytes, size_t *n)
{
    if (!bytes || !n || !*n || *n > PLJ110_USB_CHUNK) return kIOReturnBadArgument;
    uint64_t input = generation;
    return IOConnectCallMethod(c, PLJ110_USB_RECEIVE, &input, 1, NULL, 0, NULL, NULL, bytes, n);
}
kern_return_t plj110usb_send_tracked(io_connect_t c, uint32_t generation, const void *bytes,
                                size_t n, uint64_t *request)
{
    if (!request || !bytes || !n || n > PLJ110_USB_CHUNK) return kIOReturnBadArgument;
    *request = 0;
    uint64_t input = generation, output = 0; uint32_t count = 1;
    kern_return_t e = IOConnectCallMethod(c, PLJ110_USB_SEND_TRACKED, &input, 1,
        bytes, n, &output, &count, NULL, NULL);
    /* Malformed success is ambiguous: NEVER fall back/replay the write. */
    if (!e && (count != 1 || !output)) return kIOReturnIOError;
    if (!e) *request = output;
    return e;
}
kern_return_t plj110usb_tx_result(io_connect_t c, uint32_t generation, uint64_t request,
                             bool consume, struct plj110_usb_tx_result *out)
{
    if (!out || !request) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out)); size_t n = sizeof(*out);
    uint64_t input[] = { generation, request, consume ? 1u : 0u };
    kern_return_t e = IOConnectCallMethod(c, PLJ110_USB_TX_RESULT, input, 3, NULL, 0,
        NULL, NULL, out, &n);
    if (!e && (n != sizeof(*out) || out->version != PLJ110_USB_TX_ABI ||
        out->request_id != request || out->generation != generation ||
        out->state < PLJ110_USB_TX_QUEUED || out->state > PLJ110_USB_TX_UNCERTAIN ||
        !out->requested || out->requested > PLJ110_USB_CHUNK || out->actual > out->requested))
        return kIOReturnIOError;
    return e;
}
