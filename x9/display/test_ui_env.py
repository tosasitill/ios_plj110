#!/usr/bin/env python3
"""Offline regression for merging the statusbar dylib into an existing chain."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
KERN = HERE.parent / 'kernel/src/bsd/kern'


class UiEnvTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which(os.environ.get('CC', 'cc')), 'host C compiler required')
    def test_merge_preserves_existing_chain(self):
        compiler = os.environ.get('CC', shutil.which('cc'))
        self.assertTrue(compiler)
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'test_ui_env.c'
            binary = Path(tmp) / 'test_ui_env'
            source.write_text(r'''
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include "x9_ui_env.h"

static void reset(char *buf, size_t cap, const char **items, int count,
    char **env, char **end, int *envc, int *strspace, int *argspace)
{
    memset(buf, 0x5a, cap);
    char *p = buf;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(items[i]) + 1;
        memcpy(p, items[i], n);
        p += n;
    }
    *env = buf;
    *end = p;
    *envc = count;
    *strspace = (int)(cap - (size_t)(p - buf));
    *argspace = 4096;
}

int main(void)
{
    char buf[512];
    char *env, *end;
    int envc, strspace, argspace;
    const char *items[] = {
        "PATH=/bin",
        "DYLD_INSERT_LIBRARIES=/usr/lib/appsync.dylib",
        "HOME=/var/mobile",
    };
    const char *path = "/private/var/x9/display/libx9-statusbar.dylib";
    size_t growth = strlen(path) + 1;

    reset(buf, sizeof(buf), items, 3, &env, &end, &envc, &strspace, &argspace);
    char *old_end = end;
    int old_str = strspace, old_arg = argspace;
    assert(x9_ui_env_append_path(env, &end, &envc, &strspace, &argspace,
        sizeof(void *), "DYLD_INSERT_LIBRARIES=", path) == 0);
    assert(envc == 3);
    assert(end == old_end + (ptrdiff_t)growth);
    assert(strspace == old_str - (int)growth);
    assert(argspace == old_arg - (int)growth);
    assert(!strcmp(buf + strlen(items[0]) + 1,
        "DYLD_INSERT_LIBRARIES=/usr/lib/appsync.dylib:/private/var/x9/display/libx9-statusbar.dylib"));
    assert(!strcmp(buf + strlen(items[0]) + 1 + strlen(items[1]) + 1 + strlen(path) + 1,
        "HOME=/var/mobile"));

    /* Repeating the merge is a no-op, not a duplicate entry. */
    char *same_end = end;
    int same_envc = envc, same_str = strspace, same_arg = argspace;
    assert(x9_ui_env_append_path(env, &end, &envc, &strspace, &argspace,
        sizeof(void *), "DYLD_INSERT_LIBRARIES=", path) == 1);
    assert(end == same_end && envc == same_envc &&
        strspace == same_str && argspace == same_arg);

    /* No existing assignment: add one and charge the env pointer slot. */
    const char *plain[] = {"PATH=/bin", "HOME=/var/mobile"};
    reset(buf, sizeof(buf), plain, 2, &env, &end, &envc, &strspace, &argspace);
    old_end = end; old_str = strspace; old_arg = argspace;
    size_t entry = strlen("DYLD_INSERT_LIBRARIES=") + strlen(path) + 1;
    assert(x9_ui_env_append_path(env, &end, &envc, &strspace, &argspace,
        sizeof(void *), "DYLD_INSERT_LIBRARIES=", path) == 0);
    assert(envc == 3 && end == old_end + (ptrdiff_t)entry);
    assert(strspace == old_str - (int)entry);
    assert(argspace == old_arg - (int)(entry + sizeof(void *)));
    assert(!strcmp(buf + strlen(plain[0]) + 1 + strlen(plain[1]) + 1,
        "DYLD_INSERT_LIBRARIES=/private/var/x9/display/libx9-statusbar.dylib"));

    /* Empty value gets no leading colon. */
    const char *empty[] = {"DYLD_INSERT_LIBRARIES="};
    reset(buf, sizeof(buf), empty, 1, &env, &end, &envc, &strspace, &argspace);
    assert(x9_ui_env_append_path(env, &end, &envc, &strspace, &argspace,
        sizeof(void *), "DYLD_INSERT_LIBRARIES=", path) == 0);
    assert(!strcmp(buf, "DYLD_INSERT_LIBRARIES=/private/var/x9/display/libx9-statusbar.dylib"));

    /* Two assignments are ambiguous; refuse without mutation. */
    const char *twice[] = {"DYLD_INSERT_LIBRARIES=/a", "DYLD_INSERT_LIBRARIES=/b"};
    reset(buf, sizeof(buf), twice, 2, &env, &end, &envc, &strspace, &argspace);
    old_end = end; old_str = strspace; old_arg = argspace;
    assert(x9_ui_env_append_path(env, &end, &envc, &strspace, &argspace,
        sizeof(void *), "DYLD_INSERT_LIBRARIES=", path) == -1);
    assert(end == old_end && envc == 2 &&
        strspace == old_str && argspace == old_arg);

    /* Insufficient space is all-or-nothing. */
    reset(buf, sizeof(buf), items, 3, &env, &end, &envc, &strspace, &argspace);
    strspace = 2;
    old_end = end; old_arg = argspace;
    assert(x9_ui_env_append_path(env, &end, &envc, &strspace, &argspace,
        sizeof(void *), "DYLD_INSERT_LIBRARIES=", path) == -1);
    assert(end == old_end && envc == 3 && strspace == 2 && argspace == old_arg);
    return 0;
}
''')
            flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] \
                if os.environ.get('X9_TEST_SANITIZE') == '1' else []
            subprocess.run([compiler, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            *shlex.split(os.environ.get('CFLAGS', '')), *flags,
                            '-I', str(KERN), str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()
