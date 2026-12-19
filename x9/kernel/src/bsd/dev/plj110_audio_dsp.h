/* MTK audio_ipi wire codec, documented by OPPO audio_messenger_ipi.h and
 * audio_playback_msg_id.h. Explicit bytes avoid C bitfield/padding ABI bugs.
 * This is a codec, not ADSP boot, mailbox ownership, or a ready indication. */
#ifndef PLJ110_AUDIO_DSP_H
#define PLJ110_AUDIO_DSP_H
#include <stdint.h>
#define PLJ110_DSP_HEADER 16u
#define PLJ110_DSP_PAYLOAD_MAX 96u
#define PLJ110_DSP_MESSAGE_MAX 112u
#define PLJ110_DSP_DMA_INFO_BYTES 56u /* reserve16, hal16, rw_idx4, size4, wb16 */
#define PLJ110_DSP_READBACK_INFO_BYTES 16u /* LE32 capacity, LE32 size, LE64 bus */
enum { PLJ110DSPOnly, PLJ110DSPPayload, PLJ110DSPDMA };
enum { PLJ110DSPBypass, PLJ110DSPNeedAck, PLJ110DSPAckBack, PLJ110DSPDirect };
enum {
    PLJ110DSPOpen = 1, PLJ110DSPClose = 2, PLJ110DSPPrepare = 3, PLJ110DSPHWParam = 4,
    PLJ110DSPRingShare = 8, PLJ110DSPHWFree = 9, PLJ110DSPDLCopy = 10,
    PLJ110DSPStart = 15, PLJ110DSPStop = 16
};
struct plj110_dsp_message {
    uint8_t scene, source, target, type, ack;
    uint16_t id;
    uint32_t param1, param2;
    uint8_t payload[PLJ110_DSP_PAYLOAD_MAX];
};
#ifdef __cplusplus
extern "C" {
#endif
/* Return 0 or errno. DMA encoding admits ONLY the region-index form:
 * legacy opaque dma_addr in reserve[0..7], rest of reserve/hal/writeback
 * zero, 128B-aligned rw_idx, data_size=param1>1. The legacy token is NOT a
 * DMA address or a pointer that decode may dereference.
 * Decode preserves the 56B byte descriptor, never dereferences addresses.
 * Encoding/decoding grants NO physical-region or DMA-send authorization. */
int plj110_dsp_encode(const struct plj110_dsp_message *, void *, uint32_t *length);
int plj110_dsp_decode(const void *, uint32_t length, struct plj110_dsp_message *);
/* Match ACK against the one outstanding serialized request. No invented
 * transaction token: MTK matches task/message, so timeout must quarantine
 * that mailbox session before another identical request can be issued. */
int plj110_dsp_ack_matches(const struct plj110_dsp_message *request,
                       const struct plj110_dsp_message *reply);
/* GET_BUF aud_data_t byte codec, shared by kernel and own-code iOS callers.
 * Encode starts data_size at zero. Decode verifies the exact ORIGINAL bus
 * and capacity before accepting bounded data_size; never dereference the
 * reply address. Zero size is representable, not a calibration result.
 * Exact 16B only. Failure leaves output unchanged; decode output must not
 * alias input. This codec grants no ownership/cache/write-completion right. */
int plj110_dsp_readback_encode(uint64_t bus,uint32_t capacity,void *,uint32_t bytes);
int plj110_dsp_readback_decode(const void *,uint32_t bytes,uint64_t bus,
                           uint32_t capacity,uint32_t *data_size);
#ifdef __cplusplus
}
#endif
#endif
