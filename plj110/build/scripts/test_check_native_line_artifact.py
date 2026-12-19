#!/usr/bin/env python3
"""Host test of check-native-line-artifact.py: a clean object passes; objects naming Vulkan API,
Mesa's Vulkan runtime, metal2vulkan or a PanVK bundle path, or archive members named after them, fail."""
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
CHECK = HERE / 'check-native-line-artifact.py'


def build(d, name, src):
    c = d / (name + '.c')
    c.write_text(src)
    o = d / (name + '.o')
    subprocess.run(['cc', '-c', str(c), '-o', str(o)], check=True)
    return o


def check(*args):
    return subprocess.run([sys.executable, '-I', str(CHECK), *map(str, args)], capture_output=True, text=True)


def main():
    with tempfile.TemporaryDirectory() as t:
        d = Path(t)
        clean = build(d, 'clean', 'int plj110nm_device_open(void){return 0;}\nconst char *p="Mali";\n')
        vkapi = build(d, 'vkapi', 'extern int vkCreateInstance(void);int f(void){return vkCreateInstance();}\n')
        vkrt = build(d, 'vkrt', 'int vk_device_init(void){return 0;}\n')
        m2v = build(d, 'm2v', 'int _ZN12metal2vulkan3foo17h0E(void){return 0;}\n')
        path = build(d, 'path', 'const char *b="/System/Library/Extensions/PLJ110PanVK293.bundle/PLJ110PanVK";\n')
        assert check('--binary', clean).returncode == 0, check('--binary', clean).stdout
        for o in (vkapi, vkrt, m2v):
            r = check('--binary', o)
            assert r.returncode == 1 and 'symbol' in r.stdout, (o, r.stdout)
        r = check('--binary', path)
        assert r.returncode == 1 and 'PLJ110PanVK' in r.stdout, r.stdout
        lib = d / 'libmix.a'
        member = d / 'panvk_device.o'
        member.write_bytes(clean.read_bytes())
        subprocess.run(['ar', 'rcs', str(lib), str(clean), str(member)], check=True)
        r = check('--archive', lib)
        assert r.returncode == 1 and 'member panvk_device.o' in r.stdout, r.stdout
        good = d / 'libgood.a'
        subprocess.run(['ar', 'rcs', str(good), str(clean)], check=True)
        assert check('--archive', good).returncode == 0
    print('test_check_native_line_artifact: ok')


if __name__ == '__main__':
    main()
