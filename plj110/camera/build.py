#!/usr/bin/env python3
"""Build iOS camera bridge and optional public OPPO sensor tables; no device IO.

Vendor tables are generated local artifacts (GPL-2.0-only, OPPO notices kept),
not relicensed/copied into the tracked XNU overlay. Missing vendor root builds
an explicitly unavailable sensor backend, never reuses stale generated tables.
"""
import argparse
import hashlib
import json
import os
import struct
import re
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
GENERATED = HERE.parent / 'kernel/generated'


def write_changed(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_text() != data:
        path.write_text(data)


def local_factory_receipt(library, developer_dir):
    """Validate the local build artifact, not its eligibility for an iOS host."""
    data = library.read_bytes()
    if not 32 <= len(data) <= 512 * 1024:
        raise ValueError('ISP.mediacapture outside local build size budget')
    # Public Mach-O file header: native 64-bit arm64e dynamic library.
    magic, cpu, subtype, kind = struct.unpack_from('<IIII', data)
    if (magic, cpu, subtype & 0xffffff, kind) != (0xfeedfacf, 0x0100000c, 2, 6):
        raise ValueError('factory is not an arm64e dylib')
    env = dict(os.environ, DEVELOPER_DIR=str(developer_dir))

    def xc(*args):
        return subprocess.check_output(['/usr/bin/xcrun', *args, str(library)], env=env, text=True)

    if not re.search(r'^\s*platform IOS\s*$', xc('vtool', '-show-build'), re.M):
        raise ValueError('factory is not an iPhoneOS build')
    exports = [r.split()[-1] for r in xc('nm', '-gU').splitlines() if r.strip()]
    install_name = '@rpath/ISP.mediacapture'
    if exports != ['_ISPCaptureDeviceCreate'] or xc('otool', '-D').splitlines()[1:] != [install_name]:
        raise ValueError('factory exposes unexpected symbols or library identifier')
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(library)], check=True)
    return {
        'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
        'kind': 'local-arm64e-abi-check', 'platform': 'iphoneos',
        'profile': '24A446 / D93 / CMCapture 995fc22b-41bd-37b4-812f-2686b81c2694',
        'exports': exports, 'library_identifier': install_name, 'signature': 'local-ad-hoc',
        'standalone_only': True, 'installed': False, 'hardware_tested': False,
        'platform_host_authorization': 'not verified',
    }


def check_custom8_raw(scenario, control, field):
    """Check the hhmain 4:3 mode independently of the 16:9 high-speed profile."""
    # Verify the scenario actually binds this CSI-2 descriptor. The second
    # channel carries PDAF statistics, not another image or exposure.
    binding = (r'\.frame_desc\s*=\s*frame_desc_cus8\s*,\s*'
               r'\.num_entries\s*=\s*ARRAY_SIZE\(frame_desc_cus8\)\s*,\s*'
               r'\.mode_setting_table\s*=\s*hhmain_custom8_setting\s*,')
    desc = re.findall(r'\bframe_desc_cus8\s*\[\s*\]\s*=\s*\{(.*?)\}\s*;', scenario, re.S)
    if len(desc) != 1 or len(re.findall(binding, scenario)) != 1:
        raise ValueError('hhmain_custom8: missing/ambiguous CSI-2 descriptor')
    streams = []
    for item in re.findall(r'\.bus\.csi2\s*=\s*\{([^{}]+)\}', desc[0]):
        stream = []
        for key in ('channel', 'data_type', 'hsize', 'vsize'):
            values = re.findall(r'\.' + key + r'\s*=\s*(0x[0-9a-fA-F]+|[0-9]+)\s*,', item)
            if len(values) != 1:
                raise ValueError(f'hhmain_custom8: ambiguous CSI-2 {key}')
            stream.append(int(values[0], 0))
        streams.append(tuple(stream))
    if (streams != [(1, 0x2b, 4096, 3072), (3, 0x30, 4096, 768)] or
            (control.get(0x0112), control.get(0x0113), control.get(0x0110)) != (10, 10, 1) or
            field('raw_cnt') != 1 or field('exp_cnt') != 1):
        raise ValueError('hhmain_custom8: unexpected RAW10, channel layout or exposure count')


def sensor_tables(root, out, *, high_speed=False, custom8=False):
    if custom8 and (not high_speed or not root):
        raise ValueError('custom8 requires offline high-speed tables and a vendor root')
    lines = ['/* Generated from public OPPO/MediaTek sensor register data.',
             ' * Original licenses/notices follow. Not for git. */']
    manifest = {}
    geometry = ['/* Vendor-checked scalar dimensions for the host ISP test. No hardware admission. */']
    for sensor in ('hhmain', 'hhfront', 'hhtele', 'hhuwide'):
        text = ob_text = ''
        if root:
            p = root / f'{sensor}_mipi_raw/{sensor}_Sensor_setting.h'
            text = p.read_text()
            license_id = 'GPL-2.0-only' if sensor == 'hhmain' else 'GPL-2.0'
            if not re.search(r'SPDX-License-Identifier:\s*' + re.escape(license_id) + r'\s*(?:\*/)?\s*\n', text):
                raise ValueError(f'{p}: unrecognized provenance')
            lines.append(text.split('/*****', 1)[0])
            manifest[sensor] = {'source': str(p), 'license': license_id,
                                'sha256': hashlib.sha256(p.read_bytes()).hexdigest()}
            if sensor == 'hhtele':
                ob_source = root / 'hhtele_mipi_raw/hhtelemipiraw_Sensor.c'
                ob_text = ob_source.read_text()
                if not re.search(r'SPDX-License-Identifier:\s*GPL-2\.0\s*(?:\*/)?\s*\n', ob_text):
                    raise ValueError(f'{ob_source}: unrecognized provenance')
                lines.append(ob_text.split('/*****', 1)[0])
                manifest[sensor]['ob'] = {'source': str(ob_source), 'license': 'GPL-2.0',
                    'sha256': hashlib.sha256(ob_source.read_bytes()).hexdigest()}
        word = sensor == 'hhuwide'
        modes = ('pre_long', 'init_long', 'pre_short', 'init_short', 'preview') if word else ('init', 'preview')
        if sensor == 'hhtele':
            modes += ('ob_optimize_30db', 'ob_optimize_36db')
        if not high_speed and sensor == 'hhmain':
            # Kernel HAKIOS_CAMERA_MODE_VIDEO60: the back camera's hs_video,
            # admitted only with the vendor scenario check below.
            modes += ('hs_video',)
        if high_speed:
            modes = ('normal_video','hs_video') if sensor in ('hhmain','hhfront') else ('hs_video',)
            if custom8 and sensor == 'hhmain':
                modes += ('custom8',)
        for mode in modes:
            name = f'{sensor}_{mode}'
            values = []
            if root:
                ob = mode.startswith('ob_')
                stripped = re.sub(r'/\*.*?\*/|//[^\n]*', '', ob_text if ob else text, flags=re.S)
                original = (f'hhuwide_sensor_init_pre_setting_{mode[4:]}' if mode.startswith('pre_') else
                            f'hhuwide_sensor_init_setting_{mode[5:]}' if mode.startswith('init_') else
                            name + '_setting') if word else (name if ob else name + '_setting')
                m = re.search(r'\b' + original + r'\s*\[\s*\]\s*=\s*\{([^{}]*)\}', stripped)
                if not m or '#' in m[1]:
                    raise ValueError(f'{name}: missing/conditional table')
                tokens = [s.strip() for s in m[1].split(',') if s.strip()]
                if any(not re.fullmatch(r'0x[0-9a-fA-F]+|[0-9]+', t) for t in tokens):
                    raise ValueError(f'{name}: not a literal register table')
                values = [int(t, 0) for t in tokens]
                if not values or len(values) % 2 or len(values) > (8192 if word else 4096):
                    raise ValueError(f'{name}: invalid size')
                if ob and values[::2] != [0x3b00, 0x3b01, 0x38d0, 0x38d1,
                                          0x38a0, 0x38a1, 0x38a2, 0x38a3]:
                    raise ValueError(f'{name}: changed OB register sequence')
                page = None
                for reg, val in zip(values[::2], values[1::2]):
                    if word:
                        if not 0 <= reg <= 65535 or not 0 <= val <= 65535:
                            raise ValueError(f'{name}: non-word register pair')
                        if reg == 0xfcfc:
                            if val not in (0x4000, 0x4001, 0x2000, 0x2001, 0x2002, 0x2006):
                                raise ValueError(f'{name}: unknown page')
                            page = val
                        elif page is None:
                            raise ValueError(f'{name}: write before page selection')
                        elif page == 0x4000 and reg in (0x0100, 0x0101, 0x0103, 0x0104, 0x0016, 0x0017):
                            raise ValueError(f'{name}: live stream/hold/ID write')
                        elif page == 0x4000 and reg in (0, 0x6014, 0x6018) and not mode.startswith('pre_'):
                            raise ValueError(f'{name}: reset write outside pre-init')
                    elif (not 0 <= reg <= 65535 or not 0 <= val <= 255 or
                            reg in (0x0016, 0x0017, 0x0100, 0x0101, 0x0103, 0x0104) or
                            0x0a00 <= reg <= 0x0aff):
                        raise ValueError(f'{name}: unsafe/non-byte/stream/reset/hold/OTP register pair')
                if word and mode.startswith('pre_'):
                    expected = [0xfcfc,0x4000,0,0xe,0,0x38e5,0x6018,1,0x7002,0x408,0x6014,1,
                                0xfcfc,0x2002,0x1e92,0x8000,0x1e84,0x282b,0x1e86,0x320,
                                0xfcfc,0x4000,0x7002,8]
                    if values != expected:
                        raise ValueError(f'{name}: changed cold reset prelude')
                if word and page != 0x4000:
                    raise ValueError(f'{name}: table does not return to control page')
                if high_speed or mode == 'hs_video':
                    control = {}
                    bank = None
                    for reg, val in zip(values[::2], values[1::2]):
                        if word and reg == 0xfcfc:
                            bank = val
                        elif not word or bank == 0x4000:
                            control[reg] = val
                    def pair(reg):
                        return control[reg] if word else control[reg] * 256 + control[reg + 1]
                    actual = tuple(pair(r) for r in (0x034c, 0x034e, 0x0342, 0x0340))
                    # The sensor register dump must agree with the same vendor
                    # driver's actual scenario. Front and rear have different
                    # clocks/crops; do not derive these from preview mode.
                    scenario = (p.parent / (sensor + 'mipiraw_Sensor.c')).read_text()
                    scenario = re.sub(r'/\*.*?\*/|//[^\n]*', '', scenario, flags=re.S)
                    rows = re.split(r'\.mode_setting_table\s*=\s*', scenario)
                    matches = [r for r in rows if r.startswith(original + ',')]
                    if len(matches) != 1:
                        raise ValueError(f'{name}: ambiguous high-speed scenario')
                    def field(key):
                        values = re.findall(r'\.' + key + r'\s*=\s*(\d+)\s*,',matches[0])
                        if len(values) != 1:
                            raise ValueError(f'{name}: ambiguous {key}')
                        return int(values[0])
                    expected = tuple(field(k) for k in ('w2_tg_size','h2_tg_size','linelength','framelength'))
                    pclk, mipi = field('pclk'), field('mipi_pixel_rate')
                    high = mode == 'hs_video'
                    profile = ({
                        'hhmain': (4096,2304,9696,3772,2196000000,1941940000),
                        'hhfront': (3264,1836,3768,2038,460800000,445200000),
                        'hhtele': (4096,2304,4616,3171,878400000,1072460000),
                        'hhuwide': (4096,2304,4784,3204,920000000,1139200000),
                    } if high else {
                        'hhmain': (4096,2304,9696,7546,2196000000,1721140000),
                        'hhfront': (3264,1836,3768,4076,460800000,445200000),
                    })[sensor]
                    if mode == 'custom8':
                        check_custom8_raw(scenario, control, field)
                        profile = (4096,3072,9696,3772,2196000000,1374170000)
                    fps = 60 if high or mode == 'custom8' else 30
                    if actual != expected or actual + (pclk,mipi) != profile or field('max_framerate') != fps*10:
                        raise ValueError(f'{name}: unexpected {fps} fps scenario {actual}, clocks {pclk}/{mipi}')
                    info = dict(geometry_timing=actual, pclk=pclk, mipi_pixel_rate=mipi, nominal_fps=fps)
                    if high:
                        manifest[sensor].update(info)  # preserve the high-speed manifest format
                    else:
                        manifest[sensor][mode] = info
                    label = {'hs_video': 'HS', 'normal_video': 'VIDEO', 'custom8': 'CUSTOM8'}[mode]
                    for key,val in zip(('WIDTH','HEIGHT','LINE','FRAME','PCLK','MIPI'), profile if high_speed else ()):
                        geometry.append(f'#define PLJ110_{sensor.upper()}_{label}_{key} {val}u')
                manifest[sensor][mode + '_pairs'] = len(values) // 2
            lines.append(f'#define PLJ110_{name.upper()}_COUNT {len(values)}u')
            lines.append(f'static const uint16_t plj110_{name}[] = {{')
            for i in range(0, len(values), 16):
                lines.append(','.join(f'0x{v:04x}' for v in values[i:i+16]) + ',')
            if not values:
                lines.append('0 /* unavailable */')
            lines.append('};')
    target = out / 'plj110_camera_hs.inc' if high_speed else GENERATED / 'plj110_camera_sensor_tables.inc'
    if high_speed:
        write_changed(out / 'plj110_camera_hs_profiles.h','\n'.join(geometry) + '\n')
    write_changed(target, '\n'.join(lines) + '\n')
    (out / 'sensor-tables.json').write_text(json.dumps(manifest, indent=2) + '\n')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--developer-dir', required=True, type=Path)
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--vendor-root', type=Path, help='OPPO modules/vendor/oplus/kernel/camera/imgsensor/common')
    ap.add_argument('--custom8', action='store_true',
                    help='Include the rear 4:3 60 Hz RAW10 profile in offline --hs-tables only')
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument('--hs-tables', action='store_true',
                      help='Validate normal and high-speed video register tables in the output directory only')
    mode.add_argument('--entry27', action='store_true',
                      help='Build a separate 24A446 MediaCapture factory dylib (ISP.mediacapture)')
    mode.add_argument('--capture27', action='store_true',
                      help='Build the arm64e CoreMedia and torch provider without legacy installers')
    mode.add_argument('--preview-only', action='store_true',
                    help='Build only the standalone arm64e reader, preserving generated bridge and sensor inputs')
    ap.add_argument('--embed-entry27', action='store_true',
                    help='With --entry27, write plj110/kernel/generated/plj110_isp_mediacapture.inc')
    a = ap.parse_args()
    if a.custom8 and not a.hs_tables:
        ap.error('--custom8 requires --hs-tables')
    a.out.mkdir(parents=True, exist_ok=True)
    if a.embed_entry27 and not a.entry27:
        ap.error('--embed-entry27 requires --entry27')

    if a.hs_tables:
        if not a.vendor_root:
            ap.error('--hs-tables requires --vendor-root')
        sensor_tables(a.vendor_root, a.out, high_speed=True, custom8=a.custom8)
        return
    clang = a.developer_dir / 'Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'
    sdk = a.developer_dir / 'Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk'
    target = 'arm64e-apple-ios16.0' if a.preview_only else 'arm64-apple-ios16.0'
    if a.capture27 or a.entry27:
        target = 'arm64e-apple-ios17.0'
    common = [str(clang), '-target', target, '-isysroot', str(sdk),
              '-fblocks', '-Wall', '-Wextra', '-Wno-deprecated-declarations']
    if a.entry27:
        library = a.out / 'ISP.mediacapture'
        if (library.exists() or library.is_symlink()) and not a.embed_entry27:
            raise FileExistsError(library)
        subprocess.run(common + ['-O3', '-dynamiclib', '-install_name',
                                 '@rpath/ISP.mediacapture',
                                 '-DPLJ110_ENTRY27=1', '-fvisibility=hidden',
                                 '-Wl,-exported_symbol,_ISPCaptureDeviceCreate',
                                 '-framework', 'Foundation', '-framework', 'CoreMedia',
                                 '-framework', 'CoreVideo', '-framework', 'IOSurface',
                                 str(HERE / 'entry27.c'), str(HERE / 'camera_device.c'),
                                 str(HERE / 'camera_isp.c'), '-o', str(library)], check=True)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none',
                        str(library)], check=True)
        receipt = local_factory_receipt(library, a.developer_dir)
        (a.out / 'camera-isp27.json').write_text(json.dumps(receipt, indent=2) + '\n')
        if a.embed_entry27:
            data = library.read_bytes()
            sha = hashlib.sha256(data).digest()
            lines = ['/* Generated own/MIT-code 24A446 MediaCapture factory. Not for git. */',
                     '#define PLJ110_ISP_MEDIACAPTURE_PRESENT 1',
                     'static const uint8_t plj110_isp_mediacapture_sha[32] = {' + ','.join(str(b) for b in sha) + '};',
                     'static const uint8_t plj110_isp_mediacapture_data[] = {']
            lines += [','.join(str(b) for b in data[i:i+24]) + ',' for i in range(0, len(data), 24)]
            lines.append('};')
            write_changed(GENERATED / 'plj110_isp_mediacapture.inc', '\n'.join(lines) + '\n')
        print(f"PLJ110 camera27 local ABI: {receipt['bytes']} bytes sha256={receipt['sha256'][:16]}; not registered",
              flush=True)
        return
    if a.capture27:
        library = a.out / 'libPLJ110Capture27.dylib'
        subprocess.run(common + ['-O3', '-fobjc-arc', '-dynamiclib', '-framework', 'Foundation',
                                 '-framework', 'CoreMedia', '-framework', 'CoreVideo',
                                 '-framework', 'AVFoundation', '-install_name', '@rpath/libPLJ110Capture27.dylib',
                                 str(HERE / 'capture27.m'), str(HERE / 'camera_isp.c'),
                                 '-o', str(library)], check=True)
        subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none',
                        str(library)], check=True)
        return
    ctl = a.out / 'cameractl'
    subprocess.run(common + ['-O3', str(HERE / 'cameractl.c'), str(HERE / 'camera_isp.c'), '-o', str(ctl)], check=True)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', str(ctl)], check=True)
    if a.preview_only:
        return
    sensor_tables(a.vendor_root, a.out)
    library = a.out / 'libx9-camera.dylib'
    subprocess.run(common + ['-Os', '-dynamiclib', '-framework', 'Foundation', '-framework', 'CoreMedia',
                            '-framework', 'CoreVideo', '-framework', 'IOSurface',
                            '-install_name', '/usr/lib/libx9-camera.dylib',
                            str(HERE / 'media_bridge.m'), str(HERE / 'media_profile.m'), str(HERE / 'camera_device.c'),
                            str(HERE / 'camera_isp.c'), '-o', str(library)], check=True)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', str(library)], check=True)
    data = library.read_bytes()
    if not data or len(data) > 512 * 1024:
        raise ValueError('camera library outside 512 KiB size budget')
    sha = hashlib.sha256(data).digest()
    path = f'/private/var/plj110/camera/libx9-camera-{sha.hex()[:16]}.dylib'
    lines = ['/* Generated own/MIT-code bridge. Not for git. */',
             f'#define PLJ110_CAMERA_BRIDGE_PATH "{path}"',
             'static const uint8_t plj110_camera_bridge_sha[32] = {' + ','.join(str(b) for b in sha) + '};',
             'static const uint8_t plj110_camera_bridge_data[] = {']
    lines += [','.join(str(b) for b in data[i:i+24]) + ',' for i in range(0, len(data), 24)]
    lines.append('};')
    write_changed(GENERATED / 'plj110_camera_bridge.inc', '\n'.join(lines) + '\n')
    (a.out / 'camera-bridge.json').write_text(json.dumps({
        'bytes': len(data), 'sha256': sha.hex(), 'ios_path': path,
        'profile': '20H392 / CMCapture 45d37488-2cc7-3028-8a4d-936bce7a220b',
        'vendor_tables': bool(a.vendor_root),
        'platform_adapter': 'native; admitted at boot only after selected physical probes and close',
        'sensor_probe_backend': 'MT6993 cold AP FIFO/WL28681C; shared providers required',
        'sensor_standby_backend': 'explicit mode3 cold init/preview + stable readback + restore',
        'front_fab_backend': 'fixed page7f read-port, bounded exit, conditional B4 init patch',
        'sensor_factory_calibration': False,
        'hardware_tested': False}, indent=2) + '\n')
    print(f'PLJ110 camera: {len(data)} bytes; native bridge + bounded cold sensor tables; hardware_tested=false; install only with plj110_camera=2', flush=True)


if __name__ == '__main__':
    main()
