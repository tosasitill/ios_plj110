#!/usr/bin/env python3
"""Build this repo's direct PLJ110 LK/shim/XNU candidate, without accessing a device.

Examples:
  python3 -I plj110/tools/boot-xnu.py --stub
  python3 -I plj110/tools/boot-xnu.py --kernel xnu/out/kernel.development.plj110

A real kernel must include the appended PLJ110 board-isolation patch. A stub only
exercises the loader ABI. UEFI, UniXNU and the reference workspaces are unused.
"""
import argparse
import json
import re
from pathlib import Path
import subprocess
import sys
from uuid import UUID

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
from shared import adt, load
import mkadt
from product_identity import COMPATIBILITY_BOARD_ID, D93_BOARD_ID
import mkpayload
import bootctl
import plj110_boot_defaults
shim = load('plj110_shim_build', 'plj110/shim/build.py')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    source = ap.add_mutually_exclusive_group(required=True)
    source.add_argument('--kernel', type=Path, help='this repo\'s plain arm64 PLJ110 XNU kernel')
    source.add_argument('--stub', action='store_true', help='build the no-XNU loader test image')
    ap.add_argument('--out', type=Path, default=ROOT / 'plj110/out')
    ap.add_argument('--compress-fileset', action='store_true',
                    help='use independently compressed XZ segments with native UFS root')
    ap.add_argument('--ufs-native-manifest',type=Path,help='native XNU ufsroot0: no whole-image RAM copy')
    ap.add_argument('--ufs-root-manifest', type=Path,
                    help='read plaintext pinned-file image from UFS into RAM md0; legacy512 only')
    ap.add_argument('--ufs-probe', action='store_true',
                    help='read-only retained-link UFS qualification before XNU, with SMMU DMA gate')
    ap.add_argument('--usb-receiver', action='store_true',
                    help='small shim receives a raw HFS+ root over USB before XNU')
    ap.add_argument('--sparse-ramdisk', action='store_true',
                    help='reconstruct zero root-image gaps in RAM using v1 segment BSS')
    ap.add_argument('--ramdisk', type=Path, help='optional md0 root image embedded in PLJ110XNU')
    ap.add_argument('--boot-args', default='debug=0xc serial=3 cpus=1 keepsyms=1 -v')
    ap.add_argument('--microphone-mode', type=int, choices=(0, 1, 2), default=None,
                    help='ADT diagnostic mode fallback; plj110_mic boot arg overrides, no automatic hardware access')
    ap.add_argument('--ram-window', choices=mkadt.RAM_WINDOWS, default='legacy512',
                    help='captured PLJ110 RAM range; large4g is experimental, not hardware-verified')
    ap.add_argument('--boot-partition-size', type=lambda s: int(s,0), default=0x4000000)
    ap.add_argument('--max-image-size', type=lambda s: int(s,0), default=0,
                    help='optional decompressed Image limit, in bytes, before LK FDT/reserved RAM')
    ap.add_argument('--timebase', type=lambda s: int(s, 0), default=mkadt.TIMEBASE)
    ap.add_argument('--console-base', type=lambda s: int(s, 0), default=0)
    ap.add_argument('--console-size', type=lambda s: int(s, 0), default=0)
    ap.add_argument('--boot-control', type=Path, help='optional existing 32-byte A/B snapshot; no device IO')
    ap.add_argument('--usb-mux-udid-file', type=Path,
                    help='private file containing the device’s observed lockdownd UniqueDeviceID (plj110_usb=3)')
    ap.add_argument('--slot', choices=['a', 'b'], default='a')
    ap.add_argument('--diag-only', action='store_true',
                    help='shim validates and logs, then halts without copying or jumping')
    ap.add_argument('--pstore-mirror', action='store_true',
                    help='also mirror the shim log into the PLJ110 ramoops console zone')
    a = ap.parse_args()
    if a.compress_fileset and not a.ufs_native_manifest:
        ap.error('--compress-fileset requires --ufs-native-manifest')
    if a.ram_window == 'segmented8g':
        if a.stub or a.ufs_root_manifest or a.ramdisk or a.sparse_ramdisk:
            ap.error('segmented8g requires a real kernel and no RAM root')
        if 'plj110_ram_8g=0' in a.boot_args.split():
            ap.error('segmented8g conflicts with plj110_ram_8g=0 (the kernel defaults it on for this span)')
        if b'PLJ110 RAM: missing live map' not in a.kernel.read_bytes():
            ap.error('segmented8g requires the kernel RAM allocator patch')
    if a.ufs_native_manifest and a.ufs_root_manifest:
        ap.error('select either native UFS or RAM md0 handoff')
    root_manifest=a.ufs_native_manifest or a.ufs_root_manifest
    if root_manifest:
        if a.stub or a.usb_receiver or a.diag_only or a.ramdisk or a.sparse_ramdisk or a.ram_window not in ('legacy512','segmented8g'):
            ap.error('--ufs-root-manifest needs real kernel, legacy512, and no embedded root/USB/diag')
        from ufs_root_manifest import load
        root_info=load(root_manifest,native=bool(a.ufs_native_manifest))
        a.ufs_probe=True
    if a.ufs_probe and (a.usb_receiver or a.diag_only):
        ap.error('--ufs-probe cannot be combined with USB receiver or diag-only')
    if a.usb_receiver and (a.stub or a.ramdisk or a.diag_only or a.ram_window not in ('large4g','large5g')):
        ap.error('--usb-receiver requires a real kernel, large4g/large5g, and no embedded root/diag-only')
    # Mirrored output needs a real zone; without one the kernel's pstore stays
    # NULL and every milestone silently goes to a local buffer that no readback
    # path can see. That combination looks exactly like "the kernel never got
    # there", so refuse it instead of producing an image with no evidence trail.
    if a.pstore_mirror and (not a.console_base or not a.console_size):
        ap.error('--pstore-mirror requires --console-base and --console-size')
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    bctl = bootctl.prepare(a.boot_control.read_bytes(), a.slot) if a.boot_control else None
    bargs = a.boot_args.split()  # absent tokens take the kernel board defaults
    # The compiled profile controls the canvas; layout changes presentation only.
    fill = plj110_boot_defaults.value(bargs, 'plj110_fill') == 1
    d93 = d93_native = False
    if 'rd=plj110apfs' in bargs and a.kernel:
        try:
            d93, d93_native = mkadt.d93_display(a.kernel.read_bytes())
        except ValueError as exc:
            ap.error(str(exc))
        if d93_native and not fill:
            ap.error('D93 native display requires plj110_fill=1')
    tree = mkadt.build(timebase=a.timebase, console_base=a.console_base, console_size=a.console_size, ram_window=a.ram_window,
                       d93=d93, d93_native=d93_native,
                       wlan=plj110_boot_defaults.value(bargs, 'plj110_wifi_fake') == 1 or plj110_boot_defaults.value(bargs, 'plj110_wifi_real') == 1,
                       baseband=plj110_boot_defaults.value(bargs, 'plj110_bb') == 1,
                       torch=plj110_boot_defaults.value(bargs, 'plj110_torch') == 3,
                       camera=plj110_boot_defaults.value(bargs, 'plj110_camera') == 2,
                       bluetooth=plj110_boot_defaults.value(bargs, 'plj110_bt_init') == 1,
                       als=plj110_boot_defaults.value(bargs, 'plj110_als') == 3,
                       island=plj110_boot_defaults.value(bargs, 'plj110_ui') == 1,
                       fill=fill,
                       haptic=([t.split('=', 1)[1] for t in a.boot_args.split() if t.startswith('plj110_haptic=')] or ['3'])[-1] in ('2', '3'))  # kernel default 3 (stock waves); 2 = converter
    board_id_added = False
    if a.usb_mux_udid_file:
        if 'plj110_usb=3' not in bargs:
            ap.error('--usb-mux-udid-file requires plj110_usb=3')
        try:
            udid = a.usb_mux_udid_file.read_bytes().strip()
        except OSError:
            ap.error('could not read the USB mux UDID input')
        if not re.fullmatch(rb'([0-9a-fA-F]{40}|[0-9a-fA-F]{8}-[0-9a-fA-F]{16})', udid):
            ap.error('expected the device’s 40-char or 8-16 lockdownd UniqueDeviceID')
        chosen = next(n for n in tree.children if n.prop('name') == b'chosen\0')
        chosen.props.append(('plj110-usb-lockdown-udid', 0, udid + b'\0'))
        chosen.props.append(('board-id', 0, mkadt.u32(D93_BOARD_ID if d93 else COMPATIBILITY_BOARD_ID)))
        board_id_added = True
    if d93 and 'plj110_usb=3' in bargs and not board_id_added:
        chosen = next(n for n in tree.children if n.prop('name') == b'chosen\0')
        chosen.props.append(('board-id', 0, mkadt.u32(D93_BOARD_ID)))
    if a.microphone_mode is not None:
        chosen = next(n for n in tree.children if n.prop('name') == b'chosen\0')
        chosen.props.append(('plj110-microphone-mode', 0, a.microphone_mode.to_bytes(4, 'little')))
    if a.usb_receiver or a.ufs_root_manifest:
        chosen = next(n for n in tree.children if n.prop('name') == b'chosen\0')
        mmap = next(n for n in chosen.children if n.prop('name') == b'memory-map\0')
        mmap.props.append(('RAMDisk', 0, bytes(16)))
    if a.ufs_native_manifest:
        from ufs_root_manifest import add_native_adt
        add_native_adt(tree,root_info)
        if b'PLJ110 UFS NATIVE ROOT:' not in a.kernel.read_bytes():
            ap.error('native root requires kernel patch0196')
    if 'rd=plj110apfs' in bargs:
        if (not a.ufs_native_manifest or 'plj110_apfs=1' not in bargs
                or b'PLJ110 APFS backing UFS unavailable' not in a.kernel.read_bytes()):
            ap.error('APFS root needs a native manifest, plj110_apfs=1, and an APFS-root kernel')
        try:
            # iOS 27: System volume lives in the root window (root_apfs).
            system_uuid = UUID((root_info.get('root_apfs') or root_info['apfs_policy'])['system_volume_uuid'])
        except (KeyError, ValueError, TypeError, AttributeError):
            ap.error('APFS root needs a staged System volume UUID in the native manifest')
        chosen = next(node for node in tree.children if node.prop('name') == b'chosen\0')
        chosen.props.append(('boot-uuid', 0, str(system_uuid).upper().encode() + b'\0'))
        # 24A446 D93 uses ChipID and ECID. Without this property MobileGestalt
        # synchronously requests the IMEI during CommCenter and IconServices startup.
        product = next(node for node in tree.children if node.prop('name') == b'product\0')
        product.props.append(('udid-version', 0, mkadt.u32(2)))
    tree_path = out / 'plj110.adt' 
    tree_path.write_bytes(adt.serialize(tree))
    if a.stub:
        kernel = out / 'stub.macho'
        args = [sys.executable, '-I', str(HERE / 'stub/mkstub.py'), str(kernel),
                '--console-base', str(a.console_base), '--console-size', str(a.console_size)]
        if a.pstore_mirror:
            args.append('--pstore-mirror')
        subprocess.run(args, check=True, cwd=ROOT)
    else:
        kernel = a.kernel.resolve()
    encoder = shim.xz_encoder(out) if a.compress_fileset else None
    blob, info = mkpayload.build(kernel, tree_path, a.boot_args, a.ramdisk, loader_stub=a.stub,
                                 sparse_ramdisk=a.sparse_ramdisk, encode_segment=encoder)
    container = out / 'payload.bin'
    container.write_bytes(blob)
    report = shim.build(container, out / 'shim', a.console_base, a.console_size,
                        a.diag_only, a.pstore_mirror, a.usb_receiver, a.ufs_probe, root_manifest, bool(a.ufs_native_manifest))
    image = out / 'boot.img'
    boot_bytes = (out / 'shim/shim-boot.img').read_bytes()
    image_size = (out / 'shim/Image').stat().st_size
    if a.boot_partition_size <= 0 or len(boot_bytes) > a.boot_partition_size:
        raise ValueError('candidate exceeds captured boot partition size')
    if a.max_image_size < 0 or (a.max_image_size and image_size > a.max_image_size):
        raise ValueError('decompressed Image exceeds configured LK loading region')
    image.write_bytes(boot_bytes)
    report.update({'kernel_kind': info['kernel_kind'],
                   'kernel_sha256': info['kernel_sha256'], 'slot': a.slot,
                   'plj110_board_isolation_tag': info['plj110_board_isolation_tag'],
                   'device_written': False, 'boot_control_prepared': bctl is not None,
                   'microphone_mode_adt': a.microphone_mode,
                   'ram_window': a.ram_window, 'dram_base': hex(mkadt.RAM_WINDOWS[a.ram_window][0]),
                   'dram_size': hex(mkadt.RAM_WINDOWS[a.ram_window][1]),
                   'dram_usable_source': 'live LK FDT -> chosen/plj110-ram-map' if a.ram_window=='segmented8g' else 'fixed window',
                   'dram_usable_upper_bound_bytes': 10459807744 if a.ram_window=='segmented8g' else mkadt.RAM_WINDOWS[a.ram_window][1],
                   'boot_partition_size': a.boot_partition_size,
                   'max_image_size': a.max_image_size,
                   'ramdisk_transport': 'native-ufs-extent-root' if a.ufs_native_manifest else 'ufs-plaintext-to-ram' if a.ufs_root_manifest else info.get('ramdisk_transport', 'dense-v1'),
                   'ramdisk': info.get('ramdisk'),
                   'ramdisk_stored_bytes': info.get('ramdisk_stored_bytes')})
    if bctl:
        (out / f'bctl_slot_{a.slot}.bin').write_bytes(bctl)
    (out / 'boot.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Candidate: {image}\nType: {report["kernel_kind"]}; no UEFI, no device writes, not hardware-verified.')


if __name__ == '__main__':
    main()
