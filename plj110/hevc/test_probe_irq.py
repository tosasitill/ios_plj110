"""Compile the kernel transaction with a deterministic clock and fake platform."""
from pathlib import Path
import subprocess
import tempfile

dev = Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
api = (dev / 'plj110_vdec_smmu.h').read_text()
src = (dev / 'plj110_vdec.c').read_text()
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#define PLJ110_MM_SMMU_HFRP_SID 160
#define PLJ110_MM_SMMU_CODEC_SID 176
struct plj110_mm_smmu_owner_adoption {
 uint64_t epoch,power_token; struct {int enter,guard,leave;} authority;
};
struct plj110_mm_smmu_regs {int n;};
struct plj110_vdec_smmu {int n;} arena;
static int mode,sub,off,syncs,fences;
static uint64_t now;
static void clock_interval_to_deadline(int a,int b,uint64_t *end){*end=now+3;}
static uint64_t mach_absolute_time(void){return now;}
static void delay(int us){now++;}
static void vprobe_sync(struct plj110_vdec_smmu *s){
 assert(s==&arena && off==1 && fences==2);syncs++;
}
static int plj110_vdec_smmu_start(void *a,void *r,int h,int c,struct plj110_vdec_smmu **out){
 if(mode==2)return ESTALE;
 *out=&arena;return 0;
}
''' + api[api.index('struct plj110_vdec_probe_ops {'):api.index('int plj110_vdec_probe_once')] + src.split('/* VPROBE transaction */')[1] + r'''
static void (*irq)(uint64_t,uint64_t);
static int grant(void *x,uint32_t h,uint32_t c,struct plj110_mm_smmu_owner_adoption *a,
 struct plj110_mm_smmu_regs *r){
 assert(h==160 && c==176);
 *a=(struct plj110_mm_smmu_owner_adoption){7,9,{1,mode!=1,1}};
 return mode==10?EACCES:0;
}
static int reg(void *x,void (*cb)(uint64_t,uint64_t)){
 sub++;irq=cb;irq(7,8);return mode==3?ENXIO:0;
}
static int unreg(void *x){off++;irq(7,8);return mode==6?EIO:0;}
static int submit(void *x,struct plj110_vdec_smmu *s,uint64_t e,uint64_t t){
 assert(sub==1 && s==&arena);
 irq(e-1,t);irq(e,t+1);
 if(mode==4)return EIO;
 if(mode!=5){irq(e,t);irq(e,t);}
 if(mode==11)now+=4;
 return 0;
}
static int fence(void *x,uint64_t e,uint64_t t,uint32_t *h,uint32_t *c){
 assert(off==1 && e==7 && t==8);fences++;
 *h=mode==7; if(mode!=12)*c=mode==8;
 return mode==9?EIO:fences==1?EAGAIN:0;
}
int main(void){
 int expected[]={0,EPERM,ESTALE,ENXIO,EIO,ETIMEDOUT,EIO,ETIMEDOUT,ETIMEDOUT,EIO,EACCES,ETIMEDOUT,ETIMEDOUT};
 struct plj110_vdec_probe_ops p={NULL,grant,reg,unreg,submit,fence};
 for(mode=0;mode<13;mode++){
  vprobe_claimed=vprobe_ignored=now=sub=off=syncs=fences=0;vprobe_hold=NULL;
  assert(plj110_vdec_probe_once(&p,8,1,1)==expected[mode]);
  assert(plj110_vdec_probe_once(&p,8,1,1)==EBUSY);
  assert(syncs==(mode==0) && off==(mode==0 || (mode>=4 && mode!=10)));
  assert(!!vprobe_hold==(mode==0 || (mode>=3 && mode!=10)));
  if(!mode)assert(vprobe_ignored==5);
 }
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'irq'
    subprocess.run(['cc', '-std=c11', '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
