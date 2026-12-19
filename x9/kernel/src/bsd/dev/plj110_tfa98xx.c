/* Independent packed-container reader: no struct bitfields/unaligned casts.
 * OPPO's CRC uses total size, despite the misleading header size comment.
 * This is deliberately only register-prefix configuration. Probus speaker
 * DSP payloads/calibration remain unsupported; prefix success is NOT READY.
 */
#if defined(KERNEL)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "plj110_pa_native.h"
#else
#include <errno.h>
#include <string.h>
#endif
#include "plj110_tfa98xx.h"
struct image {const uint8_t *p;uint32_t n,min;};
static uint16_t le16(const uint8_t *p){return (uint16_t)((uint16_t)p[0]|((uint16_t)p[1]<<8));}
static uint32_t le32(const uint8_t *p)
{return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static int range(const struct image *c,uint32_t off,uint32_t bytes)
{return off>=c->min && off<=c->n && bytes<=c->n-off?0:EINVAL;}
static uint32_t tfa_crc32(const uint8_t *p,uint32_t n)
{
    uint32_t crc=~0u;
    for(uint32_t i=0;i<n;i++) {
        crc^=p[i];for(unsigned b=0;b<8;b++)crc=(crc>>1)^(0xedb88320u&(0u-(crc&1u)));
    }
    return ~crc;
}
static int string_at(const struct image *c,uint32_t d,char name[64])
{
    uint32_t off=d&0xffffffu;if((d>>24)!=3 || range(c,off,1))return EINVAL;
    for(unsigned i=0;i<64;i++) {
        if(range(c,off+i,1))return EINVAL;
        uint8_t ch=c->p[off+i];
        if(!ch){name[i]=0;return i?0:EINVAL;}
        if(ch<32 || ch>126)return EINVAL;name[i]=(char)ch;
    }
    return EINVAL;
}
/* Selected list items are all validated before bus access. Opaque file/patch
 * descriptors are bounded but not executed or interpreted as firmware-ready. */
static int item(const struct image *c,uint32_t d)
{
    uint32_t type=d>>24,off=d&0xffffffu;
    if(type==2)return range(c,off,5); /* reg8,valueLE16,maskLE16 */
    if(type==16) {
        if(range(c,off,4))return EINVAL;
        uint16_t field=le16(c->p+off+2);unsigned width=(field&15)+1,pos=(field>>4)&15;
        return width+pos<=16?0:EINVAL;
    }
    if(type==4 || type==5) {
        if(range(c,off,8))return EINVAL;
        char name[64];if(string_at(c,le32(c->p+off),name))return EINVAL;
        return range(c,off+8,le32(c->p+off+4));
    }
    if(type==3){char name[64];return string_at(c,d,name);}
    if(type==6 || type==17)return 0; /* data-less marker/default */
    if(type>=29 || type==0 || type==1)return EINVAL;
    /* Other command types remain opaque, and are never passed to MMIO/I2C. */
    return range(c,off,1);
}
static int list(const struct image *c,uint32_t off,int profile,uint32_t *prefix,uint32_t *opaque)
{
    uint32_t head=profile?8u:12u;
    if(range(c,off,head))return EINVAL;
    uint32_t count=c->p[off];
    if(profile) {
        if(!count || le16(c->p+off+2)!=0x1234)return EINVAL;count--;
    }
    if(range(c,off+head,count*4))return EINVAL;
    int leading=1;*prefix=*opaque=0;
    for(uint32_t i=0;i<count;i++) {
        uint32_t d=le32(c->p+off+head+i*4),type=d>>24;
        if(!profile && type==1){leading=0;continue;} /* separately parsed profile */
        int e=item(c,d);if(e)return e;
        if((type==2 || type==16) && leading)(*prefix)++;
        else {leading=0;(*opaque)++;}
    }
    return 0;
}
int plj110_tfa_select_profile(const void *data,uint32_t size,const char *name,struct plj110_tfa_profile *out)
{
    if(!data || !name || !out || !*name || size<54 || size>PLJ110_TFA_CONTAINER_MAX)return EINVAL;
    const uint8_t *p=data;
    if(p[0]!='P' || p[1]!='M' || (p[2]!='1' && p[2]!='3') || p[3]!='_' ||
       p[4]!='0' || p[5]!='1' || le32(p+6)!=size || le16(p+40)!=2)return EINVAL;
    uint32_t crc=tfa_crc32(p+14,size-14);if(crc!=le32(p+10))return EBADMSG;
    /* Only ndev descriptors are required by the actual tfaContGetDevList. */
    struct image c={p,size,54};struct plj110_tfa_profile result;memset(&result,0,sizeof(result));
    result.crc=crc;unsigned seen=0;
    for(unsigned i=0;i<2;i++) {
        uint32_t d=le32(p+46+i*4),off=d&0xffffffu;
        if((d>>24)!=0 || range(&c,off,12))return EINVAL;
        unsigned slave=p[off+2];/* Container bus is a transport-kind flag, NOT Linux adapter number:
         * tfaRunStartup skips I2C when dev->bus != 0. Physical I2C6 belongs
         * to the board lease, never to this untrusted descriptor field. */
        if(p[off+1]!=0 || (slave!=0x34 && slave!=0x35))return ENXIO;
        unsigned idx=slave-0x34;if(seen&(1u<<idx))return EINVAL;seen|=1u<<idx;
        result.device_offset[idx]=off;
        if(string_at(&c,le32(p+off+8),result.device_name[idx]))return EINVAL;
        uint32_t prefix,opaque;int e=list(&c,off,0,&prefix,&opaque);if(e)return e;
        uint32_t count=p[off];unsigned found=0;
        for(uint32_t k=0;k<count;k++) {
            uint32_t pd=le32(p+off+12+k*4),po=pd&0xffffffu;
            if((pd>>24)!=1)continue;
            if(range(&c,po,8))return EINVAL;
            char profile_name[64];if(string_at(&c,le32(p+po+4),profile_name))return EINVAL;
            uint32_t pp,op;e=list(&c,po,1,&pp,&op);if(e)return e;
            if(!strcmp(profile_name,name)) {
                if(found++)return EINVAL;
                result.profile_offset[idx]=po;result.prefix_items[idx]=prefix+pp;
                result.opaque_items[idx]=opaque+op;
                memcpy(result.profile_name[idx],profile_name,strlen(profile_name)+1);
            }
        }
        if(!found)return ENOENT;
    }
    *out=result;return 0;
}
static int patch(const struct image *c,uint32_t d,uint8_t *reg,uint16_t *mask,uint16_t *value)
{
    uint32_t off=d&0xffffffu;
    if((d>>24)==2){*reg=c->p[off];*value=le16(c->p+off+1);*mask=le16(c->p+off+3);}
    else {
        uint16_t f=le16(c->p+off+2);unsigned width=(f&15)+1,pos=(f>>4)&15;
        *reg=(uint8_t)(f>>8);*mask=(uint16_t)(((1u<<width)-1u)<<pos);
        *value=(uint16_t)(le16(c->p+off)<<pos);
    }
    *value&=*mask;
    /* Shared conservative exclusions for 72/73/74. This is NOT a positive
     * per-revision whitelist: allow_patch still must reject every unknown
     * CSR/action, even if it is outside these known side-effect regions. */
    if(!*mask || *reg==3 || (*reg==0 && (*mask&0x181bu)) ||
       (*reg==1 && (*mask&0xc000u)) || (*reg==5 && (*mask&0x1c00u)) ||
       (*reg==0x50 && (*mask&0x2000u)) ||
       (*reg==0xb1 && (*mask&0x0200u)) || (*reg==0xc0 && (*mask&6u)) ||
       (*reg>=0x10 && *reg<=0x1f) || (*reg>=0x40 && *reg<=0x47) ||
       (*reg>=0x70 && *reg<=0x7f) || (*reg>=0xa0 && *reg<=0xaf) ||
       *reg>=0xf0)return EPERM;
    return 0;
}
static int check_prefix_image(const struct image *c,const struct plj110_tfa_profile *p,
                              struct plj110_tfa_prefix_check *s)
{
    for(unsigned i=0;i<2;i++)for(unsigned profile=0;profile<2;profile++) {
        uint32_t off=profile?p->profile_offset[i]:p->device_offset[i];
        unsigned n=c->p[off]-(profile?1u:0u),head=profile?8u:12u;
        for(unsigned k=0;k<n;k++) {
            uint32_t d=le32(c->p+off+head+k*4);
            if((d>>24)!=2 && (d>>24)!=16)break;
            uint8_t reg;uint16_t mask,value;int e=patch(c,d,&reg,&mask,&value);
            if(e) {
                s->device=i;s->profile=profile;s->descriptor=k;
                s->reg=reg;s->mask=mask;s->value=value;s->error=(uint32_t)e;
                return e;
            }
            s->checked[i]++;
        }
    }
    return 0;
}
int plj110_tfa_check_register_prefix(const void *data,uint32_t bytes,const char *name,
                                struct plj110_tfa_prefix_check *s)
{
    if(!s)return EINVAL;memset(s,0,sizeof(*s));s->version=1;
    s->device=s->profile=s->descriptor=s->reg=UINT32_MAX;
    struct plj110_tfa_profile p;int e=plj110_tfa_select_profile(data,bytes,name,&p);
    if(!e) {
        struct image c={data,bytes,54};e=check_prefix_image(&c,&p,s);
    }
    s->error=(uint32_t)e;return e;
}
#if defined(KERNEL)
static int valid_bus(const struct plj110_tfa_bus *b)
{
    if(!b || b->version!=1 || b->verified!=PLJ110_TFA_BUS_REQUIRED || !b->read16 ||
       !b->write16 || !b->allow_patch)return EINVAL;
    for(unsigned i=0;i<2;i++) {
        if(!plj110_pa_native_revision_supported(b->expected_revision[i]))return ENOTSUP;
    }
    return 0;
}
/* These action bits are common to all three admitted families. Never RMW
 * an observed 1, even when it lies outside the requested patch mask. */
static uint16_t action_mask(uint8_t reg)
{return reg==0?2u:reg==0x50?0x2000u:0;}
static int identity(const struct plj110_tfa_bus *b,unsigned i,struct plj110_tfa_status *s)
{
    uint16_t rev=0;int e=b->read16(b->context,(uint8_t)(0x34+i),3,&rev);
    s->revision_verified&=~(1u<<i);s->muted&=~(1u<<i);
    if(!e) {
        s->revision[i]=rev;
        if(rev!=b->expected_revision[i])e=ENXIO;
        else s->revision_verified|=1u<<i;
    }
    return e;
}
static int mute_one(const struct plj110_tfa_bus *b,unsigned i,struct plj110_tfa_status *s)
{
    uint16_t old=0,check=0;int e=b->read16(b->context,(uint8_t)(0x34+i),0,&old);
    /* AMPE=0x0030 in all three confirmed family2 field tables. The
     * set_mute_nodsp callback itself is a no-op; AMPE readback is essential.
     * I2CR=0x0010 is an auto-clear action, NOT an ordinary preserved bit. */
    if(!e){s->sysctrl[i]=old;if(old&action_mask(0))e=EBUSY;}
    uint16_t wanted=(uint16_t)(old&~(8u|action_mask(0)));
    if(!e && (old&8)) {
        s->mute_attempts[i]++; /* a failed/timed-out write may have landed */
        s->mute_uncertain|=1u<<i;
        e=b->write16(b->context,(uint8_t)(0x34+i),0,wanted);
    }
    if(!e)e=b->read16(b->context,(uint8_t)(0x34+i),0,&check);
    if(!e){s->sysctrl[i]=check;if(check!=wanted)e=EIO;}
    if(!e)s->mute_uncertain&=~(1u<<i);
    return e;
}
static int mute_both(const struct plj110_tfa_bus *b,struct plj110_tfa_status *s)
{
    int first=0;s->muted=0;
    for(unsigned i=0;i<2;i++) {
        /* Do not reissue a possibly landed mute write on final cleanup.
         * Keep its uncertainty and the physical lease for real reset. */
        if(s->mute_uncertain&(1u<<i)) {if(!first)first=EBUSY;continue;}
        /* Never write unknown silicon even on the failure cleanup path. */
        if(!(s->revision_verified&(1u<<i)) || s->revision[i]!=b->expected_revision[i]) {
            if(!first)first=ENXIO;continue;
        }
        /* Revalidate previously known silicon immediately before cleanup.
         * A failed initial identity read is NOT retried or authorized here. */
        int e=identity(b,i,s);if(!e)e=mute_one(b,i,s);
        if(!e)s->muted|=1u<<i;else if(!first)first=e;
    }
    if(first && !s->mute_error)s->mute_error=(uint32_t)first;
    if(first)s->poisoned=1;return first;
}
static int confirm_pair(const struct plj110_tfa_bus *b,struct plj110_tfa_status *s)
{
    int first=0;
    for(unsigned i=0;i<2;i++) {
        uint16_t control=0;int e=identity(b,i,s);
        if(!e)e=b->read16(b->context,(uint8_t)(0x34+i),0,&control);
        if(!e) {
            s->sysctrl[i]=control;
            if(control&(8u|action_mask(0)))e=EBUSY;
            else s->muted|=1u<<i;
        }
        if(e && !first)first=e;
    }
    if(first)s->poisoned=1;return first;
}
int plj110_tfa_probe_and_mute(const struct plj110_tfa_bus *b,struct plj110_tfa_status *s)
{
    if(!s)return EINVAL;memset(s,0,sizeof(*s));int e=valid_bus(b);if(e){s->error=(uint32_t)e;return e;}
    int first=0;
    for(unsigned i=0;i<2;i++) {
        int r=b->read16(b->context,(uint8_t)(0x34+i),3,&s->revision[i]);
        if(!r && s->revision[i]!=b->expected_revision[i])r=ENXIO;
        if(!r)s->revision_verified|=1u<<i;
        if(r && !first)first=r;
    }
    int muted=mute_both(b,s);e=first?first:muted;
    if(!e)e=confirm_pair(b,s);s->error=(uint32_t)e;return e;
}
static int prefix(const struct plj110_tfa_bus *b,const struct image *c,unsigned i,uint32_t off,
                  int profile,struct plj110_tfa_status *s,int apply)
{
    unsigned n=c->p[off]-(profile?1u:0u),head=profile?8u:12u;
    for(unsigned k=0;k<n;k++) {
        uint32_t d=le32(c->p+off+head+k*4);if((d>>24)!=2 && (d>>24)!=16)break;
        uint8_t reg;uint16_t mask,value;int e=patch(c,d,&reg,&mask,&value);if(e)return e;
        e=b->allow_patch(b->context,b->expected_revision[i],reg,mask,value);if(e)return e;
        if(apply) {
            /* Bounded by the two container list counts. No status/IRQ reads:
             * those may clear sticky faults on 73/74. ID and SYSCTRL only.
             * The immutable rail/reset/policy lease is still mandatory. */
            e=confirm_pair(b,s);if(e)return e;
            uint16_t old=0,check=0,wanted=0;
            e=b->read16(b->context,(uint8_t)(0x34+i),reg,&old);
            if(!e && ((old&action_mask(reg)) || (reg==0 && (old&8))))e=EBUSY;
            if(!e) {
                wanted=(uint16_t)(((old&~mask)|(value&mask))&~action_mask(reg));
                s->write_attempts[i]++; /* timed-out write may have landed */
                e=b->write16(b->context,(uint8_t)(0x34+i),reg,wanted);
            }
            if(!e)e=b->read16(b->context,(uint8_t)(0x34+i),reg,&check);
            /* Do not accept an unrelated field change as our RMW result. */
            if(!e && check!=wanted)e=EIO;
            if(e){s->poisoned=1;return e;}s->applied[i]++;
        }
    }
    return 0;
}
int plj110_tfa_apply_register_prefix(const struct plj110_tfa_bus *b,const void *data,uint32_t bytes,
    const char *name,struct plj110_tfa_status *s)
{
    if(!s)return EINVAL;memset(s,0,sizeof(*s));struct plj110_tfa_profile plan;
    int e=valid_bus(b);if(!e)e=plj110_tfa_select_profile(data,bytes,name,&plan);
    struct image c={data,bytes,54};
    struct plj110_tfa_prefix_check guard={0};
    if(!e)e=check_prefix_image(&c,&plan,&guard);
    /* Preflight BOTH full prefixes before the first write. Blob and policy
     * must be immutable/leased for this serialized call; never user mappings. */
    for(unsigned i=0;!e && i<2;i++) {
        e=prefix(b,&c,i,plan.device_offset[i],0,s,0);
        if(!e)e=prefix(b,&c,i,plan.profile_offset[i],1,s,0);
    }
    if(e){s->error=(uint32_t)e;return e;}
    e=plj110_tfa_probe_and_mute(b,s);
    for(unsigned i=0;!e && i<2;i++) {
        e=prefix(b,&c,i,plan.device_offset[i],0,s,1);
        if(!e)e=prefix(b,&c,i,plan.profile_offset[i],1,s,1);
    }
    if(!e)e=confirm_pair(b,s);
    if(e)s->poisoned=1; /* cleanup cannot erase a partial prefix/policy error */
    /* No unmute API and no rollback of trigger/MTP writes. Prefix failure
     * retains the board lease for a real hardware-reset recovery. */
    int muted=mute_both(b,s);if(!e)e=muted;
    if(!e)e=confirm_pair(b,s);s->error=(uint32_t)e;return e;
}
#endif
