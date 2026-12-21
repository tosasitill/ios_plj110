"""Host error injection for the actual codec-only transaction, no MMIO."""
from pathlib import Path
import subprocess
import tempfile

dev = Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
src = (dev / 'plj110_vdec_integrate.inc').read_text()
code = r'''
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
struct plj110_mm_smmu_owner { int x; } owner;
struct plj110_mm_smmu_regs { int x; };
struct plj110_vdec_smmu { int x; } arena;
static int fail, calls;
static int step(int n){calls=calls*10+n;return n==fail?n:0;}
static int plj110_mm_vdec_open(struct plj110_mm_smmu_owner **o,
 struct plj110_mm_smmu_regs *r,uint64_t *e,uint64_t *p){
 *o=&owner;*e=1;*p=2;return step(1);
}
static int plj110_vdec_smmu_bringup(struct plj110_mm_smmu_owner *o,
 struct plj110_mm_smmu_regs *r,uint64_t e,uint64_t p,unsigned h,unsigned c,
 unsigned ms,struct plj110_vdec_smmu **out){
 assert(o==&owner && e==1 && p==2 && !h && c==16777216 && ms==1000);
 if(fail!=2)*out=&arena;
 return step(2);
}
static int plj110_vdec_smmu_teardown(struct plj110_vdec_smmu **s,unsigned ms){
 assert(*s==&arena && ms==1000);return step(3);
}
static int plj110_mm_vdec_close(struct plj110_mm_smmu_owner *o){
 assert(o==&owner);return step(4);
}
''' + src[src.index('static int vdec_integrate_gate'):src.index('/* ---- hardware.clock')] + r'''
int main(void){
 int expected[]={1234,1,124,123,1234};
 for(fail=0;fail<5;fail++){
  calls=0;assert(vdec_codec_proof()==fail);assert(calls==expected[fail]);
 }
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'proof'
    subprocess.run(['cc','-x','c','-','-o',exe],input=code,text=True,check=True)
    subprocess.run([exe],check=True,stdout=subprocess.DEVNULL)
