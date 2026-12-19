"""Exercise real USIP pin glue with opaque map handles, no EMI samples or audio."""
from pathlib import Path
import subprocess
import tempfile
import unittest

DEV = Path(__file__).resolve().parents[2] / "plj110/kernel/src/bsd/dev"


class ProbeCleanup(unittest.TestCase):
    def test_per_call_pin_only(self):
        source = (DEV / "plj110_modem.inc").read_text()

        def section(start, end):
            begin = source.index(start)
            return source[begin:source.index(end, begin)]

        code = r"""
#include <assert.h>
#include <stdio.h>
#include <strings.h>
#include "plj110_modem_bridge.h"
#include "plj110_voice_usip.h"
#include "plj110_call_probe.h"
typedef uintptr_t vm_offset_t;
static struct plj110_voice_usip plj110md_vusip;
static volatile uint32_t *plj110md_vusip_map,*plj110md_cp_emi;
static struct plj110_call_probe plj110md_cp;
static int plj110md_cp_lock,boot_pin,map_fail;
static unsigned maps,unmaps,samples;
static void lck_mtx_lock(int *lock){assert(!*lock);*lock=1;}
static void lck_mtx_unlock(int *lock){assert(*lock);*lock=0;}
static int plj110_arg(const char *name,int def){
 if(!strcmp(name,"plj110_voice_usip"))return boot_pin;
 return !strcmp(name,"plj110_call_probe")?1:def;
}
static vm_offset_t ml_io_map_wcomb(vm_offset_t pa,unsigned size){
 assert(pa==0x1000&&size==PLJ110_VOICE_USIP_EXTENT);
 if(map_fail)return 0;
 maps++;return 1; /* deliberately not a usable mapping */
}
static void ml_io_unmap(vm_offset_t token,unsigned size){
 assert(token==1&&size==PLJ110_VOICE_USIP_EXTENT);unmaps++;
}
static void plj110md_cp_snapshot(const char *tag,int level){
 assert(plj110md_cp_lock&&level==1&&!strcmp(tag,"start"));samples++;
}
""" + section("static volatile uint32_t *plj110md_voice_usip_acquire(", "/* ---- call-audio probe") + \
            section("void plj110_md_call_probe(unsigned", "static int plj110md_smem_init(") + r"""
int main(void){
 assert(!plj110_voice_usip_bind(&plj110md_vusip,0x1000,PLJ110_VOICE_USIP_EXTENT,0));
 plj110_md_call_probe(1,7,3);
 assert(plj110md_cp.active&&plj110md_cp_emi&&maps==1&&!unmaps&&samples==1);
 plj110_md_call_probe_cancel();plj110_md_call_probe_cancel();
 assert(!plj110md_cp.active&&!plj110md_cp.id&&!plj110md_cp_emi&&!plj110md_vusip.refs&&!plj110md_vusip.mapped);
 assert(samples==1&&unmaps==1&&!plj110md_cp_lock);
 map_fail=1;plj110_md_call_probe(1,7,3);plj110_md_call_probe_cancel();
 assert(!plj110md_cp.active&&!plj110md_cp_emi&&maps==1&&unmaps==1&&samples==2);
 map_fail=0;boot_pin=1;assert(plj110md_voice_usip_acquire());
 plj110_md_call_probe(1,7,3);assert(plj110md_vusip.refs==2&&maps==2);
 plj110_md_call_probe_cancel();
 assert(!plj110md_cp_emi&&plj110md_vusip.refs==1&&plj110md_vusip.mapped&&unmaps==1&&samples==3);
 plj110md_voice_usip_release();assert(unmaps==2&&!plj110md_vusip.refs&&!plj110md_vusip.mapped);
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
