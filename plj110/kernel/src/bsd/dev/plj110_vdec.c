/* Safe host front end only. MT6993 rv_v2 VCP boot/IPI/MM-SMMU provider is
 * not present yet. Without it ready/profiles stay zero and no job is sent. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/file_internal.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <miscfs/devfs/devfs.h>
#include "plj110_vdec.h"
#include "../../../../hevc/hevc_bitstream.c"
extern int plj110_early_is(void);
extern int plj110_arg(const char *, int);
LCK_GRP_DECLARE(vdec_group, "plj110-vdec");
LCK_MTX_DECLARE(vdec_lock, &vdec_group);
static struct plj110_vdec_status status = { .version = PLJ110_VDEC_VERSION };
static struct plj110_vdec_platform platform;
static struct plj110_vdec_session_ops session_ops;
#include "plj110_vdec_dma.inc"
#include "plj110_vdec_memory.inc"
#include "plj110_vdec_smmu.inc"
#include "plj110_vdec_shared.inc"
#include "plj110_vdec_control.inc"
static bool vdec_proving;
#include "plj110_vdec_provider.inc"
#include "plj110_vdec_integrate.inc"

int plj110_vdec_register_platform(const struct plj110_vdec_platform *p)
{
    if (!p || p->version != PLJ110_VDEC_VERSION || !p->decode || !p->release ||
        p->prerequisites != PLJ110_VDEC_REQUIRED ||
        !(p->profiles & PLJ110_VDEC_MAIN) ||
        (p->profiles & ~(PLJ110_VDEC_MAIN | PLJ110_VDEC_MAIN10)) ||
        !p->max_width || !p->max_height || p->max_width > PLJ110_HEVC_MAX_DIM ||
        p->max_height > PLJ110_HEVC_MAX_DIM) return EINVAL;
    if (p->sessions && (p->sessions->capabilities != PLJ110_VDEC_SESSION_REQUIRED ||
        !p->sessions->max_pending || p->sessions->max_pending > PLJ110_VDEC_MAX_PENDING ||
        !p->sessions->create || !p->sessions->submit || !p->sessions->receive ||
        !p->sessions->drain || !p->sessions->destroy)) return EINVAL;
    lck_mtx_lock(&vdec_lock);
    int e = status.mode != 2 ? EPERM : (vdec_proving || platform.version) ? EBUSY : 0;
    if (!e) {
        platform = *p;
        if (p->sessions) { session_ops = *p->sessions; platform.sessions = &session_ops; }
        status.prerequisites = p->prerequisites; status.profiles = p->profiles;
        status.max_width = p->max_width; status.max_height = p->max_height;
        status.generation++; status.ready = 1; status.last_errno = 0;
        printf("PLJ110 VDEC: provider registered profiles=0x%x max=%ux%u generation=%llu ready=1\n", status.profiles, status.max_width, status.max_height, status.generation);
    }
    lck_mtx_unlock(&vdec_lock);
    return e;
}
int plj110_vdec_autoload_available(void)
{
    lck_mtx_lock(&vdec_lock);
    int ready = status.mode == 2 && status.ready == 1 && status.generation &&
        status.prerequisites == PLJ110_VDEC_REQUIRED &&
        (status.profiles & PLJ110_VDEC_MAIN) &&
        !(status.profiles & ~(PLJ110_VDEC_MAIN | PLJ110_VDEC_MAIN10)) &&
        status.max_width && status.max_height &&
        status.max_width <= PLJ110_HEVC_MAX_DIM && status.max_height <= PLJ110_HEVC_MAX_DIM &&
        platform.sessions && session_ops.capabilities == PLJ110_VDEC_SESSION_REQUIRED &&
        session_ops.max_pending && session_ops.max_pending <= PLJ110_VDEC_MAX_PENDING;
    lck_mtx_unlock(&vdec_lock);
    return ready;
}
static int span(uint64_t address, uint32_t bytes)
{
    return address && bytes && address <= UINT64_MAX - bytes;
}
static int frame_valid(const struct plj110_hevc_config *c, const struct plj110_vdec_frame *f)
{
    unsigned bpp = c->bit_depth == 10 ? 2 : 1;
    if (!f->completion || !f->cookie || (f->flags & ~PLJ110_VDEC_FULL_RANGE) ||
        f->format != (bpp == 2 ? PLJ110_VDEC_P010 : PLJ110_VDEC_NV12) ||
        f->coded_width < c->coded_width || f->coded_height < c->coded_height ||
        f->coded_width > PLJ110_HEVC_MAX_DIM || f->coded_height > PLJ110_HEVC_MAX_DIM ||
        (f->coded_width & 1) || (f->coded_height & 1) ||
        f->width != c->width || f->height != c->height ||
        f->crop_x != c->crop_x || f->crop_y != c->crop_y) return EIO;
    for (unsigned i = 0; i < 2; i++) {
        const struct plj110_vdec_plane *p = &f->plane[i];
        uint32_t rows = f->coded_height >> i;
        if (!p->data || p->reserved || p->stride < f->coded_width * bpp ||
            p->stride > PLJ110_HEVC_MAX_DIM * 2 + 4096 ||
            p->bytes < (uint64_t)p->stride * rows ||
            p->bytes > PLJ110_VDEC_MAX_OUTPUT ||
            (uintptr_t)p->data > UINTPTR_MAX - p->bytes) return EIO;
    }
    return 0;
}
static int decode(struct plj110_vdec_picture *r)
{
    struct plj110_vdec_picture in = {
        .version = PLJ110_VDEC_VERSION, .generation = r->generation,
        .config_address = r->config_address, .input_address = r->input_address,
        .output_address = r->output_address, .config_bytes = r->config_bytes,
        .input_bytes = r->input_bytes, .output_capacity = r->output_capacity
    };
    if (memcmp(r, &in, sizeof(in)) || !span(in.config_address, in.config_bytes) ||
        !span(in.input_address, in.input_bytes) || !span(in.output_address, in.output_capacity) ||
        in.config_bytes > PLJ110_HEVC_MAX_CONFIG || in.input_bytes > PLJ110_HEVC_MAX_INPUT ||
        in.output_capacity > PLJ110_VDEC_MAX_OUTPUT) return EINVAL;
    uint8_t *cfg = NULL, *input = NULL, *bs = NULL;
    size_t bs_bytes = 0;
    struct plj110_vdec_frame frame = {0};
    struct plj110_hevc_config c;
    int e = 0;
    status.requests++;
    if (!status.ready) { e = ENXIO; goto done; }
    if (in.generation != status.generation) { e = ESTALE; goto done; }
    cfg = kalloc_data(in.config_bytes, Z_WAITOK);
    input = kalloc_data(in.input_bytes, Z_WAITOK);
    if (!cfg || !input) { e = ENOMEM; goto done; }
    /* Snapshot before parsing or output, so overlapping user spans cannot
     * change already validated headers/lengths. Never hand user VAs to VCP. */
    e = copyin((user_addr_t)in.config_address, cfg, in.config_bytes);
    if (!e) e = copyin((user_addr_t)in.input_address, input, in.input_bytes);
    if (!e) e = plj110_hevc_config_parse(cfg, in.config_bytes, &c);
    if (e) goto done;
    if (!(status.profiles & (1u << c.decoder_profile)) ||
        c.coded_width > status.max_width || c.coded_height > status.max_height) {
        e = ENOTSUP; goto done;
    }
    uint32_t row = c.width * (c.bit_depth == 10 ? 2 : 1);
    uint32_t out_bytes = row * c.height * 3 / 2;
    if (in.output_capacity < out_bytes) { e = EMSGSIZE; goto done; }
    e = plj110_hevc_idr_annexb(&c, cfg, input, in.input_bytes, NULL, 0, &bs_bytes);
    if (e) goto done;
    bs = kalloc_data(bs_bytes, Z_WAITOK);
    if (!bs) { e = ENOMEM; goto done; }
    e = plj110_hevc_idr_annexb(&c, cfg, input, in.input_bytes, bs, bs_bytes, &bs_bytes);
    if (e) goto done;
    e = platform.decode(&c, bs, (uint32_t)bs_bytes, 5000, &frame);
    /* A START ACK alone is NOT a decoded frame. Reject P01H/HYFBC, incomplete
     * pictures and mismatched crop before any byte is copied to the client. */
    if (!e) e = frame_valid(&c, &frame);
    if (!e) {
        uint64_t offset = 0;
        for (unsigned plane = 0; plane < 2 && !e; plane++) {
            const struct plj110_vdec_plane *p = &frame.plane[plane];
            uint32_t top = c.crop_y >> plane, rows = c.height >> plane;
            for (uint32_t y = 0; y < rows && !e; y++) {
                const uint8_t *src = p->data + (uint64_t)(top + y) * p->stride +
                                     c.crop_x * (c.bit_depth == 10 ? 2 : 1);
                e = copyout(src, (user_addr_t)(in.output_address + offset), row);
                offset += row;
            }
        }
        if (!e) {
            r->output_bytes = out_bytes; r->width = c.width; r->height = c.height;
            r->format = frame.format; r->flags = frame.flags;
            r->completion = frame.completion; status.completed++;
        }
    }
    if (frame.cookie) platform.release(&frame);
    if (e == ETIMEDOUT || e == EIO) {
        status.ready = 0; status.profiles = 0; status.generation++;
        /* Platform owns quarantine; do NOT free physical DMA or reset VCP. */
    }
done:
    if (bs) kfree_data(bs, bs_bytes);
    if (input) kfree_data(input, in.input_bytes);
    if (cfg) kfree_data(cfg, in.config_bytes);
    status.last_errno = e;
    if (e) status.rejected++;
    return e;
}
#include "../../../../hevc/vdec_sessions.inc"
static int vdec_open(dev_t d, int flags, __unused int t, __unused struct proc *p)
{
    uid_t uid = kauth_cred_getuid(kauth_cred_get());
    if ((flags & FWRITE) && (status.mode != 2 || (uid && uid != 501))) return EPERM;
    lck_mtx_lock(&vdec_lock);
    int e = session_open(d);
    lck_mtx_unlock(&vdec_lock);
    return e;
}
static int vdec_close(dev_t d, __unused int f, __unused int t, __unused struct proc *p)
{
    lck_mtx_lock(&vdec_lock);
    struct host_session *s = session_find(d);
    if (s) { session_clear(s); memset(s, 0, sizeof(*s)); }
    lck_mtx_unlock(&vdec_lock);
    return 0;
}
static int vdec_ioctl(dev_t d, u_long cmd, caddr_t data, int flags, __unused struct proc *p)
{
    if (cmd == PLJ110_VDEC_PROVE_CODEC) {
        if (!(flags & FWRITE) || kauth_cred_getuid(kauth_cred_get()) ||
            plj110_arg("plj110_vdec_proof", 0) != 1) return EPERM;
        lck_mtx_lock(&vdec_lock);
        if (status.mode != 2 || platform.version || vprovider_attached || vdec_integrate_done) {
            lck_mtx_unlock(&vdec_lock);
            return EBUSY;
        }
        vdec_integrate_done = vdec_proving = true;
        lck_mtx_unlock(&vdec_lock);
        int result = vdec_codec_proof();
        lck_mtx_lock(&vdec_lock);
        vdec_proving = false;
        status.last_errno = result;
        lck_mtx_unlock(&vdec_lock);
        return result;
    }
    if (cmd != PLJ110_VDEC_GET_STATUS && cmd != PLJ110_VDEC_GET_CAPABILITIES &&
        cmd != PLJ110_VDEC_DECODE_IDR && cmd != PLJ110_VDEC_SESSION_CREATE &&
        cmd != PLJ110_VDEC_SESSION_SUBMIT && cmd != PLJ110_VDEC_SESSION_RECEIVE &&
        cmd != PLJ110_VDEC_SESSION_PEEK && cmd != PLJ110_VDEC_SESSION_ACK &&
        cmd != PLJ110_VDEC_SESSION_DRAIN && cmd != PLJ110_VDEC_SESSION_DESTROY) return ENOTTY;
    if (cmd != PLJ110_VDEC_GET_STATUS && cmd != PLJ110_VDEC_GET_CAPABILITIES) {
        uid_t uid = kauth_cred_getuid(kauth_cred_get());
        if (status.mode != 2 || !(flags & FWRITE) || (uid && uid != 501)) return EPERM;
    }
    /* Native operations are bounded. Clone-minor ownership follows the vnode,
     * not PID/uid: fork/dup keep one shared codec lifetime, last close drains. */
    lck_mtx_lock(&vdec_lock);
    int e = 0;
    if (cmd == PLJ110_VDEC_GET_STATUS) memcpy(data, &status, sizeof(status));
    else if (cmd == PLJ110_VDEC_GET_CAPABILITIES) {
        struct plj110_vdec_capabilities c = { .version = PLJ110_VDEC_VERSION,
            .generation = status.generation };
        if (status.ready && platform.sessions) {
            c.capabilities = session_ops.capabilities | PLJ110_VDEC_OUTPUT_ACK;
            c.max_pending = session_ops.max_pending;
        }
        memcpy(data, &c, sizeof(c));
    } else if (cmd == PLJ110_VDEC_DECODE_IDR) {
        struct plj110_vdec_picture picture;
        memcpy(&picture, data, sizeof(picture));
        e = decode(&picture);
        if (!e) memcpy(data, &picture, sizeof(picture));
    } else e = session_ioctl(d, cmd, data);
    lck_mtx_unlock(&vdec_lock);
    return e;
}
static struct cdevsw vdec_cdev = {
    .d_open = vdec_open, .d_close = vdec_close,
    .d_read = eno_rdwrt, .d_write = eno_rdwrt, .d_ioctl = vdec_ioctl,
    .d_stop = eno_stop, .d_reset = eno_reset, .d_ttys = NULL,
    .d_select = eno_select, .d_mmap = eno_mmap, .d_strategy = eno_strat,
    .d_type = 0
};
void plj110_vdec_init(void)
{
    if (!plj110_early_is()) return;
    int mode = plj110_arg("plj110_vdec", 2); /* default-on; ready/profiles gate hardware */
    if (mode != 1 && mode != 2) return;
    status.mode = (uint32_t)mode;
    int major = cdevsw_add(-1, &vdec_cdev);
    if (major < 0) { status.last_errno = ENXIO; return; }
    if (!devfs_make_node_clone(makedev(major, 0), DEVFS_CHAR, 501, 501, 0600,
                              vdec_clone, "plj110-vdec")) {
        (void)cdevsw_remove(major, &vdec_cdev); status.last_errno = ENOMEM;
    }
    printf("PLJ110 VDEC: mode=%d ready=0; bringup integrator gates hardware writes\n", mode);
    if (mode == 2) vdec_integrate_start(); /* late thread, never blocks root */
}

/* Single-shot diagnostic. Never return a live arena or promote ready. */
static void vprobe_sync(struct plj110_vdec_smmu *s)
{
    /* No writers after the platform fence. WB slices have had no CPU
     * access since publish. Leave shared NC firmware storage untouched. */
    struct plj110_vdec_dma *d = s->arena[1];
    __asm__ volatile("dsb sy" ::: "memory");
    lck_mtx_lock(&d->lock);
    for (unsigned i = 0; i < PLJ110_VDEC_DMA_MAX_SLICES; i++) {
        struct vdma_slice_record *r = &d->slices[i];
        if (r->handle.token && !r->uncached && r->state == PLJ110_VDEC_DMA_DEVICE)
            vdma_slice_flush(d, r);
    }
    lck_mtx_unlock(&d->lock);
}

/* VPROBE transaction */
static struct plj110_vdec_smmu *vprobe_hold;
static uint64_t vprobe_epoch, vprobe_pending;
static unsigned vprobe_claimed, vprobe_ignored;
static void vprobe_irq(uint64_t epoch, uint64_t tag)
{
    if (!tag || epoch != __atomic_load_n(&vprobe_epoch, __ATOMIC_ACQUIRE) ||
        !__atomic_compare_exchange_n(&vprobe_pending, &tag, 0, false,
            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        __atomic_fetch_add(&vprobe_ignored, 1, __ATOMIC_RELAXED);
}

int plj110_vdec_probe_once(const struct plj110_vdec_probe_ops *p, uint64_t tag,
    uint32_t hfrp, uint32_t codec)
{
    struct plj110_mm_smmu_owner_adoption a = {0};
    struct plj110_mm_smmu_regs regs = {0};
    uint32_t h = UINT32_MAX, c = UINT32_MAX;
    uint64_t end;
    int off = 0;
    if (!p || !tag || !hfrp || !codec || !p->grant || !p->subscribe ||
        !p->unsubscribe || !p->submit || !p->fence) return EINVAL;
    if (__atomic_exchange_n(&vprobe_claimed, 1, __ATOMIC_ACQ_REL)) return EBUSY;
    int e = p->grant(p->ctx, PLJ110_MM_SMMU_HFRP_SID, PLJ110_MM_SMMU_CODEC_SID, &a, &regs);
    if (!e && (!a.epoch || !a.power_token || !a.authority.enter ||
        !a.authority.guard || !a.authority.leave)) e = EPERM;
    if (!e) e = plj110_vdec_smmu_start(&a, &regs, hfrp, codec, &vprobe_hold);
    if (e) goto done;
    __atomic_store_n(&vprobe_epoch, a.epoch, __ATOMIC_RELEASE);
    e = p->subscribe(p->ctx, vprobe_irq);
    if (e) goto done;
    clock_interval_to_deadline(1000, 1000000, &end);
    __atomic_store_n(&vprobe_pending, tag, __ATOMIC_RELEASE);
    e = p->submit(p->ctx, vprobe_hold, a.epoch, tag);
    while (!e && __atomic_load_n(&vprobe_pending, __ATOMIC_ACQUIRE)) {
        if (mach_absolute_time() >= end) { e = ETIMEDOUT; break; }
        delay(50);
    }
    if (!e && mach_absolute_time() >= end) e = ETIMEDOUT;
    __atomic_store_n(&vprobe_epoch, 0, __ATOMIC_RELEASE);
    off = p->unsubscribe(p->ctx);
    if (!e) e = off;
    if (e) goto done;
    clock_interval_to_deadline(1000, 1000000, &end);
    for (;;) {
        h = c = UINT32_MAX;
        e = p->fence(p->ctx, a.epoch, tag, &h, &c);
        if (mach_absolute_time() >= end) { e = ETIMEDOUT; break; }
        if (e && e != EAGAIN) break;
        if (!e && !h && !c) { vprobe_sync(vprobe_hold); break; }
        delay(50);
    }
done:
    printf("PLJ110 VDEC probe errno=%d off=%d ignored=%u outstanding=%u/%u retained=%d ready=0\n",
        e, off, __atomic_load_n(&vprobe_ignored, __ATOMIC_RELAXED), h, c, !!vprobe_hold);
    return e;
}
