#!/usr/bin/env python3
"""Host compass checks: heading math + gyro/mag admission, no synthetic north."""
import math, os, subprocess, tempfile, unittest
from pathlib import Path
HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
HEADING = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Heading.h'

HARNESS = r'''
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "PLJ110Heading.h"
static int check(const char*n,int32_t a[3],int32_t m[3],int want_mdeg,int tol){
 uint32_t h=999999; int32_t f=0; int rc=plj110_heading_mdeg(a,m,&h,&f);
 if(want_mdeg<0){ if(rc==0){fprintf(stderr,"FAIL %s expected invalid got %u\n",n,h);return 1;}
   printf("PASS %s invalid\n",n); return 0; }
 if(rc){fprintf(stderr,"FAIL %s rc=%d\n",n,rc);return 1;}
 int d=(int)h-want_mdeg; if(d>180000)d-=360000; if(d<-180000)d+=360000;
 if(d>tol||d<-tol){fprintf(stderr,"FAIL %s h=%u want %d\n",n,h,want_mdeg);return 1;}
 printf("PASS %s h=%u field=%d\n",n,h,f); return 0;
}
#define F(x) ((int32_t)((x)*65536))
int main(void){
 /* flat, iOS accel z=-1g; field north+down: mh=25uT, mv=40uT */
 int32_t flat[3]={0,0,F(-1)};
 int32_t north[3]={0,F(25),F(-40)};
 int32_t east[3]={F(-25),0,F(-40)};   /* facing east: north is -x */
 int32_t south[3]={0,F(-25),F(-40)};
 int32_t west[3]={F(25),0,F(-40)};
 int32_t ne[3]={F(-17.678),F(17.678),F(-40)};
 if(check("north",flat,north,0,500))return 1;
 if(check("east",flat,east,90000,500))return 1;
 if(check("south",flat,south,180000,500))return 1;
 if(check("west",flat,west,270000,500))return 1;
 if(check("ne",flat,ne,45000,500))return 1;
 /* pitch top edge up 30deg facing north: up=(0,sin30,cos30) android,
    iOS accel=-up; mag north+down rotated into device frame:
    my=mh*cos30+mv*sin30? field=(0,mh,-mv) world(north,up);
    device y=(0,cos30,sin30) in (north,up) -> my=mh*cos30-mv*sin30... sign
    checked by construction in python-generated values below. */
 int32_t pitch_a[3]={0,F(-0.5),F(-0.866025)};
 int32_t pitch_m[3]={0,F(1.650),F(-47.141)}; /* 25*.866-40*.5, -(25*.5+40*.866) */
 if(check("pitch30-north",pitch_a,pitch_m,0,1000))return 1;
 /* roll right-down 30deg facing north: up=(-sin30,0,cos30) */
 int32_t roll_a[3]={F(0.5),0,F(-0.866025)};
 int32_t roll_m[3]={F(20),F(25),F(-34.641)}; /* mx=mv*sin30, mz=-mv*cos30 */
 if(check("roll30-north",roll_a,roll_m,0,1000))return 1;
 int32_t weak[3]={0,F(1),F(-1)};
 if(check("weak-field",flat,weak,-1,0))return 1;
 int32_t freefall[3]={0,0,0};
 if(check("freefall",freefall,north,-1,0))return 1;
 int32_t vertical[3]={0,F(-1),0}; /* top edge up: heading undefined */
 if(check("vertical",vertical,north,-1,0))return 1;
 puts("ALL PASS"); return 0;
}
'''

class CompassTests(unittest.TestCase):
    def test_heading_math(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d)/'h.c'; src.write_text(HARNESS)
            out = Path(d)/'h'
            cc = os.environ.get('CC','clang')
            cmd=[cc,'-std=c11','-Wall','-Wextra','-Werror','-I',str(HEADING.parent),str(src),'-o',str(out)]
            if os.environ.get('SDKROOT'): cmd[1:1]=['-isysroot',os.environ['SDKROOT']]
            r=subprocess.run(cmd,capture_output=True,text=True)
            self.assertEqual(r.returncode,0,r.stderr)
            r=subprocess.run([str(out)],capture_output=True,text=True)
            print(r.stdout)
            self.assertEqual(r.returncode,0,r.stderr+r.stdout)
            self.assertIn('ALL PASS',r.stdout)
    def test_no_synthetic_heading_paths(self):
        motion=(ROOT/'plj110/kernel/src/bsd/dev/plj110_motion.c').read_text()
        self.assertIn('plj110_heading_mdeg(a.fixed_g,m.fixed',motion)
        self.assertIn('ETIMEDOUT',motion)
        als=(ROOT/'plj110/kernel/src/bsd/dev/plj110_als_scp.inc').read_text()
        self.assertIn('PLJ110_MAG_MTK_TYPE',als)
        self.assertIn('PLJ110_GYRO_MTK_TYPE',als)
        defaults=(ROOT/'plj110/kernel/src/pexpert/arm/pe_serial.c').read_text()
        self.assertIn('{ "plj110_motion", 3 }',defaults)
if __name__=='__main__':
    unittest.main(verbosity=2)
