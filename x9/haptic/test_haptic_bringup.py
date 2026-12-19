"""Run the real bring-up validation with host-only, deterministic I2C results."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest

DRIVER = Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev/plj110_haptic_aw8693xs.inc'

STUBS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static struct { unsigned hw_fault,hw_state,chip_id,gain,f0_millihz; } hs;
static struct { bool configured; } hb;
static unsigned ordinal, fail, busy, warned, writes, hcfg_len, hcfg_diffs;
static char hcfg_log[96];
static int hget(uint8_t r,uint8_t *out){
    switch(r){
    case 0x57: *out=0x93;return 0;
    case 0x58: *out=0x81;return 0;
    case 0x67: *out=0x80;return 0;
    case 0x3f: case 1:
        ordinal++;
        if(ordinal==fail)return EIO;
        *out=ordinal==busy?1:ordinal==warned?0x20:0;
        return 0;
    default:return EINVAL;
    }
}
static int hcfg(uint8_t reg,uint8_t value){(void)reg;(void)value;writes++;return 0;}
static int hcfg_raw(uint8_t reg,uint8_t value){return hcfg(reg,value);}
static int hcfg_bits(uint8_t reg,uint8_t mask,uint8_t value){(void)mask;return hcfg(reg,value);}
static void delay(unsigned n){(void)n;}
"""
CHECK = r"""
int main(int argc,char **argv){
    if(argc!=4)return 1;
    fail=atoi(argv[1]);busy=atoi(argv[2]);warned=atoi(argv[3]);
    int e=hconfigure();
    if(e!=(fail?EIO:busy?EBUSY:0))return 2;
    if(hb.configured!=(e==0))return 3;
    if((fail==1 || fail==2 || busy==1) && writes)return 4;
    if(!e && (ordinal!=4 || !writes))return 5;
    if(warned==4 && hs.hw_fault!=0x20)return 6;
    return 0;
}
"""


class HapticBringupTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        s = DRIVER.read_text()
        state = s[s.index('static unsigned hfault_logs;'):s.index('static int hwait_standby(')]
        configure = s[s.index('static int hconfigure('):s.index('static int hinit_fail(')]
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / 'haptic-status'
        subprocess.run([os.environ.get('CC','cc'), '-x','c','-std=c11','-O2',
                        '-Wall','-Werror',*shlex.split(os.environ.get('CFLAGS','')),
                        '-o',cls.exe,'-'],
                       input=STUBS+state+configure+CHECK, text=True, check=True)

    def scenario(self, fail=0, busy=0, warned=0):
        result = subprocess.run([self.exe,str(fail),str(busy),str(warned)], capture_output=True)
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(b'native I2C5 ready' in result.stdout, not (fail or busy))

    def test_read_failure_never_publishes_ready(self):
        for status_read in range(1,5):
            with self.subTest(status_read=status_read):
                self.scenario(fail=status_read)

    def test_busy_before_and_after(self):
        for state_read in (1,3):
            with self.subTest(state_read=state_read):
                self.scenario(busy=state_read)

    def test_success_and_transient_status_are_distinct_from_read_failure(self):
        for warning in (0,2,4):
            with self.subTest(warning=warning):
                self.scenario(warned=warning)


if __name__ == '__main__':
    unittest.main()
