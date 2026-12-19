#!/usr/bin/env python3
"""Cross-compile the NativeMetal V2 plugin (new line, revisions 2001+); never execute it.

    python3 -I plj110/build/scripts/build-native-metal.py --revision 2001 [--arch arm64e] [--compiler-dir DIR]

Produces .local/plj110/work/plj110-metal-render/PLJ110GeneralMetal<N>.bundle (same bundle name and principal
class as the legacy line, so kernel discovery and package-plugins.py are unchanged) from
  plj110/metal/NativeV2/objc/*.mm + plugin/PLJ110NMV2PluginFactory.mm      (ObjC++ frontend)
  rust/plj110nm-ffi as the bundle's only Rust staticlib                  (planner / emitter / FFI)
  DIR/libplj110nm_compiler.a + the Mesa static archives of DIR           (AIR -> NIR -> Mali v14)
No metal2vulkan, PanVK or Vulkan input exists on this path; check-native-line-artifact.py proves the
result carries none of their symbols, objects or load commands. No PLJ110PanVK<N>.bundle is produced.
DIR (default plj110/metal/NativeV2/cpp/build-ios) is the compiler's iOS build: libplj110nm_compiler.a and
either mesa-libs.txt (one archive per line, relative to DIR) or every other lib*.a below DIR.
--arch arm64e is the iOS 27 build: its system processes are arm64e and dyld gives them no arm64
bundle. DIR then defaults to cpp/build-ios-arm64e, Rust's std is built from rust-src (the target has
no prebuilt one) and the Rust code's indirect calls go through plugin/PLJ110NMV2RustPac.c.
"""
import argparse
import json
import os
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PLJ110 = HERE.parents[1]
ROOT = PLJ110.parent
NMV2 = PLJ110 / 'metal/NativeV2'
_local = HERE.parent / 'local.json'
_cfg = json.loads(_local.read_text()) if _local.is_file() else {}
DEV = os.environ.get('DEVELOPER_DIR') or _cfg.get('developer_dir') or '/Applications/Xcode.app/Contents/Developer'
BREW = os.environ.get('PLJ110_HOMEBREW') or _cfg.get('homebrew') or '/opt/homebrew'


# Imports of the Rust objects that take a Rust callback -> signing wrappers in plugin/PLJ110NMV2RustPac.c.
PAC_RENAMES = {'_pthread_create': '_nmb_pac_pthread_create', '_pthread_key_create': '_nmb_pac_pthread_key_create',
               '__tlv_atexit': '_nmb_pac_tlv_atexit', '_atexit': '_nmb_pac_atexit', '___cxa_atexit': '_nmb_pac_cxa_atexit',
               '__dyld_register_func_for_add_image': '_nmb_pac_dyld_register_func_for_add_image',
               '__Unwind_Backtrace': '_nmb_pac_Unwind_Backtrace'}


def llvm_objcopy():
    for c in (BREW + '/opt/llvm/bin/llvm-objcopy', shutil.which('llvm-objcopy')):
        if c and Path(c).is_file():
            return c
    sys.exit('llvm-objcopy is required for --arch arm64e (brew install llvm)')


def compiler_libs(cdir):
    lib = cdir / 'libplj110nm_compiler.a'
    if not lib.is_file():
        sys.exit(f'{lib} missing: run the iOS build of plj110/metal/NativeV2/cpp first')
    listing = cdir / 'mesa-libs.txt'
    if listing.is_file():
        mesa = [(cdir / l.strip()).resolve() for l in listing.read_text().splitlines() if l.strip() and not l.startswith('#')]
    else:
        mesa = sorted(p for p in cdir.rglob('*.a') if p.name != 'libplj110nm_compiler.a')
    missing = [str(p) for p in mesa if not p.is_file()]
    if missing or not mesa:
        sys.exit('Mesa static archives missing: ' + (' '.join(missing) or f'none under {cdir}'))
    bad = [str(p) for p in mesa if any(k in p.name.lower() for k in ('vulkan', 'panvk', 'vk_'))]
    if bad:
        sys.exit('Vulkan/PanVK archives are not allowed in the new line: ' + ' '.join(bad))
    return [str(lib)] + [str(p) for p in mesa]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--revision', type=int, required=True)
    ap.add_argument('--compiler-dir', type=Path)
    ap.add_argument('--arch', choices=('arm64', 'arm64e'), default='arm64')
    ap.add_argument('--dry-run', action='store_true', help='print the commands only')
    opts = ap.parse_args()
    if not 2001 <= opts.revision <= 9999:
        ap.error('new-line revisions are 2001..9999')
    w = ROOT / '.local/plj110/work/plj110-metal-render'
    gen = w / 'native-build-inputs'
    arm64e = opts.arch == 'arm64e'
    cdir = (opts.compiler_dir or NMV2 / ('cpp/build-ios-arm64e' if arm64e else 'cpp/build-ios')).resolve()

    def run(cmd, **kw):
        print('+', ' '.join(map(str, cmd)), flush=True)
        if not opts.dry_run:
            subprocess.run(cmd, check=True, **kw)

    # Contracts first: schema layouts, FFI header, reconciliation tables.
    for tool, args in (('gen_schema.py', ['--check']), ('check_ffi_header.py', []), ('reconcile.py', ['--check'])):
        run([sys.executable, '-I', str(NMV2 / 'tools' / tool), *args])
    libs = compiler_libs(cdir) if not opts.dry_run else [str(cdir / 'libplj110nm_compiler.a')]
    gen.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env['RUSTC'] = subprocess.check_output([BREW + '/bin/rustup', 'which', '--toolchain', '1.98.0', 'rustc'], text=True).strip() if not opts.dry_run else 'rustc'
    env['IPHONEOS_DEPLOYMENT_TARGET'] = '16.0'
    env['DEVELOPER_DIR'] = DEV
    env['SDKROOT'] = DEV + '/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk'
    tc = DEV + '/Toolchains/XcodeDefault.xctoolchain/usr/bin'
    env['PATH'] = BREW + '/bin:' + tc + ':/usr/bin:/bin'

    # plj110nm-ffi becomes the staticlib itself: a wrapper crate whose only dependency is plj110nm-ffi
    # (rust/plj110nm-ffi's own Cargo.toml stays an rlib for the legacy bridge and the host tests).
    crate = gen / 'plj110nm-staticlib'
    (crate / 'src').mkdir(parents=True, exist_ok=True)
    (crate / 'src/lib.rs').write_text('// Generated by build-native-metal.py: the NativeMetal V2 plugin\'s only Rust staticlib.\n'
                                      'extern crate plj110nm_ffi;\n')
    (crate / 'Cargo.toml').write_text('\n'.join([
        '[package]', 'name="plj110-native-metal"', 'version="0.1.0"', 'edition="2024"', 'rust-version="1.98"', '[workspace]',
        '[lib]', 'crate-type=["staticlib"]', 'path="src/lib.rs"',
        '[dependencies]', 'plj110nm-ffi={path=' + json.dumps(str(NMV2 / 'rust/plj110nm-ffi')) + '}',
        '[profile.release]', 'panic="unwind"', 'debug=1', '']))
    triple = 'arm64e-apple-ios' if arm64e else 'aarch64-apple-ios'
    target_dir = w / ('native-target-arm64e' if arm64e else 'native-target')
    if arm64e:
        env['RUSTC_BOOTSTRAP'] = '1'   # -Z build-std on the pinned stable toolchain
    run([BREW + '/bin/rustup', 'run', '1.98.0', 'cargo', *(['-Z', 'build-std=std,panic_unwind'] if arm64e else []),
         'build', '--release', '--manifest-path', str(crate / 'Cargo.toml'),
         '--target', triple, '--target-dir', str(target_dir)], env=env)
    staticlib = target_dir / triple / 'release/libplj110_native_metal.a'

    cc = tc + '/clang++'
    base = [cc, '-target', opts.arch + '-apple-ios16.0', '-isysroot', env['SDKROOT']]
    objs = []
    sources = sorted((NMV2 / 'objc').glob('*.mm')) + [NMV2 / 'plugin/PLJ110NMV2PluginFactory.mm']
    for src in sources:
        obj = gen / (src.stem + ('.arm64e.o' if arm64e else '.o'))
        objs.append(str(obj))
        run(base + ['-std=c++17', '-fobjc-arc', '-fblocks', '-O2', '-g', '-Wall', '-Wno-deprecated-declarations',
                    '-I', str(NMV2 / 'objc'), '-I', str(NMV2 / 'cpp/include'), '-c', str(src), '-o', str(obj)], env=env)

    link_map, pac_link = gen / 'PLJ110GeneralMetal.arm64e.map', []
    if arm64e:
        pac_lib = gen / 'libplj110_native_metal_pac.a'
        run([llvm_objcopy(), *[f'--redefine-sym={a}={b}' for a, b in PAC_RENAMES.items()], str(staticlib), str(pac_lib)], env=env)
        staticlib = pac_lib
        obj = gen / 'PLJ110NMV2RustPac.o'
        run([tc + '/clang', *base[1:], '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-c',
             str(NMV2 / 'plugin/PLJ110NMV2RustPac.c'), '-o', str(obj)], env=env)
        pac_link = [str(obj), '-Wl,-map,' + str(link_map)]

    bundle = w / f'PLJ110GeneralMetal{opts.revision}.bundle'
    if bundle.exists() and not opts.dry_run:
        shutil.rmtree(bundle)
    bundle.mkdir(parents=True, exist_ok=True)
    exe = bundle / 'PLJ110GeneralMetal'
    run(base + ['-bundle', *objs, *pac_link, str(staticlib), *libs, '-lz', '-framework', 'Foundation', '-framework', 'Metal',
                '-framework', 'IOSurface', '-framework', 'IOKit', '-framework', 'QuartzCore', '-framework', 'Security',
                '-Wl,-dead_strip', '-o', str(exe)], env=env)
    if arm64e:
        # Before strip and signing: it patches instructions in place, then audits the result.
        run([sys.executable, '-I', str(HERE / 'rust-pac-rewrite.py'), str(exe), str(link_map), 'libplj110_native_metal_pac.a'])
    if not opts.dry_run:
        subtype = int.from_bytes(exe.read_bytes()[8:12], 'little') & 0xffffff
        if subtype != (2 if arm64e else 0):
            sys.exit(f'{exe}: CPU subtype {subtype} is not {opts.arch}')
        (bundle / 'Info.plist').write_bytes(plistlib.dumps({
            'CFBundleIdentifier': f'org.heliodarwin.PLJ110GeneralMetal{opts.revision}', 'CFBundleExecutable': 'PLJ110GeneralMetal',
            'CFBundlePackageType': 'BNDL', 'CFBundleVersion': '1', 'NSPrincipalClass': 'PLJ110GeneralMetalFactory',
            'MinimumOSVersion': '16.0', 'PLJ110MetalLine': 'NativeMetalV2'}, fmt=plistlib.FMT_XML))
        (bundle / 'NOTICE').write_text(
            'PLJ110 NativeMetal V2 plugin. Contains: the PLJ110 frontend and plj110nm planner (MIT); the AIR->NIR front end\n'
            'derived from UniXNU/NativeMetal cpp/air-to-nir (MIT); Mesa NIR and the Panfrost compiler (MIT).\n'
            'No metal2vulkan, PanVK or Vulkan code.\n')
        for name in ('PLJ110GeneralMetal.primelist', 'plj110nm-seed.pack'):   # Phase 3 seed inputs, when the compiler build made them
            if (cdir / name).is_file():
                shutil.copyfile(cdir / name, bundle / name)
    # Proof before signing: no metal2vulkan / PanVK / Vulkan in the linked binary or its inputs.
    run([sys.executable, '-I', str(HERE / 'check-native-line-artifact.py'), '--binary', str(exe),
         '--archive', str(staticlib), *sum((['--archive', l] for l in libs), [])])
    run([tc + '/strip', '-S', str(exe)])
    run(['/usr/bin/codesign', '--force', '--sign', '-', '--pagesize', '16384', str(bundle)])
    run([sys.executable, '-I', str(HERE / 'check-native-line-artifact.py'), '--binary', str(exe)])
    print(f'NativeMetal V2 plugin r{opts.revision} compiled/linked/signed: {bundle}; no execution or deployment', flush=True)


if __name__ == '__main__':
    main()
