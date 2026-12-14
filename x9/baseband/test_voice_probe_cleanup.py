"""Exercise real USIP pin glue with opaque map handles, no EMI samples or audio."""
from pathlib import Path
import subprocess
import tempfile
import unittest

DEV = Path(__file__).resolve().parents[2] / "x9/kernel/src/bsd/dev"


class ProbeCleanup(unittest.TestCase):
    def test_per_call_pin_only(self):
        source = (DEV / "x9_modem.inc").read_text()

        def section(start, end):
            begin = source.index(start)
            return source[begin:source.index(end, begin)]

        code = r"""
#include <assert.h>
#include <stdio.h>
#include <strings.h>
#include "x9_modem_bridge.h"
#include "x9_voice_usip.h"
#include "x9_call_probe.h"
typedef uintptr_t vm_offset_t;
static struct x9_voice_usip x9md_vusip;
static volatile uint32_t *x9md_vusip_map,*x9md_cp_emi;
static struct x9_call_probe x9md_cp;
static int x9md_cp_lock,boot_pin,map_fail;
static unsigned maps,unmaps,samples;
static void lck_mtx_lock(int *lock){assert(!*lock);*lock=1;}
static void lck_mtx_unlock(int *lock){assert(*lock);*lock=0;}
static int sweet_x9_arg(const char *name,int def){
 if(!strcmp(name,"x9_voice_usip"))return boot_pin;
 return !strcmp(name,"x9_call_probe")?1:def;
}
static vm_offset_t ml_io_map_wcomb(vm_offset_t pa,unsigned size){
 assert(pa==0x1000&&size==X9_VOICE_USIP_EXTENT);
 if(map_fail)return 0;
 maps++;return 1; /* deliberately not a usable mapping */
}
static void ml_io_unmap(vm_offset_t token,unsigned size){
 assert(token==1&&size==X9_VOICE_USIP_EXTENT);unmaps++;
}
static void x9md_cp_snapshot(const char *tag,int level){
 assert(x9md_cp_lock&&level==1&&!strcmp(tag,"start"));samples++;
}
""" + section("static volatile uint32_t *x9md_voice_usip_acquire(", "/* ---- call-audio probe") + \
            section("void x9_md_call_probe(unsigned", "static int x9md_smem_init(") + r"""
int main(void){
 assert(!x9_voice_usip_bind(&x9md_vusip,0x1000,X9_VOICE_USIP_EXTENT,0));
 x9_md_call_probe(1,7,3);
 assert(x9md_cp.active&&x9md_cp_emi&&maps==1&&!unmaps&&samples==1);
 x9_md_call_probe_cancel();x9_md_call_probe_cancel();
 assert(!x9md_cp.active&&!x9md_cp.id&&!x9md_cp_emi&&!x9md_vusip.refs&&!x9md_vusip.mapped);
 assert(samples==1&&unmaps==1&&!x9md_cp_lock);
 map_fail=1;x9_md_call_probe(1,7,3);x9_md_call_probe_cancel();
 assert(!x9md_cp.active&&!x9md_cp_emi&&maps==1&&unmaps==1&&samples==2);
 map_fail=0;boot_pin=1;assert(x9md_voice_usip_acquire());
 x9_md_call_probe(1,7,3);assert(x9md_vusip.refs==2&&maps==2);
 x9_md_call_probe_cancel();
 assert(!x9md_cp_emi&&x9md_vusip.refs==1&&x9md_vusip.mapped&&unmaps==1&&samples==3);
 x9md_voice_usip_release();assert(unmaps==2&&!x9md_vusip.refs&&!x9md_vusip.mapped);
 return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "probe.c"
            exe = Path(tmp) / "probe"
            src.write_text(code)
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-fsanitize=address,undefined",
                            "-I", str(DEV), str(src), "-o", str(exe)], check=True)
            p = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)


if __name__ == "__main__":
    unittest.main()
