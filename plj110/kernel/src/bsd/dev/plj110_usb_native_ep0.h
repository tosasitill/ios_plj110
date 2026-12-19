/* Kernel-private PIO control exchange, NOT an Apple C++ ABI. */
#ifndef PLJ110_USB_NATIVE_EP0_H
#define PLJ110_USB_NATIVE_EP0_H
#include <stdint.h>
#define PLJ110_USB_EP0_CAPACITY 65535u
enum plj110_usb_ep0_event_kind { PLJ110_EP0_SETUP = 1, PLJ110_EP0_OUT_DATA, PLJ110_EP0_COMPLETE,
                           PLJ110_EP0_IN_DATA, PLJ110_EP0_IN_ZLP, PLJ110_EP0_OUT_PACKET };
enum plj110_usb_ep0_reply_kind { PLJ110_EP0_SEND_IN = 1, PLJ110_EP0_RECEIVE_OUT,
                           PLJ110_EP0_STATUS, PLJ110_EP0_STALL,
                           PLJ110_EP0_SEND_IN_REQUEST, PLJ110_EP0_SEND_IN_ZLP,
                           PLJ110_EP0_RECEIVE_OUT_PACKETS, PLJ110_EP0_CONTINUE_OUT };
struct plj110_usb_ep0_event {
    uint64_t ticket, sequence;
    uint32_t kind, actual, actual_qualified, status_complete;
    // OUT_PACKET only: actual is cumulative wire bytes, bytes contains JUST
    // this packet. A final zero packet has packet_length=0, not "no event".
    uint32_t packet_offset, packet_length, packet_final;
    int error;
    uint8_t setup[8];
};
#ifdef __cplusplus
extern "C" {
#endif
/* Only PLJ110USBControlBridge's SAME controller gate may claim/ack/reply. Bytes
 * are copied, not retained; caller native request/descriptor pointers never
 * cross this boundary. Reply success is admission, NOT wire completion.
 * No method enables native mode, endpoints, profile, bus or loader.
 */
int plj110_usb_native_ep0_pending(void);
int plj110_usb_native_ep0_claim(struct plj110_usb_ep0_event *, void *, uint32_t capacity);
int plj110_usb_native_ep0_ack(uint64_t sequence);
int plj110_usb_native_ep0_reply(uint64_t ticket, unsigned kind, const void *, uint32_t);
/* Same gate, asynchronous cancellation only. Never releases an accepted
 * native request or authorizes a callback/count without terminal evidence. */
int plj110_usb_native_ep0_cancel(uint64_t ticket, int error);
/* Sole USB worker only. Offline/reset never retire unconfirmed IN bytes as
 * success. A claimed event and its bytes stay stable until gate ack. */
void plj110_usb_native_ep0_invalidate(int error);
void plj110_usb_native_ep0_poll(unsigned available);
/* Sole worker rearm guard; includes pending events and physical PIO state. */
int plj110_usb_native_ep0_rearm_ready(void);
void plj110_usb_native_control_notify(void);
#ifdef __cplusplus
}
#endif
#endif
