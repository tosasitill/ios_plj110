#!/usr/bin/env python3
"""Cross-compile the generic Metal object/runtime bridge; never execute it."""
from pathlib import Path
import os,json,shutil,subprocess,plistlib,argparse,sys
# Machine paths: environment, then plj110/build/local.json, then the defaults.
import json as _json, os as _os
from pathlib import Path as _Path
_local = _Path(__file__).resolve().parents[1] / 'local.json'
_cfg = _json.loads(_local.read_text()) if _local.is_file() else {}
DEV = _os.environ.get('DEVELOPER_DIR') or _cfg.get('developer_dir') or '/Applications/Xcode.app/Contents/Developer'
BREW = _os.environ.get('PLJ110_HOMEBREW') or _cfg.get('homebrew') or '/opt/homebrew'
ap=argparse.ArgumentParser();ap.add_argument("--revision",type=int,default=170);ap.add_argument("--runtime-source",type=Path,default=Path(__file__).resolve().parents[3] / ".local/plj110/work/plj110-metal-render/metal2vulkan-963f-source")
# Two lines share this entry point (plj110/metal/README.md). Revisions 2001+ are the NativeMetal V2 line
# (no metal2vulkan / PanVK / Vulkan: build-native-metal.py); revisions <= 1999 the legacy
# metal2vulkan/PanVK line, which also links the new line for the plj110_metal_native=1 switch.
# --archive builds the legacy line exactly as archived: no NativeMetal V2 objects or crate.
ap.add_argument("--line",choices=["auto","legacy","native"],default="auto");ap.add_argument("--archive",action="store_true",help="legacy line without NativeMetal V2 (archive revision)")
ap.add_argument("--compiler-dir",type=Path,help="iOS build of NativeV2/cpp (libplj110nm_compiler.a + Mesa static libs); default NativeV2/cpp/build-ios")
opts=ap.parse_args()
if not 170<=opts.revision<=9999:ap.error("revision must be170..9999")
line=opts.line if opts.line!="auto" else ("native" if opts.revision>=2001 else "legacy")
if line=="native":
 if opts.revision<2001:ap.error("new-line (NativeMetal V2) revisions start at 2001")
 if opts.archive:ap.error("--archive is a legacy-line build")
 sys.exit(subprocess.run([sys.executable,'-I',str(Path(__file__).with_name('build-native-metal.py')),'--revision',str(opts.revision)]+(['--compiler-dir',str(opts.compiler_dir)] if opts.compiler_dir else [])).returncode)
if opts.revision>=2000:ap.error("legacy-line revisions are <= 1999 (2001+ is the NativeMetal V2 line)")
nmv2_root=Path(__file__).resolve().parents[2]/'metal/NativeV2'
compiler_dir=(opts.compiler_dir or nmv2_root/'cpp/build-ios').resolve()
def nmv2_compiler_libs():
 """libplj110nm_compiler.a and the Mesa static archives of the NativeV2 compiler's iOS build."""
 lib=compiler_dir/'libplj110nm_compiler.a'
 if not lib.is_file():raise SystemExit(f'{lib} missing: run the iOS build of plj110/metal/NativeV2/cpp first (or --archive for a legacy build without the new line)')
 listing=compiler_dir/'mesa-libs.txt'
 if listing.is_file():mesa=[(compiler_dir/l.strip()).resolve() for l in listing.read_text().splitlines() if l.strip() and not l.startswith('#')]
 else:mesa=sorted(p for p in compiler_dir.rglob('*.a') if p.name!='libplj110nm_compiler.a')
 missing=[str(p) for p in mesa if not p.is_file()]
 if missing:raise SystemExit('missing Mesa archives: '+' '.join(missing))
 if not mesa:raise SystemExit(f'no Mesa static archives under {compiler_dir}')
 return [str(lib)]+[str(p) for p in mesa]
w=Path(__file__).resolve().parents[3] / '.local/plj110/work/plj110-metal-render'
root=w.parents[1]
source=opts.runtime_source.resolve() if opts.runtime_source else w/'metal2vulkan-source'
# Keep portable runtime fixes in the maintained tree, including for a restored
# local source snapshot. Accept an already-applied patch; refuse other drift.
patch_dir=Path(__file__).resolve().parents[1]/'third_party/metal2vulkan-pan205'
series963=Path(__file__).resolve().parents[1]/'third_party/metal2vulkan-963f'
# stage_trace.rs is introduced by the series, so it cannot identify a pristine checkout.
source_head=subprocess.run(['git','rev-parse','HEAD'],cwd=source,text=True,capture_output=True).stdout.strip()
if source_head=='963f0e64f103d2e682cd0cc454a8fe50f52c8cbb' or (source/'crates/metal2vulkan-runtime/src/stage_trace.rs').exists():
 # metal2vulkan 963f0e64: AdrenoMetal ce63701 plus portable 20be9f9 updates in
 # their order, then ours. Later patches change earlier ones' context, so a per-patch reverse check cannot tell
 # an applied series; a stamp of the applied patches' SHA-256 does. A stamp mismatch with a non-pristine tree stops.
 import hashlib
 patches=[series963/'adrenometal-ce63701'/(n+'.patch') for n in (series963/'adrenometal-ce63701'/'SERIES').read_text().split()]
 updates=series963/'adrenometal-20be9f9'
 patches.extend(updates/(n+'.patch') for n in (updates/'SERIES').read_text().split())
 patches.extend(series963/name for name in (
  '0100-plj110-local-changes.patch',
  '0101-unixnu-compute-shadow-fast-path.patch',
  '0102-unixnu-share-neutral-zero-buffers.patch',
  '0103-unixnu-render-heap-cache.patch',
  '0104-refresh-host-test-fixtures.patch',
  '0105-plj110-heap-aging.patch',
  '0106-plj110-bound-spare-command-pools.patch',
 ))
 want=''.join(hashlib.sha256(q.read_bytes()).hexdigest()+' '+q.name+'\n' for q in patches)
 stamp=source/'.plj110-patches-applied'
 if not stamp.is_file() or stamp.read_text()!=want:
  if stamp.is_file():raise SystemExit(f'{source} carries another patch series; re-prepare it (prepare-metal2vulkan-963f.py)')
  for q in patches:
   subprocess.run(['/usr/bin/patch','--batch','--fuzz=0','--forward','-p1','-i',str(q)],cwd=source,check=True)
  stamp.write_text(want)
 print('metal2vulkan 963f0e64 series:',len(patches),'patches (stamp ok)',flush=True)
else:
 subprocess.run([sys.executable,'-I',str(Path(__file__).with_name('apply-source-patches.py')),
  '--source',str(source),str(patch_dir/'0023-quality-of-service-on-ios.patch'),
  str(patch_dir/'0025-host-pointer-linear-textures.patch'),
  str(patch_dir/'0026-plj110-commit-submit-timing.patch')],check=True)
bridge=root/'MaliMetal/PLJ110/General'
bridge.mkdir(parents=True,exist_ok=True)
reference=root/'work/legacy-import/xnu_plj110/drivers/NativeMetal'
for name in ['NativeBridgeMetalFrontend.mm','NativeBridgeMetalFrontend.h']:
 target=bridge/name
 if not target.exists():shutil.copyfile(reference/name,target)
(bridge/'bridge').mkdir(exist_ok=True)
for name in ['NativeMetalBridge.rs','NativeMetalBridge.h','NativeMetalObjects.rs','NativeMetalObjects.h']:
 target=bridge/'bridge'/name
 if not target.exists():shutil.copyfile(reference/'bridge'/name,target)
# All bridge references to Turnip/Adreno are documentation. This instance uses
# a caller-supplied Vulkan loader; no Qualcomm MMIO or KMD is imported.
p=bridge/'NativeBridgeMetalFrontend.mm'
s=p.read_text().replace('the metal2vulkan runtime on Turnip, on the Adreno 740 through\n// NativeAdreno.','the pinned metal2vulkan runtime over the native PLJ110 PanVK loader.\n// MT6993 hardware access belongs to the PLJ110 KMD, not this API layer.')
p.write_text(s)
# The Metal API layer names no IOKit, transport or CSF symbol; the bridge's
# discovery probe is the only seam that may.
subprocess.run([sys.executable,'-I',str(Path(__file__).with_name('check-native-boundary.py')),'--metal'],check=True)
# Priming consistency, source side: an inventory in the bridge dir without
# the priming sources there builds a silently dead feature (rev287). The
# bridge dir resolves through .local into the main checkout, which may not
# be the tree this build was invoked from; refuse the mismatch up front.
subprocess.run([sys.executable,'-I',str(Path(__file__).with_name('check-priming-consistency.py')),'--source',str(bridge)],check=True)
generated=w/'general-build-inputs';generated.mkdir(exist_ok=True)
llvm_as=BREW+'/opt/llvm/bin/llvm-as'
fixtures=[('NMB_FIXTURE_AIR','runtime_examples.air','crates/metal2vulkan-validation/fixtures/public/examples/runtime_examples.ll'),('NMB_FC_AIR','function_constant.air','crates/metal2vulkan-validation/fixtures/public/kernel_function_constant_gate_fold.ll')]
env=os.environ.copy()
if opts.runtime_source:env['RUSTFLAGS']=(env.get('RUSTFLAGS','')+' --cfg plj110_runtime_latest --check-cfg=cfg(plj110_runtime_latest)').strip()
if opts.archive:env['RUSTFLAGS']=(env.get('RUSTFLAGS','')+' --cfg plj110_legacy_archive --check-cfg=cfg(plj110_legacy_archive)').strip()
for variable,name,path in fixtures:
 subprocess.run([llvm_as,str(source/path),'-o',str(generated/name)],check=True)
 env[variable]=str(generated/name)
manifest=generated/'Cargo.toml'
manifest.write_text('\n'.join(['[package]','name="plj110-general-metal-bridge"','version="0.1.0"','edition="2024"','rust-version="1.98"','[workspace]','[lib]','crate-type=["staticlib"]','path='+json.dumps(str(bridge/'bridge/NativeMetalBridge.rs')),'[dependencies]','metal2vulkan={path='+json.dumps(str(source/'crates/metal2vulkan'))+',features=["ash"]}','metal2vulkan-runtime={path='+json.dumps(str(source/'crates/metal2vulkan-runtime'))+'}','libc="0.2"',*([] if opts.archive else ['plj110nm-ffi={path='+json.dumps(str(nmv2_root/'rust/plj110nm-ffi'))+'}']),'[profile.release]','panic="unwind"','debug=1','incremental=true','']))
env['RUSTC']=subprocess.check_output([BREW+'/bin/rustup','which','--toolchain','1.98.0','rustc'],text=True).strip()
env['RUSTDOC']=subprocess.check_output([BREW+'/bin/rustup','which','--toolchain','1.98.0','rustdoc'],text=True).strip()
env['IPHONEOS_DEPLOYMENT_TARGET']='16.0'
env['DEVELOPER_DIR']=DEV
env['SDKROOT']=env['DEVELOPER_DIR']+'/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk'
env['PATH']=BREW+'/bin:'+env['DEVELOPER_DIR']+'/Toolchains/XcodeDefault.xctoolchain/usr/bin:/usr/bin:/bin'
subprocess.run([BREW+'/bin/rustup','run','1.98.0','cargo','build','--release','--manifest-path',str(manifest),'--target','aarch64-apple-ios','--target-dir',str(w/'general-target')],env=env,check=True)
cc=env['DEVELOPER_DIR']+'/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++'
subprocess.run([cc,'-target','arm64-apple-ios16.0','-isysroot',env['SDKROOT'],*( ['-DPLJ110_RUNTIME_LATEST=1'] if opts.runtime_source else [] ),'-std=c++17','-fobjc-arc','-fblocks','-O2','-g','-Wno-protocol','-Wno-incomplete-implementation','-Wno-objc-protocol-property-synthesis','-Wno-deprecated-declarations','-c',str(bridge/'NativeBridgeMetalFrontend.mm'),'-o',str(generated/'PLJ110GeneralMetalFrontend.o')],env=env,check=True)
# NativeMetal V2 frontend (plj110_metal_native=1). Its Rust side rides in the bridge staticlib above.
# Every objc/*.mm of the new line (PLJ110NativeMetalV2, Backend, Resources, Encoders, Pipelines, Library,
# Compiler, States, Present, ArgumentEncoder, FunctionTables, ParallelDeferred, ...) plus the AIR->NIR->Mali
# compiler archive and Mesa. Not in the archive build.
nmv2_objs=[];nmv2_libs=[]
if not opts.archive:
 subprocess.run([sys.executable,'-I',str(nmv2_root/'tools/gen_schema.py'),'--check'],check=True)
 subprocess.run([sys.executable,'-I',str(nmv2_root/'tools/check_ffi_header.py')],check=True)
 subprocess.run([sys.executable,'-I',str(nmv2_root/'tools/reconcile.py'),'--check'],check=True)
 nmv2_libs=nmv2_compiler_libs()
 for src in sorted((nmv2_root/'objc').glob('*.mm')):
  obj=generated/(src.stem+'.o');nmv2_objs.append(str(obj))
  subprocess.run([cc,'-target','arm64-apple-ios16.0','-isysroot',env['SDKROOT'],'-std=c++17','-fobjc-arc','-fblocks','-O2','-g','-Wall','-Wno-deprecated-declarations','-I',str(nmv2_root/'objc'),'-I',str(nmv2_root/'cpp/include'),'-c',str(src),'-o',str(obj)],env=env,check=True)
transport=generated/'PLJ110RenderTransport.o'
subprocess.run([env['DEVELOPER_DIR']+'/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang','-target','arm64-apple-ios16.0','-isysroot',env['SDKROOT'],'-std=c11','-O2','-Wall','-Wextra','-Werror','-c',str(bridge/'PLJ110RenderTransport.c'),'-o',str(transport)],env=env,check=True)
buffers=generated/'PLJ110BufferManager.o'
subprocess.run([env['DEVELOPER_DIR']+'/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang','-target','arm64-apple-ios16.0','-isysroot',env['SDKROOT'],'-std=c11','-O2','-Wall','-Wextra','-Werror','-c',str(bridge/'PLJ110BufferManager.c'),'-o',str(buffers)],env=env,check=True)
factory=generated/'PLJ110GeneralMetalFactory.o'
flags=[cc,'-DPLJ110_PANVK_BUNDLE_PATH="/System/Library/Extensions/PLJ110PanVK'+str(opts.revision)+'.bundle/PLJ110PanVK"','-target','arm64-apple-ios16.0','-isysroot',env['SDKROOT'],*( ['-DPLJ110_RUNTIME_LATEST=1'] if opts.runtime_source else [] ),*( ['-DPLJ110_LEGACY_ARCHIVE=1'] if opts.archive else [] ),'-std=c++17','-fobjc-arc','-fblocks','-O2','-g','-Wno-protocol','-Wno-incomplete-implementation','-Wno-objc-protocol-property-synthesis','-Wno-deprecated-declarations']
subprocess.run(flags+['-c',str(bridge/'PLJ110GeneralMetalFactory.mm'),'-o',str(factory)],env=env,check=True)
probe=generated/'NativeBackendProbe.o'
subprocess.run(flags+['-c',str(bridge/'bridge/NativeBackendProbe.mm'),'-o',str(probe)],env=env,check=True)
bundle=w/f'PLJ110GeneralMetal{opts.revision}.bundle';bundle.mkdir(exist_ok=True)
subprocess.run(flags+['-bundle',str(factory),str(probe),str(transport),str(buffers),str(generated/'PLJ110GeneralMetalFrontend.o'),*nmv2_objs,str(w/'general-target/aarch64-apple-ios/release/libplj110_general_metal_bridge.a'),*nmv2_libs,*(['-lz'] if nmv2_libs else []),'-framework','Foundation','-framework','Metal','-framework','IOSurface','-framework','IOKit','-framework','Security','-lcompression','-Wl,-dead_strip','-o',str(bundle/'PLJ110GeneralMetal')],env=env,check=True)
(bundle/'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier':'org.heliodarwin.PLJ110GeneralMetal'+str(opts.revision),'CFBundleExecutable':'PLJ110GeneralMetal','CFBundlePackageType':'BNDL','CFBundleVersion':'1','NSPrincipalClass':'PLJ110GeneralMetalFactory','MinimumOSVersion':'16.0'},fmt=plistlib.FMT_XML))
for name in ['LICENSE','LICENSE-GPL-2.0','LICENSE-LGPL-3.0','LICENSE-GPL-3.0']:shutil.copyfile(source/name,bundle/name)
primelist=bridge/'PLJ110GeneralMetal.primelist'
if primelist.is_file():shutil.copyfile(primelist,bundle/'PLJ110GeneralMetal.primelist')
subprocess.run([env['DEVELOPER_DIR']+'/Toolchains/XcodeDefault.xctoolchain/usr/bin/strip','-S',str(bundle/'PLJ110GeneralMetal')],check=True)
subprocess.run(['/usr/bin/codesign','--force','--sign','-','--pagesize','16384',str(bundle)],check=True)
# Priming consistency, bundle side: the packaged inventory and the linked
# binary must agree, whatever the sources claimed.
subprocess.run([sys.executable,'-I',str(Path(__file__).with_name('check-priming-consistency.py')),'--bundle',str(bundle)],check=True)
print('Generic Metal runtime and iOS16 bundle compiled/linked/signed; no execution or deployment;requires native rendering KMD+PanVK loader',flush=True)
