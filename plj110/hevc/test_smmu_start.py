"""Inject each acquisition failure into the actual dual-domain transaction."""
from pathlib import Path
import subprocess
import tempfile

dev = Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
src = (dev / 'plj110_vdec_smmu.inc').read_text()
code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <errno.h>
#define PLJ110_MM_SMMU_HFRP_SID 160
#define PLJ110_MM_SMMU_CODEC_SID 176
#define PLJ110_VDEC_SMMU_HFRP_IOVA 1
#define PLJ110_VDEC_SMMU_CODEC_IOVA 2
#define PLJ110_MM_SMMU_MAX_CHECK_BYTES 0x20000000
#define PLJ110_MM_POWER_VCP 1
#define PLJ110_MM_POWER_VDEC 2
#define PLJ110_VDEC_SMMU_ACCESS 3
struct plj110_mm_smmu_owner {int n;} fake_owner;
struct plj110_mm_smmu_owner_adoption {unsigned power_client,power_token,epoch;};
struct plj110_mm_smmu_regs {int n;};
struct plj110_vcp_shm_region {int n;};
struct plj110_mm_smmu_install_io {unsigned sid;};
struct plj110_vdec_dma_request {
    struct plj110_mm_smmu_regs regs;
    unsigned power_client,epoch,iova,power_token,sid,asid,bytes,access;
};
struct plj110_vdec_dma {unsigned sid;};
struct plj110_vdec_shared {int n;} shared;
static int fail,step,leases,maps,arenas,held,bound;
static int fault(void){return ++step==fail;}
static int bit(unsigned sid){assert(sid==160||sid==176);return sid==160?1:2;}
#define kalloc_type(t,f) (fault()?NULL:calloc(1,sizeof(t)))
#define kfree_type(t,p) free(p)
#define plj110_vcp_boot_power_token() 7
#define plj110_vcp_boot_epoch() 9
#define plj110_mm_smmu_owner_adopt(a,o) (fault()?EIO:(*(o)=&fake_owner,0))
#define plj110_vcp_hfrp_begin(e,p) (fault()?EIO:(held=1,0))
#define plj110_vcp_boot_begin_retire(e) (bound?EBUSY:0)
#define plj110_vcp_boot_resources_retired() (held=0,0)
static int plj110_mm_smmu_owner_lease(void *o,unsigned sid,unsigned e,uint64_t *l,uint32_t *a){
    assert(o==&fake_owner && e==9 && !(leases&bit(sid)));
    if(fault())return EIO;
    leases|=bit(sid);*l=sid;*a=sid+2;return 0;
}
static int plj110_vdec_dma_create(struct plj110_vdec_dma_request *r,struct plj110_vdec_dma **d){
    assert(leases==3 && r->asid==r->sid+2 && r->power_token==7 && r->power_client==1);
    if(fault())return EIO;
    *d=calloc(1,sizeof(**d));(*d)->sid=r->sid;arenas|=bit(r->sid);return 0;
}
#define plj110_vdec_shared_create(h,c,s) (fault()?EIO:(*(s)=&shared,0))
#define plj110_mm_smmu_owner_install_io(o,l,i) (fault()?EIO:((i)->sid=(l),0))
static int plj110_vdec_dma_install(struct plj110_vdec_dma *d,struct plj110_mm_smmu_install_io *i,int ms){
    assert(d->sid==i->sid && arenas==3 && ms==1000);
    if(fault())return EIO;
    maps|=bit(d->sid);return 0;
}
#define plj110_vdec_shared_publish(s,g,l) (assert(maps==3),fault()?EIO:0)
#define plj110_vcp_hfrp_commit(e,g,l) (fault()?EIO:0)
#define plj110_vcp_boot_start(g,l,t) (bound=1,fault()?ETIMEDOUT:0)
#define plj110_vdec_dma_retire(d,i,t) (assert(!bound),maps&=~bit((d)->sid),0)
#define plj110_vdec_shared_discard(s) (assert(!maps),*(s)=NULL,0)
#define plj110_vdec_dma_discard(d) (assert(!maps),arenas&=~bit((*(d))->sid),free(*(d)),*(d)=NULL,0)
#define plj110_mm_smmu_owner_release_lease(o,l) (assert(!(arenas&bit(*(l)))),leases&=~bit(*(l)),*(l)=0,0)
''' + src[src.index('#define VSMMU_MAGIC'):] + r'''
int main(void){
    struct plj110_mm_smmu_owner_adoption a={1,7,9};
    struct plj110_mm_smmu_regs regs={0};
    struct plj110_vdec_smmu *s=NULL;
#define START() plj110_vdec_smmu_start(&a,&regs,16384,16384,&s)
    a.power_token++;assert(START()==ESTALE && !step);a.power_token--;
    for(fail=1;fail<=15;fail++){
        step=0;
        int e=START();
        assert(e && !s);
        if(fail<15)assert(!leases && !maps && !arenas && !held && !vsmmu_quarantine);
        else assert(e==ETIMEDOUT && leases==3 && maps==3 && arenas==3 && held && vsmmu_quarantine);
    }
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'smmu'
    subprocess.run(['cc', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
