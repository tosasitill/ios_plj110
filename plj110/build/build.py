#!/usr/bin/env python3
"""Build the PLJ110 kernel and boot.img from this repository.

    python3 -I plj110/build/build.py                 # kernel + boot.img
    python3 -I plj110/build/build.py kernel          # compile + link + strip only
    python3 -I plj110/build/build.py boot --kernel K # package an existing kernel
    python3 -I plj110/build/build.py --dry-run       # print every command
    python3 -I plj110/build/build.py plugins --revision 208       # Metal/PanVK + package
    python3 -I plj110/build/build.py all --revision 208           # plugins, kernel, boot

Inputs:
  plj110/kernel/recipe.json      compile templates, per-object sources, link/strip
  plj110/kernel/link-order.txt   exact link order: xnu:<object in the frozen XNU
                             tree> or plj110:<overlay object>
  plj110/kernel/src, generated   overlay sources (XNU-relative paths)
  plj110/kernel/prebuilt         objects whose compile command is not known yet
  plj110/build/boot.json         packaging options and boot-args
  plj110/build/local.json        machine paths (copy config.example.json)
  .local/plj110/wifi-fw          MT6653 vendor firmware, embedded via plj110/tools/wifi_firmware.py
  .local/plj110/wifi-nvram/WIFI  device Wi-Fi NVRAM (nvdata), embedded via plj110/tools/wifi_nvram.py
                             ("wifi_firmware" in local.json overrides; absent = stub)
  .local/plj110/modem/mdota     vendor MCF configuration, embedded as the modem's T: drive
                             ("mdota_source" overrides; real-radio all builds reject stubs)
  .local/plj110/gps-fw/connsys_gnss.bin  complete MTK GNSS container; length/SHA256 only
                             ("gps_firmware" overrides; GPS-enabled builds require it)
  .local/plj110/baseband/Mav17-9.00.02.Release.bbfw  original Apple ABM assets, not physical MTK firmware
                             ("baseband_firmware" in local.json overrides; absent = explicit stub)

Outputs go to plj110/out/<name>/ (default name: plj110-<git short hash>[-dirty]),
with everything printed also written to plj110/out/<name>/build.log.
Compiles are incremental through compiler depfiles; with "compiler_launcher"
(e.g. "ccache") in local.json, a fresh output directory reuses earlier
compiles too. Nothing touches a device.
"""
import argparse
import concurrent.futures
import json
import os
import shlex
import shutil
import subprocess
import sys
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
PLJ110 = HERE.parent
ROOT = PLJ110.parent
KERNEL = PLJ110 / 'kernel'
sys.path.insert(0, str(PLJ110 / 'tools'))
import plj110_boot_defaults  # noqa: E402
REQUIRED = ['developer_dir', 'dxb']


def load_config(path):
    if not path.is_file():
        sys.exit(f'missing {path}: copy {HERE / "config.example.json"} and fill in the paths')
    cfg = json.loads(path.read_text())
    missing = [k for k in REQUIRED if not cfg.get(k)]
    if missing:
        sys.exit(f'{path}: missing {", ".join(missing)}')
    for key in ('dxb', 'root_manifest', 'wifi_firmware', 'bluetooth_firmware', 'gps_firmware', 'wifi_nvram', 'mdota_source', 'carrier_cbn_ipcc', 'appsync_runtime',
                'camera_vendor_root', 'baseband_firmware'):
        if cfg.get(key):
            path = Path(cfg[key]).expanduser()
            cfg[key] = str(path if path.is_absolute() else ROOT / path)
    return cfg


def default_name():
    try:
        rev = subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', '--short', 'HEAD'], text=True).strip()
        dirty = subprocess.run(['git', '-C', str(ROOT), 'diff', '--quiet', 'HEAD', '--', 'plj110'],
                               check=False).returncode != 0
        return f'plj110-{rev}' + ('-dirty' if dirty else '')
    except (OSError, subprocess.CalledProcessError):
        return 'plj110-local'


def boot_options(path, extra_args=()):
    opts = json.loads(path.read_text())
    for arg in extra_args:
        if not arg or any(c.isspace() for c in arg):
            sys.exit(f'--boot-arg must be one non-empty token: {arg!r}')
        if arg in opts['boot_args']:
            sys.exit(f'--boot-arg {arg} is already in {path}')
        opts['boot_args'].append(arg)
    return opts


def radio_arg(args, name):
    # Explicit token, else the kernel board default (plj110_arg table in
    # pe_serial.c), so firmware embedding matches what the kernel enables.
    return plj110_boot_defaults.value(args, name)


def bluetooth_init_enabled(args):
    # BT is a complete-session candidate, never a guessed transport mode.
    # Reject duplicate selectors even when their values agree: packaging and
    # PE_parse_boot_argn must not select different occurrences.
    selectors = {}
    for arg in args:
        key, sep, value = arg.partition('=')
        if key not in ('plj110_bt', 'plj110_bt_init', 'plj110_bt_fc'):
            continue
        if key in selectors:
            sys.exit(f'duplicate Bluetooth boot selector: {key}')
        if not sep:
            sys.exit(f'{key} requires an explicit integer value')
        try:
            number = int(value, 0)
        except ValueError:
            sys.exit(f'invalid Bluetooth boot arg: {arg!r}')
        if number not in (0, 1) and key != 'plj110_bt_fc':
            sys.exit(f'{key} requires 0 or 1')
        if key == 'plj110_bt_fc' and number not in range(4):
            sys.exit('plj110_bt_fc requires the explicit Android UART_FC enum 0..3')
        selectors[key] = number
    active = selectors.get('plj110_bt_init', 0) == 1
    if active and (selectors.get('plj110_bt') != 1 or selectors.get('plj110_bt_fc') != 1):
        sys.exit('plj110_bt_init=1 requires plj110_bt=1 and captured Android plj110_bt_fc=1; no default/NONE/Linux/HW candidate')
    return active


def bluetooth_input_paths(cfg):
    directory = Path(cfg.get('bluetooth_firmware') or cfg.get('wifi_firmware') or ROOT / '.local/plj110/wifi-fw')
    return (directory / 'BT_RAM_CODE_MT6653_dx5_2g2a_1_hdr.bin',
            ROOT / '.local/plj110/wifi-nvram/connfem.dts',
            *(ROOT / '.local/plj110/bluetooth/android-mt6653' / name for name in
              ('libbluetooth_mtk.so', 'btinit.bin', 'properties.txt', 'BT_FW.cfg')))


def require_bluetooth_inputs(cfg, args):
    if not bluetooth_init_enabled(args):
        return
    for path in bluetooth_input_paths(cfg):
        if not path.is_file() or path.stat().st_size == 0:
            sys.exit(f'complete Bluetooth candidate requires nonempty original input: {path.name}')


def gps_enabled(args):
    # PE_parse_boot_argn_internal's non-boolean loop writes EVERY exact
    # match: last value wins, and bare numeric flags mean 1. Explicit
    # plj110_gps still overrides plj110s bit2. Reject ambiguous string/overflow
    # selectors instead of compiling an apparently successful stub.
    def value(name, default):
        result = default
        for arg in args:
            key, sep, text = arg.partition('=')
            if key == name:
                if not sep:
                    result = 1
                    continue
                try:
                    sign = -1 if text.startswith('-') else 1
                    number = text[1:] if sign < 0 else text
                    scale = 1
                    if number[-1:] in ('k', 'K', 'm', 'M', 'g', 'G'):
                        scale = 1024 ** ('kmg'.index(number[-1].lower()) + 1)
                        number = number[:-1]
                    radix = 16 if number.startswith('0x') else 2 if number.startswith('0b') else 8 if len(number) > 1 and number.startswith('0') else 10
                    digits = number[2:] if radix in (16, 2) else number
                    alphabet = '0123456789abcdef'[:radix]
                    if not digits or any(c.lower() not in alphabet for c in digits):
                        raise ValueError
                    result = sign * int(digits, radix) * scale
                    if not -(1 << 31) <= result < (1 << 31):
                        raise ValueError
                except ValueError:
                    sys.exit(f'invalid GPS boot arg: {arg!r}')
        return result
    return value('plj110_gps', 1 if value('plj110s', 0) & 4 else 0) == 1


class Builder:
    def __init__(self, cfg, out, dry_run, jobs):
        self.cfg, self.out, self.dry_run, self.jobs = cfg, out, dry_run, jobs
        self.recipe = json.loads((KERNEL / 'recipe.json').read_text())
        self.objdir = out / 'kernel-objects'
        self.vars = {'{DEVELOPER_DIR}': cfg['developer_dir'].rstrip('/'),
                     '{DXB}': cfg['dxb'].rstrip('/'),
                     '{SRC}': str(KERNEL / 'src'),
                     '{GEN}': str(KERNEL / 'generated')}
        self.env = dict(os.environ, DEVELOPER_DIR=self.vars['{DEVELOPER_DIR}'])
        self.lock = threading.Lock()
        self.logfile = None if dry_run else open(out / 'build.log', 'a')
        self.launcher = []
        if cfg.get('compiler_launcher'):
            found = shutil.which(cfg['compiler_launcher'])
            if found:
                self.launcher = [found]
            else:
                self.log(f'warning: compiler_launcher {cfg["compiler_launcher"]!r} not found; compiling without it')

    def log(self, text):
        with self.lock:
            print(text, flush=True)
            if self.logfile:
                self.logfile.write(text + '\n')
                self.logfile.flush()

    def sub(self, text):
        for key, value in self.vars.items():
            text = text.replace(key, value)
        return text

    def run(self, cmd, cwd, env=None, label=None, stream=False):
        """Run one command with stdout+stderr captured and logged as a block
        (stream=True: line by line as it runs, for long sequential steps).
        Returns (ok, output); a failure is reported, not raised."""
        shown = f'+ (cd {shlex.quote(str(cwd))} && ' + ' '.join(shlex.quote(c) for c in cmd) + ')'
        if self.dry_run:
            self.log(shown)
            return True, ''
        if stream:
            self.log(shown)
            p = subprocess.Popen(cmd, cwd=cwd, env=env or self.env, stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, text=True, errors='replace')
            for line in p.stdout:
                self.log(line.rstrip('\n'))
            p.wait()
            if p.returncode:
                self.log(f'!! {label or Path(cmd[0]).name} failed with exit code {p.returncode}')
            return p.returncode == 0, ''
        p = subprocess.run(cmd, cwd=cwd, env=env or self.env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, errors='replace')
        block = shown + ('\n' + p.stdout.rstrip() if p.stdout.strip() else '')
        if p.returncode:
            block += f'\n!! {label or Path(cmd[0]).name} failed with exit code {p.returncode}'
        self.log(block)
        return p.returncode == 0, p.stdout

    def run_or_exit(self, cmd, cwd, env=None, label=None, stream=False):
        ok, _ = self.run(cmd, cwd, env, label, stream)
        if not ok:
            self.log(f'build stopped: {label or Path(cmd[0]).name} failed; full log: {self.out / "build.log"}')
            sys.exit(1)

    # ---- compile -------------------------------------------------------------
    def stale(self, obj, dep, src):
        if not obj.is_file() or not dep.is_file():
            return True
        built = obj.stat().st_mtime
        inputs = [src, KERNEL / 'recipe.json']
        text = dep.read_text(errors='replace').replace('\\\n', ' ')
        inputs += [Path(p) for line in text.splitlines() if ':' in line for p in line.split(':', 1)[1].split()]
        return any(not p.exists() or p.stat().st_mtime > built for p in inputs)

    def compile_one(self, entry):
        t = self.recipe['templates'][entry['template']]
        src = KERNEL / 'src' / entry['source']
        obj, dep = self.objdir / entry['name'], self.objdir / (entry['name'] + '.d')
        if not self.stale(obj, dep, src):
            return False
        cmd = self.launcher + [self.sub(t['compiler'])] + [self.sub(a) for a in t['args']] + \
              ['-MD', '-MF', str(dep), '-c', str(src), '-o', str(obj)]
        ok, _ = self.run(cmd, self.sub(t['cwd']), label=entry['name'])
        if not ok:
            obj.unlink(missing_ok=True)   # never link a stale object after a failed compile
            return entry['name']
        return True

    def compile(self, boot_args=()):
        real_bt = bluetooth_init_enabled(boot_args)
        require_bluetooth_inputs(self.cfg, boot_args)
        # AppSync is opt-in. Its seed is built/staged separately; never embed
        # executable bytes or silently publish a candidate without hash metadata.
        appsync = 0
        for arg in boot_args:
            key, sep, value = arg.partition('=')
            if key == 'appsync':
                if sep and value not in ('0', '1'):
                    sys.exit('appsync requires 0 or 1')
                appsync = int(value) if sep else 1
        runtime = self.cfg.get('appsync_runtime')
        if appsync and not runtime:
            sys.exit('appsync=1 needs appsync_runtime (offline runtime.json); staging still requires consent')
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'appsync/manifest.py'),
                          '--out', str(KERNEL / 'generated/plj110_appsync_runtime.inc')] +
                         (['--runtime', runtime] if runtime else []), ROOT,
                         label='appsync/manifest.py')
        if not self.dry_run:
            self.objdir.mkdir(parents=True, exist_ok=True)
        real_wifi = radio_arg(boot_args, 'plj110_wifi_real') == 1
        real_modem = radio_arg(boot_args, 'plj110_bb') != 0 and radio_arg(boot_args, 'plj110_modem') >= 3
        # MT6653 firmware -> generated/plj110_wifi_firmware.inc (gitignored; stub when absent)
        fw = Path(self.cfg.get('wifi_firmware') or ROOT / '.local/plj110/wifi-fw').expanduser()
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/wifi_firmware.py'), '--src', str(fw)] +
                         (['--required'] if real_wifi or self.cfg.get('wifi_firmware') else []), ROOT,
                         label='wifi_firmware.py')
        # MT6653 BT has its own LE firmware container and WMT connfem format;
        # never reuse the Wi-Fi patch parser or swapped/padded PHY tag.
        bt = Path(self.cfg.get('bluetooth_firmware') or fw).expanduser()
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/bluetooth_firmware.py'), '--src', str(bt)] +
                         (['--required'] if real_bt else []), ROOT,
                         label='bluetooth_firmware.py')
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/bluetooth_board.py'),
                          '--connfem', str(ROOT / '.local/plj110/wifi-nvram/connfem.dts')] +
                         (['--required'] if real_bt else []), ROOT,
                         label='bluetooth_board.py')
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/bluetooth_vendor.py')] +
                         (['--required'] if real_bt else []), ROOT,
                         label='bluetooth_vendor.py')
        # Match plj110_gps.c: explicit plj110_gps overrides compact plj110s bit4.
        # This is a firmware identity, not an automatic download/boot lease.
        real_gps = gps_enabled(boot_args)
        gps_fw = Path(self.cfg.get('gps_firmware') or ROOT / '.local/plj110/gps-fw/connsys_gnss.bin').expanduser()
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/gps_firmware.py'),
                         '--src', str(gps_fw), '--metadata', str(self.out / 'gps-firmware.json')] +
                        (['--required'] if real_gps or self.cfg.get('gps_firmware') else []),
                        ROOT, label='gps_firmware.py')
        # Device Wi-Fi NVRAM -> generated/plj110_wifi_nvram.inc (gitignored; stub when absent)
        nv = Path(self.cfg.get('wifi_nvram') or ROOT / '.local/plj110/wifi-nvram/WIFI').expanduser()
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/wifi_nvram.py'), '--src', str(nv)] +
                         (['--required'] if real_wifi or self.cfg.get('wifi_nvram') else []), ROOT,
                         label='wifi_nvram.py')
        # Vendor MD OTA tree (T: drive of the modem FSD) -> generated/plj110_mdota.inc (gitignored; stub when absent)
        mdota = Path(self.cfg.get('mdota_source') or ROOT / '.local/plj110/modem/mdota').expanduser()
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/md_ota_pack.py'), '--src', str(mdota)] +
                         (['--required'] if real_modem or self.cfg.get('mdota_source') else []), ROOT,
                         label='md_ota_pack.py')
        # Board TFA98xx container -> generated/plj110_tfa_container.inc (gitignored; stub when absent)
        tfa = Path(self.cfg.get('tfa_container') or
                   ROOT / '.local/plj110/work/speaker-20261113/odm-tfa98xx.cnt').expanduser()
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'tools/tfa_container.py'), '--src', str(tfa)] +
                         (['--required'] if self.cfg.get('tfa_container') else []), ROOT,
                         label='tfa_container.py')
        cbn = [sys.executable, '-I', str(PLJ110 / 'tools/carrier_cbn_pack.py'), '--metadata', str(self.out / 'carrier-cbn.json')]
        if self.cfg.get('carrier_cbn_ipcc'):
            cbn += ['--src', self.cfg['carrier_cbn_ipcc'], '--expected-sha1', self.cfg.get('carrier_cbn_sha1', '')]
        self.run_or_exit(cbn, ROOT, label='carrier_cbn_pack.py')
        # Original Apple Mav17 files are for ABM/BBUpdater only, never MTK MD firmware.
        bb = [sys.executable, '-I', str(PLJ110 / 'tools/baseband_firmware.py'),
              '--metadata', str(self.out / 'baseband-firmware.json')]
        # Opt-in only: rev252eq's 47 MB boot persistently black-screened the device.
        # Full firmware belongs in its own reserved file, not the boot payload.
        if self.cfg.get('baseband_firmware'):
            bb += ['--src', str(Path(self.cfg['baseband_firmware']).expanduser())]
            storage = self.cfg.get('baseband_firmware_storage', 'embedded')
            bb += ['--storage', storage]
            if storage == 'external':
                bb += ['--out', str(ROOT / '.local/plj110/baseband/Mav17-external.pack')]
            if self.cfg.get('baseband_firmware_exclude'):
                bb += ['--exclude', self.cfg['baseband_firmware_exclude']]
            if self.cfg.get('baseband_firmware_allow_incomplete') is True:
                bb += ['--allow-incomplete']
        else:
            bb += ['--none']
        self.run_or_exit(bb, ROOT, label='baseband_firmware.py')
        # Own-code iOS flashlight bridge, embedded independently of Metal plugins.
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'torch/build.py'),
                          '--developer-dir', self.cfg['developer_dir'],
                          '--out', str(self.out / 'torch')], ROOT, label='torch/build.py')
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'motion/build.py'),
                          '--developer-dir', self.cfg['developer_dir'],
                          '--out', str(self.out / 'motion')], ROOT, label='motion/build.py')
        camera = [sys.executable, '-I', str(PLJ110 / 'camera/build.py'),
                  '--developer-dir', self.cfg['developer_dir'],
                  '--out', str(self.out / 'camera')]
        if self.cfg.get('camera_vendor_root'):
            camera += ['--vendor-root', str(Path(self.cfg['camera_vendor_root']).expanduser())]
        self.run_or_exit(camera, ROOT, label='camera/build.py')
        # Signed own-code bridge. Embedding is not installation/readiness:
        # PID1 installation is opt-in and exec routing requires real native caps.
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'hevc/build.py'),
                          '--developer-dir', self.cfg['developer_dir'],
                          '--out', str(self.out / 'hevc'), '--embed'], ROOT, label='hevc/build.py')
        # Complete signed input HAL is embedded for a PID1 native HAL union view.
        # Not a DYLD_INSERT_LIBRARIES bridge (no conflict with torch/camera).
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'audio/build-microphone.py'),
                          '--developer-dir', self.cfg['developer_dir'],
                          '--out', str(self.out / 'audio')], ROOT, label='audio/build-microphone.py')
        # Complete own-code output HAL, independent of Metal/mailbox. Embedding
        # is not installation: PID1 publication requires a separate opt-in.
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'audio/build.py'),
                          '--developer-dir', self.cfg['developer_dir'], '--embed',
                          '--out', str(self.out / 'audio')], ROOT, label='audio/build.py')
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'haptic/build.py'),
                          '--developer-dir', self.cfg['developer_dir'],
                          '--out', str(self.out / 'haptic')], ROOT, label='haptic/build.py')
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'display/build.py'),
                          '--developer-dir', self.cfg['developer_dir'],
                          '--out', str(self.out / 'display')], ROOT, label='display/build.py')
        # MTU3 USB iOS SDK/diagnostic client; standalone artifact, no root edits.
        self.run_or_exit([sys.executable, '-I', str(PLJ110 / 'usb/build.py'),
                          '--developer-dir', self.cfg['developer_dir'],
                          '--out', str(self.out / 'usb')], ROOT, label='usb/build.py')
        todo = [e for e in self.recipe['objects'] if 'prebuilt' not in e]
        with concurrent.futures.ThreadPoolExecutor(self.jobs) as pool:
            results = list(pool.map(self.compile_one, todo))
        failed = [r for r in results if isinstance(r, str)]
        built = sum(1 for r in results if r is True)
        self.log(f'compiled {built}/{len(todo)} overlay objects '
                 f'({len(self.recipe["objects"]) - len(todo)} prebuilt)'
                 + (f' via {self.launcher[0]}' if self.launcher else ''))
        if failed:
            self.log(f'build stopped: {len(failed)} object(s) failed: {", ".join(failed)}; '
                     f'compiler output is above each "!!" line in {self.out / "build.log"}')
            sys.exit(1)

    # ---- link ----------------------------------------------------------------
    def link(self):
        xnu = Path(self.sub(self.recipe['xnu_object_tree']))
        overlay = {e['name']: (KERNEL / e['prebuilt']) if 'prebuilt' in e else self.objdir / e['name']
                   for e in self.recipe['objects']}
        paths, missing = [], []
        for line in (KERNEL / 'link-order.txt').read_text().split():
            kind, name = line.split(':', 1)
            p = xnu / name if kind == 'xnu' else overlay[name]
            if kind == 'xnu' and not p.is_file():
                missing.append(str(p))
            paths.append(str(p))
        if missing and not self.dry_run:
            self.log(f'build stopped: {len(missing)} frozen XNU objects missing, e.g. {missing[0]}')
            sys.exit(1)
        filelist = self.out / 'kernel-link.filelist'
        unstripped = self.out / 'kernel.development.plj110.unstripped'
        kernel = self.out / 'kernel.development.plj110'
        if not self.dry_run:
            filelist.write_text('\n'.join(paths) + '\n')
        link = self.recipe['link']
        self.vars.update({'{FILELIST}': str(filelist), '{UNSTRIPPED}': str(unstripped)})
        self.run_or_exit([self.sub(link['compiler'])] + [self.sub(a) for a in link['args']], self.sub(link['cwd']),
                         label='link')
        strip = self.recipe['strip']
        self.run_or_exit([self.sub(strip['tool'])] + strip['args'] + [str(unstripped), '-o', str(kernel)], self.out,
                         label='strip')
        return kernel

    # ---- Metal/PanVK plugins ---------------------------------------------------
    def plugins(self, revision, panvk, runtime_source=None, arch='arm64'):
        """Build PLJ110PanVK<N> and PLJ110GeneralMetal<N> from plj110/metal/General and the
        .local third-party trees, package them for the mailbox into the output
        directory and rewrite the kernel allowlist, so a following kernel build
        accepts exactly these files (mailbox/update.py stages the package)."""
        scripts, work = HERE / 'scripts', ROOT / '.local/plj110/work/plj110-metal-render'
        env = dict(self.env, PLJ110_HOMEBREW=self.cfg.get('homebrew') or '/opt/homebrew')
        py = [sys.executable, '-I']
        rev = ['--revision', str(revision)]
        if revision >= 2001:
            # NativeMetal V2 line: no metal2vulkan / PanVK inputs, one bundle (plj110/metal/README.md).
            self.run_or_exit(py + [str(scripts / 'build-native-metal.py')] + rev + ['--arch', arch], ROOT, env, 'build NativeMetal V2 PLJ110GeneralMetal', True)
            self.run_or_exit(py + [str(scripts / 'package-plugins.py')] + rev + ['--out', str(self.out)], ROOT, env,
                             'package plugin + kernel allowlist', True)
            return
        if arch != 'arm64':
            sys.exit('--plugin-arch arm64e is for the NativeMetal V2 line (revisions >= 2001)')
        if revision >= 2000:
            sys.exit('plugin revision 2000 is reserved: legacy line <= 1999, NativeMetal V2 line >= 2001')
        self.run_or_exit(py + [str(HERE / 'prepare-local.py'), '--check'], ROOT, env, 'prepare-local --check', True)
        configured = (work / 'build-panvk-native-ios/build.ninja').is_file()
        if panvk == 'full' or (panvk == 'auto' and not configured):
            self.run_or_exit(py + [str(scripts / 'build-panvk-native-ios.py')], ROOT, env, 'PanVK full build', True)
        elif panvk != 'skip':
            self.run_or_exit(py + [str(scripts / 'build-panvk-incremental.py')], ROOT, env, 'PanVK incremental build', True)
        rev = ['--revision', str(revision)]
        self.run_or_exit(py + [str(scripts / 'package-panvk-native.py')] + rev, ROOT, env, 'package PLJ110PanVK', True)
        metal_args = rev + (['--runtime-source', str(runtime_source.resolve())] if runtime_source else [])
        self.run_or_exit(py + [str(scripts / 'build-general-metal.py')] + metal_args, ROOT, env, 'build PLJ110GeneralMetal', True)
        self.run_or_exit(py + [str(scripts / 'package-plugins.py')] + rev + ['--out', str(self.out)], ROOT, env,
                         'package plugins + kernel allowlist', True)

    # ---- boot.img --------------------------------------------------------------
    def boot(self, kernel, boot_config, extra_args=(), usb_mux_udid_file=None):
        opts = boot_options(boot_config, extra_args)
        require_bluetooth_inputs(self.cfg, opts['boot_args'])
        self.log(f'boot configuration: {boot_config}')
        for arg in extra_args:
            self.log(f'extra boot arg: {arg}')
        manifest = self.cfg.get('root_manifest')
        if not manifest:
            sys.exit('local.json: root_manifest is required to package boot.img')
        if not self.dry_run:
            # Bind the kernel's expected payload to the separate reserved file.
            # No adb or writes here; live pin/map/hash checking is a preflight.
            meta = kernel.parent / 'baseband-firmware.json'
            firmware = json.loads(Path(manifest).read_text()).get('firmware_policy')
            if meta.is_file():
                expected = json.loads(meta.read_text())
                if expected.get('storage') == 'external' and (
                    not expected.get('complete') or not firmware or
                    (firmware.get('payload_bytes'), firmware.get('sha256')) not in
                    ((expected['pack_bytes'], expected['pack_sha256']),
                     # Combined Mav17+Mav24 file (stage_baseband_firmware_mav24.py): Mav17 pack is its prefix.
                     (firmware.get('payload_bytes') if firmware.get('mav17_payload_bytes') == expected['pack_bytes'] and
                      firmware.get('mav17_sha256') == expected['pack_sha256'] else None, firmware.get('sha256')))):
                    sys.exit('external BBFW needs a matching provisioned firmware_policy in root_manifest; do not fabricate an extent map')
            elif self.cfg.get('baseband_firmware_storage') == 'external' or firmware:
                sys.exit('external BBFW boot packaging requires baseband-firmware.json beside the compiled kernel')
        dev = self.vars['{DEVELOPER_DIR}']
        tools = self.out / 'build-tools'
        wrapper = tools / 'plj110-clang'
        # Bare-metal shim objects use LLVM (matches lld); host-side helpers use Xcode clang.
        script = ('#!/bin/sh\nfor arg in "$@"; do\n case "$arg" in\n'
                  f'  --target=aarch64-none-elf) exec {shlex.quote(self.cfg["llvm_clang"])} "$@" ;;\n'
                  ' esac\ndone\n'
                  f'exec {shlex.quote(dev + "/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang")} '
                  f'-isysroot {shlex.quote(dev + "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk")} "$@"\n')
        if not self.dry_run:
            tools.mkdir(parents=True, exist_ok=True)
            wrapper.write_text(script)
            wrapper.chmod(0o755)
        env = dict(self.env, PLJ110_CC=str(wrapper), PLJ110_LD=self.cfg['lld'],
                   SDKROOT=dev + '/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk')
        cmd = [sys.executable, '-I', str(PLJ110 / 'tools/boot-xnu.py'), '--kernel', str(kernel), '--out', str(self.out),
               '--ufs-native-manifest', manifest, '--boot-args', ' '.join(opts['boot_args'])] + opts['options']
        if usb_mux_udid_file:
            cmd += ['--usb-mux-udid-file', str(usb_mux_udid_file)]
        self.run_or_exit(cmd, ROOT, env, label='boot-xnu.py')
        img = self.out / 'boot.img'
        if not self.dry_run and img.is_file() and img.stat().st_size > 20 * 1024 * 1024 and not self.cfg.get('allow_large_boot'):
            sys.exit(f'{img} is {img.stat().st_size} bytes; images above 20 MiB corrupted DRAM on device (rev252eq). '
                     'Keep big data out of the payload or set allow_large_boot in local.json.')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('step', nargs='?', choices=['all', 'kernel', 'boot', 'plugins'], default='all')
    ap.add_argument('--plugin-arch', choices=('arm64', 'arm64e'), default='arm64',
                    help='NativeMetal V2 plugin architecture: arm64 (iOS 16) or arm64e (iOS 27)')
    ap.add_argument('--revision', type=int, help='plugin revision (PLJ110GeneralMetal<N>/PLJ110PanVK<N>); with "all", build plugins first')
    ap.add_argument('--runtime-source', type=Path, help='Metal2Vulkan source directory for the plugin build')
    ap.add_argument('--panvk', choices=['auto', 'incremental', 'full', 'skip'], default='auto',
                    help='PanVK rebuild: auto = incremental if already configured, else full')
    ap.add_argument('--config', type=Path, default=HERE / 'local.json')
    ap.add_argument('--name', help='output directory name under plj110/out')
    ap.add_argument('--kernel', type=Path, help='boot step only: kernel to package')
    ap.add_argument('--boot-config', type=Path, default=HERE / 'boot.json',
                    help='packaging/boot-args JSON; default unchanged, diagnostic overrides stay separate')
    ap.add_argument('--boot-arg', action='append', default=[], metavar='TOKEN',
                    help='append one boot-arg token to the boot config (repeatable), e.g. plj110h0')
    ap.add_argument('--usb-mux-udid-file', type=Path,
                    help='private file with observed lockdownd UniqueDeviceID (plj110_usb=3)')
    ap.add_argument('--dry-run', action='store_true', help='print commands, run nothing')
    ap.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    cfg = load_config(a.config)
    out = PLJ110 / 'out' / (a.name or default_name())
    if not a.dry_run:
        out.mkdir(parents=True, exist_ok=True)
    b = Builder(cfg, out, a.dry_run, a.jobs)
    # Validate source requirements against the very same argument list that
    # will be packaged, before compiling an apparently successful stub image.
    radio_args = boot_options(a.boot_config, a.boot_arg)['boot_args'] if a.step in ('all', 'kernel', 'boot') else ()
    require_bluetooth_inputs(cfg, radio_args)
    if a.step == 'plugins' and a.revision is None:
        sys.exit('plugins needs --revision N')
    if a.runtime_source is not None and (a.step not in ('plugins', 'all') or a.revision is None):
        ap.error('--runtime-source requires a plugin build with --revision')
    if a.revision is not None and a.step in ('plugins', 'all'):
        if not 170 <= a.revision <= 9999:
            sys.exit('--revision must be 170..9999')
        b.plugins(a.revision, a.panvk, a.runtime_source, a.plugin_arch)
    if a.step == 'plugins':
        b.log(f'output: {out}')
        return
    kernel = a.kernel
    if a.step in ('all', 'kernel'):
        b.compile(radio_args)
        kernel = b.link()
    if a.step in ('all', 'boot'):
        if kernel is None:
            sys.exit('boot step needs --kernel or a kernel step')
        for key in ('llvm_clang', 'lld'):
            if not cfg.get(key):
                sys.exit(f'{a.config}: {key} is required to package boot.img')
        b.boot(kernel, a.boot_config, a.boot_arg, a.usb_mux_udid_file)
    b.log(f'output: {out}')


if __name__ == '__main__':
    main()
