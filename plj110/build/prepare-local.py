#!/usr/bin/env python3
"""Connect migrated local dependencies to maintained repository sources.

Inputs are private local snapshots, not downloaded by this helper. Run after
copying them into .local/ as described in plj110/BUILD.md. No device operations.
"""
import argparse
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LOCAL = ROOT / '.local'
WORK = LOCAL / 'plj110/work/plj110-metal-render'


def connect(link, target):
    if not target.exists():
        raise FileNotFoundError(target)
    if link.is_symlink():
        link.unlink()
    elif link.exists():
        saved = link.with_name(link.name + '.before-migration')
        if saved.exists():
            raise RuntimeError(f'preserved copy already exists: {saved}')
        link.rename(saved)
    link.parent.mkdir(parents=True, exist_ok=True)
    link.symlink_to(os.path.relpath(target, link.parent), target_is_directory=target.is_dir())


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--check', action='store_true', help='Validate paths without changing files')
    ap.add_argument('--ios27', action='store_true', help='Verify the private iPhone17,1 24A446 input instead of the legacy iOS 16 disk images')
    a = ap.parse_args()
    if a.ios27:
        sys.path.insert(0, str(ROOT / 'plj110/xnu/ios27'))
        from donor import check_inputs
        try:
            check_inputs()
        except (OSError, ValueError, KeyError) as error:
            ap.error(str(error))
    required = [LOCAL / 'dxb/build/xnu.obj', LOCAL / 'dxb/xnu',
                LOCAL / 'dxb-iosabi/build/xnu.obj',
                LOCAL / 'plj110/root-extension/20261110-16g/root-manifest.json',
                LOCAL / 'plj110/baseband/Mav17-9.00.02.Release.bbfw', LOCAL / 'plj110/wifi-fw',
                LOCAL / 'plj110/wifi-nvram/WIFI', LOCAL / 'plj110/modem/mdota', LOCAL / 'plj110/carrier/CBN_cn_iPhone.ipcc',
                LOCAL / 'plj110/usb/native-20H392/kernelcache.macho', LOCAL / 'references/XnuPrelink/emit_prelink.py',
                LOCAL / 'vendor/oppo-camera-imgsensor-common',
                WORK / 'mesa-source', WORK / 'mesa-render-source',
                WORK / 'metal2vulkan-pan205-source', WORK / 'libdrm-2.4.133']
    # The full 20H392 disk images are only used by the legacy root builder.
    # Keep any individual 20H392 inputs still shared by native paths above.
    if not a.ios27:
        required.append(LOCAL / 'apple/ios16-20H392')
    else:
        # Pinned iOS 27 inputs used by plj110/build/plj110-boot.sh. The two plj110/out trees
        # are prepared once; never delete them in an plj110/out cleanup.
        required += [ROOT / 'plj110/out/ios27-xnu-ram-r2/UniXNU', ROOT / 'plj110/out/ios27-xnu-kext-r1/XnuPrelink']
        required += [LOCAL / 'plj110/ios27/baseband' / name for name in
                     ('Mav17-external.pack', 'baseband-firmware.json', 'baseband_firmware.h')]
        required.append(LOCAL / 'plj110/ios27/generated/plj110_baseband_mav24.inc')
    required += [LOCAL / 'plj110/bluetooth/android-mt6653' / name for name in
                 ('libbluetooth_mtk.so', 'btinit.bin', 'properties.txt', 'BT_FW.cfg')]
    missing = [str(p.relative_to(ROOT)) for p in required if not p.exists()]
    if missing:
        ap.error('missing local inputs: ' + ', '.join(missing))
    # A feature worktree shares main's fixed .local; do not retarget shared
    # plugin links to a temporary worktree, or report main's links as stale.
    maintained = LOCAL.resolve().parent if LOCAL.is_symlink() else ROOT
    links = [(LOCAL / 'plj110/MaliMetal/PLJ110/General', maintained / 'plj110/metal/General')]
    links += [(WORK / p.name, p) for p in (maintained / 'plj110/build/scripts').glob('*.py')
              if "'.local/plj110/work/plj110-metal-render'" in p.read_text()]
    # Scripts moved out of build/scripts (or deleted) leave dangling links.
    stale = [p for p in WORK.glob('*.py') if p.is_symlink() and not p.exists()
             and (maintained / 'plj110/build/scripts') in (p.parent / os.readlink(p)).resolve().parents]
    for p in stale:
        if a.check:
            print('note: dangling link to a moved script: ' + str(p.relative_to(ROOT)))
        else:
            p.unlink()
    for link, target in links:
        if link.is_symlink() and link.resolve() == target.resolve():
            continue
        if a.check:
            ap.error('missing/stale maintained-source link: ' + str(link.relative_to(ROOT)))
        connect(link, target)
    print('Local kernel, boot and userspace input paths verified; no device operations.')


if __name__ == '__main__':
    main()
