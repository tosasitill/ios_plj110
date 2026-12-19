#include "plj110_audio_dsp.h"
#if defined(KERNEL)
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <string.h>
#include <errno.h>
#endif
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t get32(const uint8_t *p)
{ return get16(p) | ((uint32_t)get16(p + 2) << 16); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
int plj110_dsp_encode(const struct plj110_dsp_message *m, void *out, uint32_t *length)
{
    if (!m || !out || !length || m->source > 2 || m->target > 2 || !m->id ||
        m->ack > PLJ110DSPDirect || m->type > PLJ110DSPDMA) return EINVAL;
    if (m->type == PLJ110DSPDMA) {
        if(m->param1<=1 || !(get32(m->payload)|get32(m->payload+4)) ||
           get32(m->payload+36)!=m->param1 ||
           (get32(m->payload+32)&127u))return EINVAL;
        /* HAL and writeback descriptors remain unsupported, even if the
         * caller supplies a plausible physical address. */
        for(unsigned i=0;i<PLJ110_DSP_DMA_INFO_BYTES;i++)
            if(((i>=8 && i<32) || i>=40) && m->payload[i])return ENOTSUP;
    }
    if (m->type == PLJ110DSPPayload && m->param1 > PLJ110_DSP_PAYLOAD_MAX) return EMSGSIZE;
    uint32_t n = PLJ110_DSP_HEADER + (m->type == PLJ110DSPPayload ? m->param1 :
                                 m->type == PLJ110DSPDMA ? PLJ110_DSP_DMA_INFO_BYTES : 0);
    if (*length < n) { *length = n; return EMSGSIZE; }
    uint8_t *p = out;
    memset(p, 0, n); put16(p, 0x8888); p[2] = m->scene;
    p[3] = (uint8_t)(m->source | (m->target << 4)); p[4] = m->type; p[5] = m->ack;
    put16(p + 6, m->id); put32(p + 8, m->param1); put32(p + 12, m->param2);
    if (n > PLJ110_DSP_HEADER) memcpy(p + PLJ110_DSP_HEADER, m->payload, n - PLJ110_DSP_HEADER);
    *length = n; return 0;
}
int plj110_dsp_decode(const void *in, uint32_t n, struct plj110_dsp_message *out)
{
    if (!in || !out || n < PLJ110_DSP_HEADER || n > PLJ110_DSP_MESSAGE_MAX) return EINVAL;
    const uint8_t *p = in;
    if (get16(p) != 0x8888 || (p[3] & 15) > 2 || (p[3] >> 4) > 2 ||
        p[4] > PLJ110DSPDMA || p[5] > PLJ110DSPDirect || !get16(p + 6)) return EINVAL;
    uint32_t size = p[4] == PLJ110DSPPayload ? get32(p + 8) :
                    p[4] == PLJ110DSPDMA ? PLJ110_DSP_DMA_INFO_BYTES : 0;
    if (size > PLJ110_DSP_PAYLOAD_MAX || n != PLJ110_DSP_HEADER + size) return EMSGSIZE;
    struct plj110_dsp_message m;
    memset(&m, 0, sizeof(m));
    m.scene = p[2]; m.source = p[3] & 15; m.target = p[3] >> 4;
    m.type = p[4]; m.ack = p[5]; m.id = get16(p + 6);
    m.param1 = get32(p + 8); m.param2 = get32(p + 12);
    memcpy(m.payload, p + PLJ110_DSP_HEADER, size); *out = m; return 0;
}
int plj110_dsp_ack_matches(const struct plj110_dsp_message *a, const struct plj110_dsp_message *b)
{
    /* OPPO audio_ipi_queue.c check_ack_msg_valid: task_scene + msg_id only.
     * Log 255: the DSP echoes the request header (layers 0x21 unswapped). */
    return a && b && a->ack == PLJ110DSPNeedAck && b->ack == PLJ110DSPAckBack &&
        a->scene == b->scene && a->id == b->id;
}
int plj110_dsp_readback_encode(uint64_t bus,uint32_t capacity,void *out,uint32_t bytes)
{
    if(!out || !bus || !capacity || bus>UINT64_MAX-capacity)return EINVAL;
    if(bytes!=PLJ110_DSP_READBACK_INFO_BYTES)return EMSGSIZE;
    uint8_t *p=out;
    put32(p,capacity);put32(p+4,0);
    put32(p+8,(uint32_t)bus);put32(p+12,(uint32_t)(bus>>32));return 0;
}
int plj110_dsp_readback_decode(const void *in,uint32_t bytes,uint64_t bus,
                           uint32_t capacity,uint32_t *size)
{
    if(!in || !size || !bus || !capacity || bus>UINT64_MAX-capacity)return EINVAL;
    if(bytes!=PLJ110_DSP_READBACK_INFO_BYTES)return EMSGSIZE;
    uintptr_t a=(uintptr_t)in,b=(uintptr_t)size;
    if(a>UINTPTR_MAX-bytes || b>UINTPTR_MAX-sizeof(*size) ||
       (a<b+sizeof(*size) && b<a+bytes))return EINVAL;
    const uint8_t *p=in;
    uint64_t address=get32(p+8)|((uint64_t)get32(p+12)<<32);
    uint32_t n=get32(p+4);
    if(get32(p)!=capacity || address!=bus || n>capacity)return EPROTO;
    *size=n;return 0;
}
