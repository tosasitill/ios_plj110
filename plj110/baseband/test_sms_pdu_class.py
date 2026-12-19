#!/usr/bin/env python3
"""Focused host regression for SMS-DELIVER message-class decoding."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Messages.inc'
HEADER = ROOT / 'plj110/kernel/src/bsd/dev/plj110_sms_storage.h'


class SmsPduClassTests(unittest.TestCase):
    def test_real_header_decoder(self):
        out = ROOT / 'plj110/out'
        out.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='sms-pdu-class-', dir=out) as tmp:
            source = Path(tmp) / 'test.c'
            binary = Path(tmp) / 'test_sms_pdu_class'
            source.write_text(r'''
#include <assert.h>
#include <stddef.h>
#include "plj110_sms_storage.h"

int main(void) {
    uint8_t submit[] = {2, 0x91, 0x21, 0x41, 0x5a};
    assert(!plj110ms_submit_report(submit, sizeof(submit), 0) && submit[3] == 0x41);
    assert(plj110ms_submit_report(submit, sizeof(submit), 1) && submit[3] == 0x61);
    assert(plj110ms_submit_report(submit, sizeof(submit), 0) && submit[4] == 0x5a);
    assert(submit[0] == 2 && submit[1] == 0x91 && submit[2] == 0x21);
    assert(!plj110ms_submit_report(submit, sizeof(submit) - 1, 1));
    uint8_t empty_smsc[] = {0, 1, 0x33};
    assert(plj110ms_submit_report(empty_smsc, sizeof(empty_smsc), 1) && empty_smsc[1] == 0x21);
    empty_smsc[1] = 2;
    assert(!plj110ms_submit_report(empty_smsc, sizeof(empty_smsc), 1) && empty_smsc[1] == 2);
    assert(!plj110ms_submit_report(NULL, 0, 1));
    assert(plj110ms_submit_retry(submit, sizeof(submit), 0xff));
    assert(submit[3] == 0x65 && submit[4] == 0xff);
    assert(!plj110ms_submit_retry(submit, sizeof(submit), 0x100));
    assert(!plj110ms_submit_retry(submit, sizeof(submit) - 1, 0));
    assert(!plj110ms_submit_retry(empty_smsc, sizeof(empty_smsc), 0));
    assert(submit[0] == 2 && submit[1] == 0x91 && submit[2] == 0x21);
    assert(submit[3] == 0x65 && submit[4] == 0xff);

    uint8_t pdu[24] = {0};
    pdu[1] = 0x04; /* SMS-DELIVER */
    pdu[2] = 2;    /* two address semi-octets */
    pdu[3] = 0x81; /* international, digit semi-octets */
    pdu[4] = 0x21;
    for (unsigned cls = 0; cls <= 3; cls++) {
        pdu[5] = 0x7f;
        pdu[6] = 0x10 | cls;
        assert(plj110ms_pdu_class(pdu, 7) == cls);
    }
    pdu[5] = 0x10;
    pdu[6] = 0x00;
    assert(plj110ms_pdu_class(pdu, 7) == 4);
    assert(plj110ms_pdu_class(pdu, 6) == 6);
    pdu[6] = 0xc8;
    assert(plj110ms_pdu_class(pdu, 7) == 4);

    pdu[2] = 3;
    pdu[4] = 0x21;
    pdu[5] = 0xf3;
    pdu[6] = 0x00;
    pdu[7] = 0xf2;
    assert(plj110ms_pdu_class(pdu, 8) == 2);

    pdu[2] = 10;
    pdu[3] = 0xd0; /* alphanumeric */
    pdu[8] = 0x00;
    pdu[9] = 0x00;
    pdu[10] = 0x11;
    assert(plj110ms_pdu_class(pdu, 11) == 1);

    assert(plj110ms_pdu_class(NULL, 6) == 6);
    assert(plj110ms_pdu_class(pdu, 2) == 6);
    pdu[0] = 12;
    assert(plj110ms_pdu_class(pdu, 3) == 6);
    pdu[0] = 13;
    assert(plj110ms_pdu_class(pdu, 24) == 6);
    pdu[0] = 0;
    pdu[2] = 21;
    assert(plj110ms_pdu_class(pdu, 24) == 6);
    assert(plj110ms_pdu_class(pdu, 5) == 6);
    return 0;
}
''')
            compiler = os.environ.get('CC', shutil.which('clang') or shutil.which('cc'))
            self.assertTrue(compiler, 'host C compiler required')
            subprocess.run([compiler, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-I', str(HEADER.parent), str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_delivery_uses_shared_decoder(self):
        source = SOURCE.read_text()
        self.assertIn('unsigned cls=mti==2?4:plj110ms_pdu_class(in.pdu,in.len);', source)
        self.assertNotIn('plj110m_class(', source)


if __name__ == '__main__':
    unittest.main()
