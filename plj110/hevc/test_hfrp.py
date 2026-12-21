"""Compile real cold owner and pre-START query gates against host shims. No MMIO."""
from pathlib import Path
import subprocess
import tempfile

dev = Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
owner = (dev / 'plj110_vcp_cold_owner.c').read_text()
provider = (dev / 'plj110_vdec_provider.inc').read_text()
code = r'''
#include <assert.h>
#include <stdint.h>
#include <errno.h>
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
enum {PLJ110_MM_POWER_VCP=1, PLJ110_VCP_BOOT_RESERVED=2,
      PLJ110_VCP_RESIDENCY_HALTED=3, PLJ110_VCP_FORMAT_CAPABILITY_ID=0};
struct plj110_vcp_shm_region { uint64_t iova; uint32_t bytes; };
static struct {
    uint64_t power_token,epoch;
    int bus,state,residency,bound,hfrp_reserved,hfrp_published;
    int resources_installed,resources_retired;
    struct plj110_vcp_shm_region shared,logger;
} boot={.power_token=7,.epoch=11,.bus=1,.state=2};
static int power_fault,halted;
static int plj110_mm_power_validate(uint64_t token,int client){
    assert(token==7 && client==1);return power_fault;
}
static void classify(void){boot.residency=halted?3:0;}
''' + owner[owner.index('int plj110_vcp_hfrp_begin'):owner.index('int plj110_vcp_boot_start')] + r'''
struct plj110_vcp_query {
    uint32_t service_id,context_id,capability_id;
    uint64_t instance_token,data_token;
};
struct plj110_vcp_query_result {int firmware_status;};
struct call_log {int ack_matched;};
struct control {struct {int formats_valid;} status;};
static int fault;
static int plj110_vdec_control_query(struct control *c, struct plj110_vcp_query *q,
    unsigned ms,struct plj110_vcp_query_result *r,struct call_log *l){
    assert(q->service_id==1 && q->context_id==12 && q->instance_token==21);
    assert(q->data_token && q->capability_id==0 && ms==3000);
    l->ack_matched=fault!=1;
    c->status.formats_valid=fault!=2;
    r->firmware_status=fault==3;
    return fault==4?ETIMEDOUT:0;
}
''' + provider[provider.index('static uint32_t vprovider_ms'):provider.index('static uint32_t vprovider_next_context')] + r'''
static int query(void){
    int e=0;
    unsigned deadline_ms=5000;
    struct control c;
    struct {struct control *control;} session={&c}, *s=&session;
    struct call_log call;
    struct plj110_vcp_query init={.service_id=1,.context_id=12,.instance_token=21};
''' + provider[provider.index('    if (!e) {\n        /* One cap0'):provider.index('    /* Register the DPB')] + r'''
    return e;
}
int main(void){
    struct plj110_vcp_shm_region a={100,20},b={200,32};
    assert(plj110_vcp_hfrp_commit(11,&a,&b)==EBUSY);
    assert(plj110_vcp_hfrp_begin(12,7)==ESTALE);
    assert(plj110_vcp_hfrp_begin(11,8)==ESTALE);
    assert(plj110_vcp_hfrp_begin(11,7)==EBUSY && !boot.resources_installed);
    halted=1;power_fault=EIO;
    assert(plj110_vcp_hfrp_begin(11,7)==EIO);
    power_fault=0;
    assert(!plj110_vcp_hfrp_begin(11,7) && boot.resources_installed);
    assert(plj110_vcp_hfrp_begin(11,7)==EBUSY);
    assert(plj110_vcp_hfrp_commit(10,&a,&b)==ESTALE);
    assert(!plj110_vcp_hfrp_commit(11,&a,&b) && boot.hfrp_published);
    assert(plj110_vcp_hfrp_commit(11,&b,&a)==EBUSY && boot.shared.iova==100);
    assert(!query());
    for(fault=1;fault<=3;fault++)assert(query()==EPROTO);
    assert(query()==ETIMEDOUT);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'gates'
    subprocess.run(['cc', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
