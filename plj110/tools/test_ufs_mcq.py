import subprocess
import tempfile
import unittest
from pathlib import Path


class Mcq(unittest.TestCase):
    def test_concurrent_publish(self):
        src = (Path(__file__).resolve().parents[1] /
               'kernel/src/bsd/dev/plj110_ufs_mcq.inc').read_text()
        owner = src[src.index('static bool mcq_owned'):src.index('/* Caller holds xq_qlock[q] with interrupts off. Returns entries')]
        fn = src[src.index('static int mcq_expired'):src.index('static void mcq_timeouts')]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'deadline'
            subprocess.run(['cc', '-x', 'c', '-', '-o', exe], check=True,
                           input='''#include <stdint.h>
#include <stdbool.h>
struct mcq_tag {uint8_t busy,queue,done;};
''' + owner + fn + '''
int main(void) {
 struct mcq_tag t={0,3,0};
 if(mcq_owned(&t,3)||mcq_owned(0,0))return 2;
 t.busy=1;
 if(!mcq_owned(&t,3)||mcq_owned(&t,2))return 3;
 t.done=1;
 if(mcq_owned(&t,3))return 4;
 return mcq_expired(99,100,10) || mcq_expired(109,100,10)
     || !mcq_expired(110,100,10);
}
''', text=True)
            subprocess.run([exe], check=True)

    def test_opt_in_before_mmio(self):
        src = (Path(__file__).resolve().parents[1] /
               'kernel/src/bsd/dev/plj110_ufs_mcq.inc').read_text()
        start = src.index('void plj110_ufs_mcq_start(void)')
        gate = src[start:src.index(' int stage=', start)]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'gate'
            subprocess.run(['cc', '-x', 'c', '-', '-o', exe], check=True,
                           input='''#include <stdio.h>
#include <assert.h>
#include <string.h>
static int setting, entered;
static int plj110_arg(const char *key,int fallback){
 assert(!strcmp(key,"plj110_ufs_mcq"));
 return setting==-2 ? fallback : setting;
}
''' + gate + '''
 entered++;
}
int main(void) {
 for(setting=-2;setting<=2;setting++){
  entered=0;
  plj110_ufs_mcq_start();
  assert(entered==(setting==1));
 }
}
''', text=True)
            subprocess.run([exe], check=True, stdout=subprocess.DEVNULL)
