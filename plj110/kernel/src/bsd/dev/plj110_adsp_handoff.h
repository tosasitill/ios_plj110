/* LK -> XNU ADSP shared-memory contract. Native LE, no CPU pointers.
 * Qualification is metadata ONLY: not EMI permission, power, firmware READY,
 * ownership, or a DMA/cache binding. Semantic slots do not expose a Linux
 * enum whose AUDIO index depends on CONFIG_MTK_USB_OFFLOAD. This contract
 * covers the PLJ110 USB-offload layout, including its XHCI reservation. */
#ifndef PLJ110_ADSP_HANDOFF_H
#define PLJ110_ADSP_HANDOFF_H
#include <stdint.h>
#define PLJ110_ADSP_HANDOFF_BYTES 256u
#define PLJ110_ADSP_LAYOUT_VERIFIED 1u
#define PLJ110_ADSP_I2S4_VERIFIED 2u
#define PLJ110_ADSP_PA_RESET_VERIFIED 4u /* SID3 GPIO10/11, active-low, metadata ONLY */
#define PLJ110_ADSP_PA_LEFT_VDD_VERIFIED 8u /* SID5 LNC0_8, LEFT only; not a rail lease */
#define PLJ110_ADSP_CORE_MBOX_VERIFIED 16u /* live FDT links, not a mailbox lease */
#define PLJ110_ADSP_I2S4_PINS 0x6f6e6d6cu
#define PLJ110_ADSP_I2S4_MODES 0x05050505u
#define PLJ110_ADSP_MEM_COUNT 15u
enum { PLJ110ADSPMemLoggerA, PLJ110ADSPMemDebugA, PLJ110ADSPMemIPIA, PLJ110ADSPMemDumpA,
       PLJ110ADSPMemMbrainA, PLJ110ADSPMemLoggerB, PLJ110ADSPMemDebugB, PLJ110ADSPMemIPIB,
       PLJ110ADSPMemDumpB, PLJ110ADSPMemMbrainB, PLJ110ADSPMemC2C, PLJ110ADSPMemPCIE,
       PLJ110ADSPMemL2, PLJ110ADSPMemXHCI, PLJ110ADSPMemAudio };
struct plj110_adsp_mem_block { uint32_t offset, bytes; };
struct plj110_adsp_mbox_layout { uint32_t base, set, clear, reserved; };
struct plj110_adsp_handoff {
    uint32_t version, flags, cores, allocated_bytes;
    uint64_t reserve_base, reserve_bytes;
    struct plj110_adsp_mem_block block[PLJ110_ADSP_MEM_COUNT];
    uint32_t cfg_base[2], cfg_bytes[2];
    struct plj110_adsp_mbox_layout mbox[4];
    uint32_t system_base[2], system_bytes[2];
    /* Optional current-FDT I2SIN4/OUT4 topology, not pad ownership. */
    uint32_t i2s4_pins, i2s4_modes;
};
/* Validate the bounded, proved variant independently at both ends. Zero-size
 * source blocks are skipped (not assigned an address), exactly as in OPPO
 * adsp_mem_device_probe. The final allocation must fit the live grant. */
static inline int plj110_adsp_handoff_valid(const struct plj110_adsp_handoff *h)
{
    const uint32_t sizes[PLJ110_ADSP_MEM_COUNT]={0x80000,0x80000,0x180000,0x400,
        0x400,0x80000,0x80000,0x100000,0x400,0,0x40000,0,0,0x80000,0x852000};
    if(!h)return 0;
    if(h->version!=1 || !(h->flags&PLJ110_ADSP_LAYOUT_VERIFIED) ||
       (h->flags&~(PLJ110_ADSP_LAYOUT_VERIFIED|PLJ110_ADSP_I2S4_VERIFIED|PLJ110_ADSP_PA_RESET_VERIFIED|PLJ110_ADSP_PA_LEFT_VDD_VERIFIED|PLJ110_ADSP_CORE_MBOX_VERIFIED)) || h->cores!=2 ||
       ((h->flags&PLJ110_ADSP_PA_LEFT_VDD_VERIFIED)&&!(h->flags&PLJ110_ADSP_PA_RESET_VERIFIED)) ||
       ((h->flags&PLJ110_ADSP_I2S4_VERIFIED)?
        (h->i2s4_pins!=PLJ110_ADSP_I2S4_PINS || h->i2s4_modes!=PLJ110_ADSP_I2S4_MODES):
        (h->i2s4_pins || h->i2s4_modes)) || h->reserve_base<0x100000000ULL ||
       !h->reserve_bytes || h->reserve_bytes>0x4000000 ||
       ((h->reserve_base|h->reserve_bytes)&0x3fff) ||
       h->reserve_base>0x37fa00000ULL-h->reserve_bytes ||
       h->cfg_base[0]!=0x1a000000 || h->cfg_bytes[0]!=0x5000 ||
       h->cfg_base[1]!=0x1a00a000 || h->cfg_bytes[1]!=0x8000 ||
       h->system_base[0]!=0xe4000000 || h->system_bytes[0]!=0xf00000 ||
       h->system_base[1]!=0xe4f00000 || h->system_bytes[1]!=0x1900000)return 0;
    uint32_t at=0;
    for(unsigned i=0;i<PLJ110_ADSP_MEM_COUNT;i++) {
        if(h->block[i].bytes!=sizes[i])return 0;
        if(!sizes[i]){if(h->block[i].offset)return 0;continue;}
        uint32_t n=(sizes[i]+0xfff)&~0xfffu;
        if(h->block[i].offset!=at || n>h->reserve_bytes-at)return 0;
        at+=n;
    }
    if(h->allocated_bytes!=at)return 0;
    for(unsigned i=0;i<4;i++) {
        uint32_t base=0x1a350000+i*0x10000;
        if(h->mbox[i].base!=base || h->mbox[i].set!=base+0x100 ||
           h->mbox[i].clear!=base+0x10c || h->mbox[i].reserved)return 0;
    }
    return 1;
}
/* OPPO audio_ipi/v4: PHONE_CALL uses B on the two-core board;
 * PHONE_CALL_SUB uses A regardless of the SIM. IPI_A/B are descriptor
 * pools and do not describe the path or buffers of voice PCM. */
enum { PLJ110ADSPPhoneCall = 0, PLJ110ADSPPhoneCallSub = 19 };
struct plj110_adsp_voice_route {
    uint32_t core, tx_mailbox, rx_mailbox, ipi_bytes;
    uint64_t ipi_base;
};

static inline int
plj110_adsp_voice_route(const struct plj110_adsp_handoff *h, uint32_t scene,
    struct plj110_adsp_voice_route *route)
{
    if (!route || !plj110_adsp_handoff_valid(h) ||
        !(h->flags & PLJ110_ADSP_CORE_MBOX_VERIFIED) ||
        (scene != PLJ110ADSPPhoneCall && scene != PLJ110ADSPPhoneCallSub))
        return 0;
    uint32_t core = scene == PLJ110ADSPPhoneCall ? 1 : 0;
    const struct plj110_adsp_mem_block *block =
        &h->block[core ? PLJ110ADSPMemIPIB : PLJ110ADSPMemIPIA];
    *route = (struct plj110_adsp_voice_route){
        .core = core,
        .tx_mailbox = h->mbox[core * 2].base,
        .rx_mailbox = h->mbox[core * 2 + 1].base,
        .ipi_base = h->reserve_base + block->offset,
        .ipi_bytes = block->bytes,
    };
    return 1;
}
#endif
