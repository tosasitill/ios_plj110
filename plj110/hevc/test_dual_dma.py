"""Host fault injection. Compile production rollback, READY failure and display stores."""
from pathlib import Path
import subprocess
import tempfile

dev = Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
control = (dev / 'plj110_vdec_control.inc').read_text()
wire = (dev / 'plj110_vcp_wire.h').read_text()
cold = (dev / 'plj110_vcp_cold_owner.c').read_text()
smmu = (dev / 'plj110_vdec_smmu.inc').read_text()


def part(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


code = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define PLJ110_VCP_RING_DISPLAY_FB 2
#define PLJ110_VCP_BOOT_RESERVED 1
#define PLJ110_VCP_BOOT_RUNNING 2
#define PLJ110_VCP_BOOT_UNAVAILABLE 3
#define PLJ110_VCP_RESIDENCY_HALTED 4
#define PLJ110_MM_POWER_VCP 5
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
struct plj110_vcp_shm_region {uint64_t iova,bytes;};
struct plj110_vcp_bus_status {unsigned phase,released_bitmap,ready_bitmap;uint64_t reset_smc_a0[2];};
static struct {
    int state,bus,retiring,hfrp_published,hfrp_reserved,bound,resources_retired,last_errno,residency;
    uint64_t epoch,power_token;
    struct plj110_vcp_shm_region shared,logger;
} boot;
static int released,stops,halted,reset_error,stop_error;
static int assert_reset(void){return reset_error;}
static void classify(void){boot.residency=halted?4:0;}
#define plj110_mm_power_validate(t,c) 0
#define plj110_vcp_bus_bind(...) 0
#define plj110_vcp_bus_start(...) ETIMEDOUT
static int plj110_vcp_bus_get_status(int b,struct plj110_vcp_bus_status *s){
    s->released_bitmap=released;s->ready_bitmap=released==3?2:0;return 0;
}
static int plj110_vcp_bus_stop(int b){stops++;return stop_error;}
''' + part(cold,'int plj110_vcp_boot_start','struct plj110_vcp_bus *plj110_vcp_boot_bus') + r'''
struct plj110_mm_smmu_install_io {int id;};
struct plj110_vdec_smmu {
    uint64_t magic,epoch,lease[2];int owner,shared,arena[2],installed[2],reserved;
    struct plj110_vdec_smmu *quarantine_next;
};
static struct plj110_vdec_smmu *vsmmu_quarantine;
static int retire_fault,order,freed;
#define kfree_type(t,s) (++freed)
#define plj110_mm_smmu_owner_install_io(o,l,i) ((i)->id=(l),0)
static int plj110_vdec_dma_retire(int a,struct plj110_mm_smmu_install_io *io,int ms){
    assert(a==io->id);order=order*10+a;return a==retire_fault?ETIMEDOUT:0;
}
#define plj110_vdec_shared_discard(p) (*(p)=0,0)
#define plj110_vdec_dma_discard(p) (*(p)=0,0)
#define plj110_mm_smmu_owner_release_lease(o,p) (*(p)=0,0)
''' + part(smmu,'static void vsmmu_quarantine_retain','int plj110_vdec_smmu_bringup') + part(
    wire,'struct plj110_vcp_ring_snapshot {','/* ONE complete') + part(
    control,'static uint32_t vcontrol_load32','static void vcontrol_store64') + part(
    control,'static int vcontrol_pop_display','static int vcontrol_consume_display') + r'''
int main(void){
    for(int i=0;i<7;i++){
        boot=(typeof(boot)){.state=1,.bus=1,.hfrp_reserved=1,.hfrp_published=1,.epoch=9,
            .shared={10,20},.logger={30,40}};
        struct plj110_vdec_smmu s={.magic=1,.reserved=1,.epoch=9,.lease={1,2},
            .arena={1,2},.installed={1,1},.shared=1};
        stops=order=freed=0;vsmmu_quarantine=NULL;
        released=i==0?2:i==1?3:0;stop_error=i==1?EIO:0;
        reset_error=i<2?0:EIO;halted=i!=2;retire_fault=i==3?2:i==4?1:0;
        if(i==5)s.epoch++;
        assert(plj110_vcp_boot_start(&boot.shared,&boot.logger,100)==(i<2?ETIMEDOUT:EIO));
        assert(stops==(i<2) && boot.state==3);
        int e=vsmmu_unwind(&s,100);
        assert(order==((i==3||i==4||i==6)?21:0));
        if(i==6)assert(!e && freed && boot.resources_retired && !s.lease[0] && !s.lease[1]);
        else assert(e && !freed && vsmmu_quarantine==&s && !s.magic && s.shared &&
                    s.lease[0] && s.lease[1] && !boot.resources_retired);
    }
    uint32_t slot[0x1000/4]={0}, *head=slot+0x820/4+63*6,*meta=head+6;
    struct plj110_vcp_ring_snapshot r={2,63,1,2,1,0x100000003ull,0x200000004ull,5,6,7};
    memcpy(head,(uint32_t[]){3,1,4,2,5|(6<<16),7,63,1,2},36);
    for(unsigned i=0;i<9;i++){
        head[i]^=1;uint32_t before[9];memcpy(before,head,36);
        assert(vcontrol_pop_display((void*)slot,&r)==ESTALE && !memcmp(before,head,36));
        head[i]^=1;
    }
    assert(!vcontrol_pop_display((void*)slot,&r) && !meta[0] && meta[1]==1 && meta[2]==1);
    assert(vcontrol_pop_display((void*)slot,&r)==ESTALE);
    r.count=64;assert(vcontrol_pop_display((void*)slot,&r)==EPROTO);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'dual'
    subprocess.run(['cc', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
