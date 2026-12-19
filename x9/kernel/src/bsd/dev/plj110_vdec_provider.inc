/* Included by plj110_vdec.c after plj110_vdec_control.inc: provider
 * session/task layer. See plj110_vdec_provider.h for the ownership contract.
 * Serialized by vdec_lock at the ioctl front end (one bounded request at
 * a time); session state here assumes that serialization. */
#include "plj110_vdec_provider.h"

#define VPROVIDER_MAX_OUTPUTS 16u
struct vprovider_session {
    struct plj110_vdec_control *control;
    struct plj110_vdec_memory *memory;
    struct plj110_hevc_config config;
    uint8_t *parameter_sets;      /* Annex-B VPS/SPS/PPS, prepended once */
    uint32_t parameter_bytes;
    uint64_t tokens[PLJ110_VDEC_MAX_PENDING];
    uint32_t pending;
    uint64_t sequence;            /* submission order, never PTS/POC */
    uint32_t outputs;             /* registered output buffers */
    bool started;                 /* first AU (with parameter sets) sent */
    bool draining;
    bool faulted;                 /* latched: no new jobs after hard error */
};
static struct plj110_vdec_provider_context vprovider_ctx;
static bool vprovider_attached;
static uint32_t vprovider_next_context = 1;

int plj110_vdec_provider_attach(const struct plj110_vdec_provider_context *ctx)
{
    if (!ctx || !ctx->bus || !ctx->shared || !ctx->hfrp || !ctx->codec ||
        !ctx->hardware.clock || !ctx->hardware.wait ||
        !ctx->hardware.qualify_start ||
        !ctx->completion.poll || !ctx->completion.drain ||
        !ctx->completion.release_frame || !ctx->layout ||
        !ctx->max_pending || ctx->max_pending > PLJ110_VDEC_MAX_PENDING)
        return EINVAL;
    lck_mtx_lock(&vdec_lock);
    int e = vprovider_attached ? EBUSY : 0;
    if (!e) { vprovider_ctx = *ctx; vprovider_attached = true; }
    lck_mtx_unlock(&vdec_lock);
    return e;
}

static void vprovider_session_teardown(struct vprovider_session *s)
{
    /* Quiesce joins the control service pump; discard only succeeds after
     * physical STOPPED + retired domains. On failure the objects stay
     * retained (quarantine) rather than freeing live DMA. */
    if (s->control) {
        (void)plj110_vdec_control_quiesce(s->control);
        if (plj110_vdec_control_discard(&s->control))
            printf("PLJ110 VDEC provider: control retained for quarantine\n");
    }
    if (s->memory && plj110_vdec_memory_discard(&s->memory))
        printf("PLJ110 VDEC provider: memory ledger retained for quarantine\n");
    if (s->parameter_sets)
        kfree_data(s->parameter_sets, s->parameter_bytes);
    kfree_type(struct vprovider_session, s);
}

static int vprovider_create_catalog(const struct plj110_hevc_config *config,
    const uint8_t *parameter_sets, uint32_t bytes, uint32_t deadline_ms,
    void **out)
{
    /* bytes==0 is the one-shot IDR path: the host gate already prepended
     * the parameter sets to the Annex-B job. */
    if (!vprovider_attached || !config || !out ||
        (bytes && !parameter_sets))
        return ENXIO;
    *out = NULL;
    struct vprovider_session *s =
        kalloc_type(struct vprovider_session, Z_WAITOK | Z_ZERO);
    if (!s) return ENOMEM;
    s->config = *config;
    s->parameter_bytes = bytes;
    if (bytes) {
        s->parameter_sets = kalloc_data(bytes, Z_WAITOK);
        if (!s->parameter_sets) { kfree_type(struct vprovider_session, s); return ENOMEM; }
        memcpy(s->parameter_sets, parameter_sets, bytes);
    }

    struct plj110_vcp_init init;
    int e = plj110_vdec_memory_create(vprovider_ctx.hfrp, vprovider_ctx.codec,
                                  vprovider_next_context++, &s->memory, &init);
    if (!e)
        e = plj110_vdec_control_create(vprovider_ctx.bus, vprovider_ctx.shared,
                                   s->memory, &vprovider_ctx.hardware,
                                   &s->control);
    struct plj110_vcp_init_result init_result;
    struct plj110_vcp_bus_call_log call;
    if (!e)
        e = plj110_vdec_control_init(s->control, deadline_ms, &init_result, &call);
    /* Register the DPB/output pool before the first START: firmware in
     * INPUT_DRIVEN_PUT_FRM mode takes output buffers via a005. Pool size
     * covers DPB + reorder + in-flight, bounded by control record limit. */
    uint32_t plane_count = 0, plane_bytes[2] = { 0, 0 };
    if (!e)
        e = vprovider_ctx.layout(vprovider_ctx.layout_cookie, config,
                                 &plane_count, plane_bytes);
    if (!e && (plane_count < 1 || plane_count > 2 || !plane_bytes[0] ||
               (plane_count == 2 && !plane_bytes[1]) ||
               (plane_count == 1 && plane_bytes[1])))
        e = EINVAL;
    uint32_t pool = config->max_dpb + config->max_reorder + 2;
    if (pool < 4) pool = 4;
    if (pool > VPROVIDER_MAX_OUTPUTS) pool = VPROVIDER_MAX_OUTPUTS;
    for (uint32_t i = 0; !e && i < pool; i++) {
        struct plj110_vcp_output_notification note;
        e = plj110_vdec_control_register_output(s->control, plane_count,
                                            plane_bytes, deadline_ms,
                                            &note, &call);
        if (!e) s->outputs++;
    }
    if (e) { vprovider_session_teardown(s); return e; }
    *out = s;
    return 0;
}

static int vprovider_create(const struct plj110_hevc_config *config,
    const uint8_t *parameter_sets, uint32_t bytes, uint32_t deadline_ms,
    void **out)
{
    if (!bytes) return EINVAL;
    return vprovider_create_catalog(config, parameter_sets, bytes,
                                    deadline_ms, out);
}

static int vprovider_submit(void *opaque, const struct plj110_hevc_config *config,
    const uint8_t *annexb, uint32_t bytes, uint64_t token,
    uint32_t deadline_ms)
{
    struct vprovider_session *s = opaque;
    if (!s || !config || !annexb || !bytes || !token) return EINVAL;
    if (s->faulted) return EIO;
    if (s->draining) return EBUSY;
    if (s->pending >= vprovider_ctx.max_pending) return EAGAIN;
    for (uint32_t i = 0; i < s->pending; i++)
        if (s->tokens[i] == token) return EEXIST;
    /* First AU carries the parameter-set catalog ahead of the picture;
     * later AUs are self-contained samples from the host gate. */
    const uint8_t *job = annexb;
    uint32_t job_bytes = bytes;
    uint8_t *combined = NULL;
    if (!s->started) {
        job_bytes = s->parameter_bytes + bytes;
        combined = kalloc_data(job_bytes, Z_WAITOK);
        if (!combined) return ENOMEM;
        memcpy(combined, s->parameter_sets, s->parameter_bytes);
        memcpy(combined + s->parameter_bytes, annexb, bytes);
        job = combined;
    }
    struct plj110_vcp_start_result result;
    struct plj110_vcp_bus_call_log call;
    int e = plj110_vdec_control_decode_start(s->control, job, job_bytes,
                                         job_bytes, 0, s->sequence + 1, 0,
                                         deadline_ms, &result, &call);
    if (combined) kfree_data(combined, job_bytes);
    if (e == EBUSY) return e; /* before reservation: not accepted, retryable */
    if (e) { s->faulted = true; return e; }
    s->started = true;
    s->sequence++;
    s->tokens[s->pending++] = token;
    return 0;
}

static int vprovider_receive(void *opaque, uint32_t deadline_ms,
    struct plj110_vdec_frame *frame, uint64_t *token, uint32_t *result_flags)
{
    struct vprovider_session *s = opaque;
    if (!s || !frame || !token || !result_flags) return EINVAL;
    if (!s->pending && !s->draining) return EAGAIN;
    /* Service reverse/async packets, then ask the owner's proven
     * completion path. No frame is synthesized here. */
    struct plj110_vcp_bus_call_log call;
    int e = plj110_vdec_control_service(s->control,
                                    deadline_ms ? deadline_ms : 1, &call);
    if (e && e != EBUSY) { s->faulted = true; return e; }
    e = vprovider_ctx.completion.poll(vprovider_ctx.completion.cookie,
                                      s->control, deadline_ms, frame,
                                      token, result_flags);
    if (e) return e; /* EAGAIN / ENODATA pass through unchanged */
    uint32_t i = 0;
    while (i < s->pending && s->tokens[i] != *token) i++;
    if (i == s->pending || !frame->cookie || !frame->completion ||
        (*result_flags & ~PLJ110_VDEC_OUTPUT_DROPPED)) {
        /* Completion evidence does not match an accepted token: fault the
         * session rather than delivering an unowned frame. */
        vprovider_ctx.completion.release_frame(
            vprovider_ctx.completion.cookie, frame);
        memset(frame, 0, sizeof(*frame));
        s->faulted = true;
        return EIO;
    }
    s->tokens[i] = s->tokens[--s->pending];
    return 0;
}

static int vprovider_drain(void *opaque, uint32_t deadline_ms)
{
    struct vprovider_session *s = opaque;
    if (!s) return EINVAL;
    if (s->faulted) return EIO;
    int e = vprovider_ctx.completion.drain(vprovider_ctx.completion.cookie,
                                           s->control, deadline_ms);
    if (!e) s->draining = true;
    else if (e != EBUSY) s->faulted = true;
    return e;
}

static void vprovider_destroy(void *opaque)
{
    if (opaque) vprovider_session_teardown(opaque);
}

static void vprovider_release(struct plj110_vdec_frame *frame)
{
    if (frame && frame->cookie)
        vprovider_ctx.completion.release_frame(
            vprovider_ctx.completion.cookie, frame);
    if (frame) memset(frame, 0, sizeof(*frame));
}

/* One-shot independent IDR through the same session machinery: create,
 * submit, drain, receive exactly one output, destroy. */
static int vprovider_decode(const struct plj110_hevc_config *config,
    const uint8_t *annexb, uint32_t bytes, uint32_t deadline_ms,
    struct plj110_vdec_frame *frame)
{
    /* Parameter sets are already prepended by the host IDR gate. */
    void *opaque = NULL;
    int e = vprovider_create_catalog(config, NULL, 0, deadline_ms, &opaque);
    if (e) return e;
    e = vprovider_submit(opaque, config, annexb, bytes, 1, deadline_ms);
    if (!e) e = vprovider_drain(opaque, deadline_ms);
    uint64_t token = 0;
    uint32_t flags = 0;
    if (!e) e = vprovider_receive(opaque, deadline_ms, frame, &token, &flags);
    if (!e && (flags & PLJ110_VDEC_OUTPUT_DROPPED)) {
        vprovider_release(frame);
        e = EIO;
    }
    vprovider_destroy(opaque);
    return e;
}

static const struct plj110_vdec_session_ops vprovider_session_ops = {
    .capabilities = PLJ110_VDEC_SESSION_REQUIRED,
    .max_pending = 0, /* filled from context at register time */
    .create = vprovider_create,
    .submit = vprovider_submit,
    .receive = vprovider_receive,
    .drain = vprovider_drain,
    .destroy = vprovider_destroy,
};

int plj110_vdec_provider_register(void)
{
    if (!vprovider_attached) return ENXIO;
    if (vprovider_ctx.prerequisites != PLJ110_VDEC_REQUIRED) return ENOTSUP;
    static struct plj110_vdec_session_ops ops;
    ops = vprovider_session_ops;
    ops.max_pending = vprovider_ctx.max_pending;
    struct plj110_vdec_platform platform = {
        .version = PLJ110_VDEC_VERSION,
        .prerequisites = vprovider_ctx.prerequisites,
        .profiles = vprovider_ctx.profiles,
        .max_width = vprovider_ctx.max_width,
        .max_height = vprovider_ctx.max_height,
        .decode = vprovider_decode,
        .release = vprovider_release,
        .sessions = &ops,
    };
    return plj110_vdec_register_platform(&platform);
}
