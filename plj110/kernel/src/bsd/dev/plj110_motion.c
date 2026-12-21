/* SCP motion admission. The ALS worker is the ONLY mailbox/power owner.
 * LIST gain is units per m/s^2; preserve raw evidence and convert to 16.16 g
 * with integer arithmetic (standard gravity 9.80665, no kernel FP).
 * No external/diagnostic injection API and no local sensor register writes. */
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include "../../iokit/Kernel/arm/PLJ110Motion.h"
#include "../../iokit/Kernel/arm/PLJ110Heading.h"
static LCK_GRP_DECLARE(motion_group, "plj110_motion");
static LCK_MTX_DECLARE(motion_lock, &motion_group);
static struct plj110_motion_sample motion_sample;
static struct plj110_motion_status motion_state = {
 .version=PLJ110_MOTION_ABI, .bytes=sizeof(struct plj110_motion_status),
 .requested_us=20000, .applied_us=20000
};
static uint64_t motion_last_time;
static int motion_valid;
static uint32_t motion_le32(const uint8_t *p)
{ return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24; }
int plj110_motion_init(void)
{
 lck_mtx_lock(&motion_lock);
 int e=motion_state.error; /* idempotent: accel/gyro/compass share it */
 if (!e) {
  motion_state.active=motion_state.desired=1;
  motion_state.configured=motion_state.enabled=motion_valid=0;
  motion_last_time=0;
 }
 lck_mtx_unlock(&motion_lock); return e;
}
void plj110_motion_shutdown(void)
{
 lck_mtx_lock(&motion_lock);
 motion_state.active=motion_state.desired=motion_valid=0;
 /* The shared worker still owes a DISABLE ACK if the stream was enabled. */
 lck_mtx_unlock(&motion_lock);
}
int plj110_motion_set_interval(uint32_t us)
{
 if (us<10000 || us>1000000) return EINVAL;
 lck_mtx_lock(&motion_lock);
 int e=!motion_state.active?ENXIO:motion_state.error;
 if (!e) motion_state.requested_us=us;
 lck_mtx_unlock(&motion_lock); return e;
}
void plj110_motion_copy_status(struct plj110_motion_status *out)
{
 if (!out) return;
 lck_mtx_lock(&motion_lock); *out=motion_state;
 out->pending=out->configured && !out->error &&
     (out->desired!=out->enabled ||
      (out->desired && out->requested_us!=out->applied_us));
 lck_mtx_unlock(&motion_lock);
}
int plj110_motion_copy_sample(struct plj110_motion_sample *out)
{
 if (!out) return EINVAL;
 lck_mtx_lock(&motion_lock);
 int e=motion_state.error?motion_state.error:!motion_state.active?ENXIO:
     !motion_state.enabled || !motion_valid?ENOENT:0;
 if (!e) *out=motion_sample;
 lck_mtx_unlock(&motion_lock);
 if (!e) {
  uint64_t now=mach_absolute_time(),age;
  if (now<out->host_time) return ERANGE;
  absolutetime_to_nanoseconds(now-out->host_time,&age);
  if (age>PLJ110_MOTION_MAX_AGE_NS) e=ETIMEDOUT;
 }
 return e;
}
int plj110_motion_native_configure(const void *info,unsigned n)
{
 const uint8_t *p=info;
 if (!p || n!=PLJ110_MOTION_INFO_BYTES) return EINVAL;
 if (p[0]!=PLJ110_MOTION_MTK_TYPE || !motion_le32(p+4)) return EBADMSG;
 lck_mtx_lock(&motion_lock);
 int e=!motion_state.active?ENXIO:motion_state.error;
 if (!e) {
  motion_state.gain=motion_le32(p+4); motion_state.configured=1;
  motion_valid=0; motion_last_time=0;
 }
 lck_mtx_unlock(&motion_lock); return e;
}
void plj110_motion_native_control(uint32_t enabled,uint32_t us,int e)
{
 lck_mtx_lock(&motion_lock);
 /* Never clear a previous transport fault with a late successful ACK. */
 if (!motion_state.error) motion_state.error=e;
 motion_state.enabled=motion_state.error?0:enabled;
 if (!motion_state.error) motion_state.applied_us=us;
 if (motion_state.error || !enabled || !motion_state.desired) motion_valid=0;
 lck_mtx_unlock(&motion_lock);
 printf("PLJ110 MOTION: %s ACK interval=%u errno=%d (not DATA)\n",enabled?"ENABLE":"DISABLE",us,e);
}
static void vector_disconnect_all(int);
void plj110_motion_native_disconnect(int e)
{
 lck_mtx_lock(&motion_lock);
 vector_disconnect_all(e);
 motion_state.error=e?e:EPIPE;
 motion_state.configured=motion_state.enabled=motion_valid=0;
 lck_mtx_unlock(&motion_lock);
}
int plj110_motion_native_data(const void *record,unsigned n)
{
 const uint8_t *p=record;
 if (!p || n!=PLJ110_MOTION_DATA_BYTES) return EINVAL;
 lck_mtx_lock(&motion_lock);
 int e=motion_state.error?motion_state.error:
     !motion_state.active || !motion_state.configured ||
     !motion_state.enabled || !motion_state.desired?EAGAIN:0;
 uint64_t t=motion_le32(p+4)|(uint64_t)motion_le32(p+8)<<32;
 struct plj110_motion_sample s={.version=PLJ110_MOTION_ABI,.bytes=sizeof(s)};
 if (!e && (p[0]!=PLJ110_MOTION_MTK_TYPE || p[1]!=0)) e=ENOTSUP;
 if (!e && (p[2]>3 || !t || t>>63)) e=ERANGE;
 if (!e && t<=motion_last_time) e=EALREADY;
 for (unsigned i=0;!e && i<3;i++) {
  s.raw[i]=(int32_t)motion_le32(p+12+4*i);
  /* Reduce 100000/980665 by 5 before multiplication: even INT32_MIN
   * remains inside int64_t. Rejecting +/-32g AFTER an overflowing product
   * would not protect admission from a malformed FIFO record. */
  int64_t v=-(int64_t)s.raw[i]*65536*20000;
  int64_t den=(int64_t)motion_state.gain*196133;
  v=v<0?-((-v+den/2)/den):(v+den/2)/den;
  /* Reject malformed values outside the accelerometer's +/-32 g bound. */
  if (v>32*65536 || v<-(32*65536)) e=ERANGE;
  else s.fixed_g[i]=(int32_t)v;
 }
 if (!e) {
  s.sequence=motion_sample.sequence+1; s.host_time=mach_absolute_time();s.scp_time=t;
  motion_sample=s;motion_last_time=t;motion_valid=1;motion_state.accepted++;
 } else motion_state.rejected++;
 lck_mtx_unlock(&motion_lock);return e;
}

/* Gyro (MTK 4, gain units per rad/s) and mag (MTK 2, gain units per uT)
 * share the accel admission rules: real LIST gain, ENABLE ACK before DATA,
 * monotonic SCP time, bounded values, stale expiry. Desired follows the
 * accel stream (one motion client set); intervals match accel's. */
struct plj110_vector_channel {
 uint32_t type; int32_t bound_fixed;
 struct plj110_vector_sample sample;
 struct plj110_vector_status state;
 uint64_t last_time; int valid;
};
static struct plj110_vector_channel vector_channels[2] = {
 { .type=PLJ110_MAG_MTK_TYPE, .bound_fixed=1000*65536,
   .state={ .version=PLJ110_MOTION_ABI, .bytes=sizeof(struct plj110_vector_status),
            .type=PLJ110_MAG_MTK_TYPE, .requested_us=20000, .applied_us=20000 } },
 { .type=PLJ110_GYRO_MTK_TYPE, .bound_fixed=40*65536,
   .state={ .version=PLJ110_MOTION_ABI, .bytes=sizeof(struct plj110_vector_status),
            .type=PLJ110_GYRO_MTK_TYPE, .requested_us=20000, .applied_us=20000 } },
};
static void vector_disconnect_all(int e)
{ /* motion_lock held by caller */
 for (unsigned i=0;i<2;i++) {
  vector_channels[i].state.error=e?e:EPIPE;
  vector_channels[i].state.configured=vector_channels[i].state.enabled=0;
  vector_channels[i].valid=0;
 }
}
static struct plj110_vector_channel *vector_channel(uint32_t type)
{
 for (unsigned i=0;i<2;i++) if (vector_channels[i].type==type) return &vector_channels[i];
 return NULL;
}
int plj110_vector_native_configure(uint32_t type,const void *info,unsigned n)
{
 const uint8_t *p=info; struct plj110_vector_channel *c=vector_channel(type);
 if (!c || !p || n!=PLJ110_MOTION_INFO_BYTES) return EINVAL;
 if (p[0]!=type || !motion_le32(p+4)) return EBADMSG;
 lck_mtx_lock(&motion_lock);
 int e=!motion_state.active?ENXIO:c->state.error;
 if (!e) { c->state.gain=motion_le32(p+4); c->state.configured=1;
           c->state.active=c->state.desired=1; c->valid=0; c->last_time=0; }
 lck_mtx_unlock(&motion_lock); return e;
}
void plj110_vector_native_control(uint32_t type,uint32_t enabled,uint32_t us,int e)
{
 struct plj110_vector_channel *c=vector_channel(type); if (!c) return;
 lck_mtx_lock(&motion_lock);
 if (!c->state.error) c->state.error=e;
 c->state.enabled=c->state.error?0:enabled;
 if (!c->state.error) c->state.applied_us=us;
 if (c->state.error || !enabled) c->valid=0;
 lck_mtx_unlock(&motion_lock);
 printf("PLJ110 VECTOR type=%u %s ACK interval=%u errno=%d (not DATA)\n",
     type,enabled?"ENABLE":"DISABLE",us,e);
}
int plj110_vector_native_data(const void *record,unsigned n)
{
 const uint8_t *p=record;
 if (!p || n!=PLJ110_MOTION_DATA_BYTES) return EINVAL;
 struct plj110_vector_channel *c=vector_channel(p[0]);
 if (!c) return ENOTSUP;
 lck_mtx_lock(&motion_lock);
 int e=c->state.error?c->state.error:
     !motion_state.active || !c->state.configured || !c->state.enabled?EAGAIN:0;
 uint64_t t=motion_le32(p+4)|(uint64_t)motion_le32(p+8)<<32;
 struct plj110_vector_sample s={.version=PLJ110_MOTION_ABI,.bytes=sizeof(s),
     .type=c->type,.accuracy=p[2]};
 if (!e && p[1]!=0) e=ENOTSUP;
 if (!e && (p[2]>3 || !t || t>>63)) e=ERANGE;
 if (!e && t<=c->last_time) e=EALREADY;
 for (unsigned i=0;!e && i<3;i++) {
  s.raw[i]=(int32_t)motion_le32(p+12+4*i);
  int64_t v=(int64_t)s.raw[i]*65536;
  int64_t den=c->state.gain;
  v=v<0?-((-v+den/2)/den):(v+den/2)/den;
  if (v>c->bound_fixed || v<-c->bound_fixed) e=ERANGE;
  else s.fixed[i]=(int32_t)v;
 }
 if (!e) {
  s.sequence=c->sample.sequence+1; s.host_time=mach_absolute_time(); s.scp_time=t;
  c->sample=s; c->last_time=t; c->valid=1; c->state.accepted++;
  if (s.sequence==1)
   printf("PLJ110 VECTOR type=%u DATA raw=%d/%d/%d fixed=%d/%d/%d acc=%u\n",
       c->type,s.raw[0],s.raw[1],s.raw[2],s.fixed[0],s.fixed[1],s.fixed[2],s.accuracy);
 } else c->state.rejected++;
 lck_mtx_unlock(&motion_lock); return e;
}
int plj110_vector_copy_sample(uint32_t type,struct plj110_vector_sample *out)
{
 struct plj110_vector_channel *c=vector_channel(type);
 if (!c || !out) return EINVAL;
 lck_mtx_lock(&motion_lock);
 int e=c->state.error?c->state.error:!c->state.enabled || !c->valid?ENOENT:0;
 if (!e) *out=c->sample;
 lck_mtx_unlock(&motion_lock);
 if (!e) {
  uint64_t now=mach_absolute_time(),age;
  if (now<out->host_time) return ERANGE;
  absolutetime_to_nanoseconds(now-out->host_time,&age);
  if (age>PLJ110_MOTION_MAX_AGE_NS) e=ETIMEDOUT;
 }
 return e;
}
void plj110_vector_copy_status(uint32_t type,struct plj110_vector_status *out)
{
 struct plj110_vector_channel *c=vector_channel(type);
 if (!c || !out) return;
 lck_mtx_lock(&motion_lock); *out=c->state;
 out->active=motion_state.active; out->desired=motion_state.desired;
 out->requested_us=motion_state.requested_us;
 out->pending=out->configured && !out->error &&
     (out->desired!=out->enabled ||
      (out->desired && out->requested_us!=out->applied_us));
 lck_mtx_unlock(&motion_lock);
}
int plj110_heading_copy(struct plj110_heading *out)
{
 if (!out) return EINVAL;
 struct plj110_motion_sample a; struct plj110_vector_sample m;
 int e=plj110_motion_copy_sample(&a);
 if (!e) e=plj110_vector_copy_sample(PLJ110_MAG_MTK_TYPE,&m);
 memset(out,0,sizeof(*out));
 out->version=PLJ110_MOTION_ABI; out->bytes=sizeof(*out);
 if (e) return e;
 uint64_t skew=a.host_time>m.host_time?a.host_time-m.host_time:
                                       m.host_time-a.host_time,skew_ns;
 absolutetime_to_nanoseconds(skew,&skew_ns);
 if (skew_ns>100000000ULL) return ETIMEDOUT; /* accel/mag not contemporaneous */
 if (plj110_heading_mdeg(a.fixed_g,m.fixed,&out->heading_mdeg,
        &out->field_ut_fixed)) return ERANGE;
 out->valid=1; out->accuracy=m.accuracy;
 out->accel_sequence=a.sequence; out->mag_sequence=m.sequence;
 out->host_time=a.host_time>m.host_time?a.host_time:m.host_time;
 return 0;
}

static int sysctl_motion_sample SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1,arg2)
 struct plj110_motion_sample s;int e=plj110_motion_copy_sample(&s);
 return e?e:SYSCTL_OUT(req,&s,sizeof(s));
}
static int sysctl_motion_status SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1,arg2)
 struct plj110_motion_status s;plj110_motion_copy_status(&s);
 return SYSCTL_OUT(req,&s,sizeof(s));
}
SYSCTL_PROC(_kern,OID_AUTO,plj110_motion_sample,CTLTYPE_OPAQUE|CTLFLAG_RD|CTLFLAG_LOCKED,
    0,0,sysctl_motion_sample,"S,plj110_motion_sample","PLJ110 real accelerometer ABI; stale DATA returns errno");
SYSCTL_PROC(_kern,OID_AUTO,plj110_motion_status,CTLTYPE_OPAQUE|CTLFLAG_RD|CTLFLAG_LOCKED,
    0,0,sysctl_motion_status,"S,plj110_motion_status","PLJ110 SCP motion admission and matched controls");
static int sysctl_gyro_sample SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1,arg2)
 struct plj110_vector_sample s;
 int e=plj110_vector_copy_sample(PLJ110_GYRO_MTK_TYPE,&s);
 return e?e:SYSCTL_OUT(req,&s,sizeof(s));
}
SYSCTL_PROC(_kern,OID_AUTO,plj110_gyro_sample,CTLTYPE_OPAQUE|CTLFLAG_RD|CTLFLAG_LOCKED,
    0,0,sysctl_gyro_sample,"S,plj110_vector_sample","PLJ110 real gyro 16.16 rad/s; stale DATA returns errno");
static int sysctl_mag_sample SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1,arg2)
 struct plj110_vector_sample s;
 int e=plj110_vector_copy_sample(PLJ110_MAG_MTK_TYPE,&s);
 return e?e:SYSCTL_OUT(req,&s,sizeof(s));
}
SYSCTL_PROC(_kern,OID_AUTO,plj110_mag_sample,CTLTYPE_OPAQUE|CTLFLAG_RD|CTLFLAG_LOCKED,
    0,0,sysctl_mag_sample,"S,plj110_vector_sample","PLJ110 real mag 16.16 uT; stale DATA returns errno");
static int sysctl_heading SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1,arg2)
 struct plj110_heading h;int e=plj110_heading_copy(&h);
 return e?e:SYSCTL_OUT(req,&h,sizeof(h));
}
SYSCTL_PROC(_kern,OID_AUTO,plj110_heading,CTLTYPE_OPAQUE|CTLFLAG_RD|CTLFLAG_LOCKED,
    0,0,sysctl_heading,"S,plj110_heading","PLJ110 tilt-compensated magnetic heading mdeg; invalid returns errno");
static int sysctl_motion_note SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1,arg2)
 char note[192]={0};
 if (!req->newptr) return SYSCTL_OUT(req,note,1);
 uid_t uid=kauth_cred_getuid(kauth_cred_get());
 if (uid!=0 && uid!=501) return EPERM;
 int e=sysctl_handle_string(oidp,note,sizeof(note),req);
 if (e) return e;
 for (unsigned i=0;note[i];i++) if ((uint8_t)note[i]<32 || (uint8_t)note[i]>126) note[i]='?';
 static uint32_t count;
 if (__atomic_fetch_add(&count,1,__ATOMIC_RELAXED)<256) printf("PLJ110 MOTION USER: %s\n",note);
 return 0;
}
SYSCTL_PROC(_kern,OID_AUTO,plj110_motion_note,CTLTYPE_STRING|CTLFLAG_RW|CTLFLAG_ANYBODY|CTLFLAG_LOCKED,
    0,0,sysctl_motion_note,"A","Bounded PLJ110 orientation bridge notes (root/mobile)");
