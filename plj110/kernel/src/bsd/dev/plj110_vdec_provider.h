/* Provider session/task layer: bridges the /dev/plj110-vdec session ioctl ABI
 * (plj110_vdec_session_ops) to the native VCP control instance
 * (plj110_vdec_control_*). This is the decode-session / job-submission lane:
 * session creation, output-pool registration, Annex-B task construction and
 * submission, token journaling, drain and teardown.
 *
 * It does NOT boot VCP, install SMMU mappings, or prove firmware pairing:
 * the platform owner supplies an already-RUNNING bus, the published shared
 * allocation, both installed DMA arenas and the real hardware callbacks.
 * It also does NOT invent frame completion: display-ring consumption and
 * per-buffer CPU retirement are not yet established protocols, so the
 * owner must supply completion operations backed by real evidence. Without
 * them attach/register fail closed and no platform is published, so
 * ready stays 0 and no job is sent. No software decode fallback. */
#ifndef PLJ110_VDEC_PROVIDER_H
#define PLJ110_VDEC_PROVIDER_H
#ifdef KERNEL
#include "plj110_vdec.h"
#include "plj110_vdec_control.h"
struct plj110_vcp_bus;
struct plj110_vdec_shared;
struct plj110_vdec_dma;

/* Completion evidence supplied by the owner once the display/free ring
 * protocol is proven on device. poll() returns one display-order output:
 * 0 with a CPU-owned frame + START timestamp (result_flags may carry
 * PLJ110_VDEC_OUTPUT_DROPPED for a no-pixels retirement, still requiring a
 * genuine completion/cookie), EAGAIN when nothing is ready yet, ENODATA
 * after a completed drain with nothing left. drain() must make every
 * accepted token pollable before ENODATA. release_frame() frees only
 * CPU-owned completed frames previously returned by poll(). For pixels
 * buffer_token is the registered a005 token, distinct from the host token. These must
 * never fabricate pixels, completions or retirement. */
struct plj110_vdec_provider_completion {
    void *cookie;
    int (*poll)(void *cookie, struct plj110_vdec_control *control,
                uint32_t deadline_ms, struct plj110_vdec_frame *frame,
                uint64_t *timestamp, uint32_t *result_flags, uint64_t *buffer_token);
    /* Successful poll holds FW display producer exclusion until this
     * paired callback. Never hold an IRQ spinlock across this interval. */
    void (*finish_poll)(void *, struct plj110_vdec_control *);
    int (*drain)(void *cookie, struct plj110_vdec_control *control,
                 uint32_t deadline_ms);
    void (*release_frame)(void *cookie, struct plj110_vdec_frame *frame);
};

/* Output layout is the native layout owner's decision (plane count and
 * per-plane capacities for register_output), not a guessed NV12/P010
 * stride. Return 0 and fill plane_count (1 or 2) + plane_bytes, or errno. */
struct plj110_vdec_provider_context {
    struct plj110_vcp_bus *bus;          /* already RUNNING */
    struct plj110_vdec_shared *shared;    /* published global allocation */
    struct plj110_vdec_dma *hfrp;        /* installed HFRP arena (SIDa0) */
    struct plj110_vdec_dma *codec;       /* installed codec arena (SIDb0) */
    struct plj110_vdec_control_hardware hardware; /* real clock/wait/qualify */
    struct plj110_vdec_provider_completion completion;
    void *layout_cookie;
    int (*layout)(void *cookie, const struct plj110_hevc_config *config,
                  uint32_t *plane_count, uint32_t plane_bytes[2]);
    /* Owner-proven capability facts for platform registration. These are
     * asserted by the owner only after VCP READY/QUERY_CAP, exact firmware
     * ABI, codec-domain mappings and a real completed hardware decode;
     * this layer never derives them from boot flags. */
    uint32_t prerequisites, profiles, max_width, max_height;
    uint32_t max_pending;            /* 1..PLJ110_VDEC_MAX_PENDING */
};

/* Attach the singleton provider context once. Validates every mandatory
 * callback; a context without completion/layout evidence is rejected so
 * session creation can never half-work. Does not register the platform. */
int plj110_vdec_provider_attach(const struct plj110_vdec_provider_context *);
/* Publish session_ops + one-shot decode to the ioctl front end via
 * plj110_vdec_register_platform(). Requires a prior successful attach and
 * owner-proven prerequisites == PLJ110_VDEC_REQUIRED. */
int plj110_vdec_provider_register(void);
/* Before registration qualify each advertised profile with a real IDR
 * and its exact packed visible NV12/P010 reference (kernel memory only). */
int plj110_vdec_provider_qualify(const uint8_t *cfg, uint32_t cfg_bytes,
    const uint8_t *input, uint32_t bytes, const uint8_t *reference, uint32_t size);
#endif
#endif
