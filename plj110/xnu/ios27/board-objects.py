"""Compile PLJ110 storage objects with the prepared RELEASE command records."""
import json
from pathlib import Path
import subprocess
import sys

profile = Path(__file__).resolve().parent
src = profile.parents[1] / "kernel/src"
build = Path(sys.argv[1]).resolve()
dest = Path(sys.argv[2]).resolve()
dest.mkdir()
objects = build / "release-reference/obj/RELEASE_ARM64_BCM2837"
work = build / "UniXNU/.cache/xnu-work"
bsd = src / 'bsd/dev'
arm = src / 'iokit/Kernel/arm'
lines = (objects / 'link.filelist').read_text().splitlines()


def section(text, start, stop):
    i = text.index(start)
    return text[i:text.index(stop, i)]


def compile_object(template, source, replace=False):
    record = json.loads((objects / (template + '.json')).read_text().rstrip(',\n'))
    args = record['arguments']
    out = dest / (source.stem + '.o')
    args[args.index(record['file'])] = str(source)
    args[args.index('-o') + 1] = str(out)
    args.extend(['-I' + str(Path(record['file']).parent), '-I' + str(dest),
                 '-I' + str(bsd), '-I' + str(arm)])
    if source.name == 'plj110_ufs.c':
        args.extend(['-DARM64_BOARD_CONFIG_PLJ110=1', '-include', 'vm/vm_kern_xnu.h'])
    with out.with_suffix('.log').open('w') as log:
        subprocess.run(args, cwd=record['directory'], stdout=log, stderr=log, check=True)
    if replace:
        index = lines.index(str(objects / template))
        lines[index] = str(out)
    else:
        lines.append(str(out))


# Reuse only the UFS power contract. Do not initialize GPU or run its governor.
power = (bsd / 'plj110_gpu_dependencies.c').read_text()
(dest / 'plj110-storage-power.inc').write_text(
    'static unsigned wait_cookie;\n' +
    section(power, 'static uint32_t rd(', 'static int expired(') +
    section(power, 'static vm_offset_t dvfsrc;', '/*\n * CPU governor'))
ufs = (bsd / 'plj110_ufs.c').read_text()
ufs = ufs.replace('#include <arm64/plj110_early.h>', '''extern int plj110_early_is(void);
/* Preserve the native attach and failure diagnostics in RELEASE builds. */
extern int (printf)(const char *, ...) __printflike(1, 2);
#undef printf''')
# Peripheral bring-up is separate from native storage in the new board port.
ufs = ufs.replace(section(ufs, ' /* The legacy plj110_ufs_init', ' return 0;\n}'), '')
(dest / 'plj110_ufs.c').write_text(ufs)
for source in [bsd / 'plj110_ufs' / name for name in ('ufs_ro.c', 'ufs_hs.c', 'ufs_volume.c', 'sha256.c')] + [
        profile / 'plj110-storage.c', dest / 'plj110_ufs.c']:
    compile_object('bsd/RELEASE/vfs_subr.o', source)
compile_object('iokit/RELEASE/IOKitBSDInit.cpo', arm / 'PLJ110Storage.cpp')
for template, path in [('iokit/RELEASE/IOKitBSDInit.cpo', 'iokit/bsddev/IOKitBSDInit.cpp'),
                       ('osfmk/RELEASE/serial_console.o', 'osfmk/console/serial_console.c')]:
    source = dest / Path(path).name
    source.write_text((work / path).read_text())
subprocess.run(['patch', '-f', '-F', '0', '-p1', '-i', str(profile / '0003-plj110-root.patch')],
               cwd=dest, check=True)
for template, name in [('iokit/RELEASE/IOKitBSDInit.cpo', 'IOKitBSDInit.cpp'),
                       ('osfmk/RELEASE/serial_console.o', 'serial_console.c')]:
    compile_object(template, dest / name, True)
(dest / 'link.filelist').write_text('\n'.join(lines) + '\n')
