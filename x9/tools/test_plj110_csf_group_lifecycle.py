#!/usr/bin/env python3
"""Compile the real CSF group lifecycle against a deterministic fake queue."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ARM = HERE.parent / 'kernel/src/iokit/Kernel/arm'


class CsfGroupLifecycleTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which(os.environ.get('CXX', 'c++')), 'host C++ compiler required')
    def test_never_started_and_started_teardown(self):
        compiler = os.environ.get('CXX', shutil.which('c++'))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            iokit = root / 'include/IOKit'
            libkern = root / 'include/libkern'
            iokit.mkdir(parents=True)
            libkern.mkdir(parents=True)
            common = '''
#pragma once
#include <cstddef>
#include <cstdint>
typedef void *task_t;
typedef int IOReturn;
#define kIOReturnSuccess 0
#define kIOReturnBadArgument (-1)
#define kIOReturnBusy (-2)
#define kIOReturnTimeout (-3)
#define kIOReturnIOError (-4)
#define kIOReturnNotReady (-5)
#define kIOReturnNoMemory (-6)
class IOMemoryDescriptor {};
class IOMemoryMap;
'''
            (iokit / 'IOMemoryDescriptor.h').write_text(common)
            (iokit / 'IOBufferMemoryDescriptor.h').write_text('''
#pragma once
#include "IOMemoryDescriptor.h"
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {};
''')
            (iokit / 'IOLocks.h').write_text('''
#pragma once
typedef struct IOLock IOLock;
''')
            (libkern / 'libkern.h').write_text('''
#pragma once
#include <cstdio>
#include <cstring>
static inline void IOLog(const char *format, ...)
{
    (void)format;
}
''')
            binary = root / 'csf_group_lifecycle'
            command = [
                compiler, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                '-Wno-sign-compare',
                '-I', str(root / 'include'), '-I', str(ARM),
                str(HERE / 'tests/csf_group_lifecycle_host.cpp'),
                str(ARM / 'PLJ110CSFRenderQueue.cpp'),
                '-o', str(binary),
            ]
            subprocess.run(command, check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()
