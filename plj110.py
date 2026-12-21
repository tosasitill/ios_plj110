#!/usr/bin/env python3
"""PLJ110 iOS 27. No implicit device operations on build commands."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess as sp
import sys
import secrets
import time

ROOT = Path(__file__).resolve().parent
OUT = ROOT / 'plj110/out'
APPSYNC = OUT / 'appsync-ios27-24A446-arm64e'
STATE = OUT / 'plj110.json'
HEADER = ROOT / 'plj110/kernel/generated/plj110_render_external_manifest.h'
RESTORE = Path('/Users/tosasitill/boot.img')
LIMIT = 64 * 1024 * 1024
COMMANDS = {
    'status': '本地配对记录，不连接设备',
    'mailbox': '新版本 arm64e 插件 + SIL，更新内核允许列表',
    'boot': '按当前允许列表编译新 boot.img',
    'build': 'mailbox + boot，仅主机',
    'update': 'Android 下预检并写入当前 mailbox',
    'fb': 'Android 或已连接的 PLJ110 iOS → bootloader，已在则核验',
    'android': '恢复指定 Android boot_b 并启动，已在 Android 则核验',
    'test': '刷入已配对 boot_b，采集日志，返回 fastboot',
    'full': '恢复 Android 同时编译插件，再更新、构建、测试',
    'cycle': 'Android 下编译插件，并行更新与构建内核，再测试',
}


def require(ok, message):
    if not ok:
        sys.exit('STOP ' + message)


def read(path):
    return json.loads(path.read_text())


def save():
    tmp = work / 'state.json'
    tmp.write_text(json.dumps(state, indent=2) + '\n')
    tmp.replace(STATE)


def query(*args):
    return sp.check_output(args, stderr=sp.STDOUT, text=True, timeout=15).strip()


def step(label, *args, **env):
    log = work / (label + '.log')
    start = time.monotonic()
    print(label, flush=True)
    with log.open('xb') as out:
        if label == 'kernel':
            with sp.Popen(args, env={**os.environ, **env}, stdout=sp.PIPE, stderr=sp.STDOUT) as result:
                for line in result.stdout:
                    out.write(line)
                    if line.startswith(b'PLJ110 '):
                        phase = line.decode().strip()[4:]
                        print(f'  +{time.monotonic()-start:.1f}s {phase}', flush=True)
                        out.flush()
                result.wait()
        else:
            result = sp.run(args, env={**os.environ, **env}, stdout=out, stderr=sp.STDOUT)
    require(result.returncode == 0, f'{label} exit {result.returncode} → {log}')
    print(f'  {label} ✓ {time.monotonic()-start:.1f}s', flush=True)


def revision():
    return int(re.search(r'PLJ110GeneralMetal(\d+)\.bundle', HEADER.read_text())[1])


def package():
    path = OUT / f'plugins-sil-{revision()}'
    meta = read(path / 'plugin-package/mailbox.json')
    ident = meta['identity']
    encoded = ','.join(f'0x{x:02x}' for x in bytes.fromhex(ident))
    require(len(ident) == 64 and 'plj110_update_identity[32]={' + encoded + '};' in HEADER.read_text(),
            'mailbox 与当前内核允许列表不匹配')
    return path, ident


def appsync_stale():
    # runtime.json existing is not enough: a jbctl.m/AppSync.m edit after the
    # runtime was built used to package the stale binary silently (r2120:
    # jbctl.m newer than the runtime, candidate still carried the old jbctl
    # behaviour on device). Any appsync source newer than runtime.json
    # forces a rebuild.
    runtime = APPSYNC / 'runtime.json'
    if not runtime.is_file():
        return True
    built = runtime.stat().st_mtime_ns
    return any(path.is_file() and '__pycache__' not in path.parts
               and path.suffix != '.pyc' and path.stat().st_mtime_ns > built
               for path in (ROOT / 'plj110/appsync').rglob('*'))


def ensure_appsync():
    if appsync_stale():
        # build.py refuses an existing --out; build fresh, then swap, keeping
        # the stale runtime aside instead of deleting a fixed input.
        fresh = OUT / f'appsync-build-{work.name}'
        step('appsync', 'python3.13', '-I', 'plj110/appsync/build.py', '--arch', 'arm64e',
             '--build-id', '24A446', '--developer-dir', cfg['developer_dir'], '--out', fresh)
        if APPSYNC.exists():
            APPSYNC.rename(OUT / f'appsync-stale-{work.name}')
        fresh.rename(APPSYNC)
    if not (work / 'appsync-manifest.log').exists():
        step('appsync-manifest', 'python3.13', '-I', 'plj110/appsync/manifest.py',
             '--runtime', APPSYNC / 'runtime.json', '--out', HEADER.parent / 'plj110_appsync_runtime.inc')


def verify_appsync_packaged():
    # The candidate is mailbox payload + boot image; jbctl only reaches the
    # device through the mailbox package. Fail loudly if the packaged copy
    # is not byte-identical to the current runtime instead of shipping a
    # candidate whose jbctl predates the source.
    rel = 'private/var/plj110/jailbreak/24A446/bin/plj110-jbctl'
    want = hashlib.sha256((APPSYNC / 'root' / rel).read_bytes()).hexdigest()
    packaged = package()[0] / 'plugin-package/extra' / rel
    require(packaged.is_file()
            and hashlib.sha256(packaged.read_bytes()).hexdigest() == want,
            '候选包 plj110-jbctl 与 AppSync runtime 不一致，请跑 ./plj110 build 重新组装 mailbox')
    print('appsync jbctl packaged ✓', want[:16], flush=True)


def mailbox():
    render = ROOT / '.local/plj110/work/plj110-metal-render'
    n = max([revision()] + [int(m[1]) for p in OUT.iterdir()
                            if (m := re.match(r'(?:plugins-sil-|nmv2-plugins-r)(\d+)', p.name))]) + 1
    name = f'nmv2-plugins-r{n}-arm64e-{work.name}'
    target = OUT / f'plugins-sil-{n}'
    require((OUT / 'sil-root').is_dir() and not target.exists(), '检查 SIL 输入和版本号')
    ensure_appsync()
    step('compiler', 'bash', 'plj110/metal/NativeV2/cpp/tools/build-ios.sh',
         PLJ110_CCACHE=os.getenv('PLJ110_CCACHE', '1'), MAKEFLAGS='-B', ARCH='arm64e', BUILD_DIR='build-ios-arm64e', MESA_SRC=str(render / 'mesa-nmv2-src'),
         MESA_BUILD_IOS=str(render / 'build-nmv2-ios-arm64e'))
    old = HEADER.read_bytes()
    try:
        step('plugins', 'python3.13', '-I', 'plj110/build/build.py', 'plugins', '--revision', str(n),
             '--plugin-arch', 'arm64e', '--name', name, SDKROOT=query('xcrun', '--sdk', 'macosx', '--show-sdk-path'))
        corefp_extra = ['--extra-root', OUT / 'corefp-root'] if (OUT / 'corefp-root').is_dir() else []
        step('package', 'python3.13', '-I', 'plj110/build/scripts/package-plugins.py',
             '--base-package', OUT / name / 'plugin-package', '--extra-root', OUT / 'sil-root',
             '--extra-root', APPSYNC / 'root', *corefp_extra, '--out', target)
        require(package()[0] == target, '插件版本错误')
        verify_appsync_packaged()
    except BaseException:
        HEADER.write_bytes(old)
        raise
    print(target)


def compile_boot(ident):
    step("tunings27", "python3.13", "-I", "plj110/audio/tunings27.py")
    # Refresh all three D93 HAL headers before copying any private fallbacks.
    # Otherwise a thin arm64 microphone snapshot is silently embedded on a fresh worktree.
    for unit, script, flags in [
        ('display', 'display/build.py', ['--arch', 'arm64e']),
        ('cccompat', 'baseband/build_cc_compat.py', []),
        ('audio', 'audio/build.py', ['--arch', 'arm64e', '--embed']),
        ('microphone', 'audio/build-microphone.py', ['--arch', 'arm64e']),
        ('haptic', 'haptic/build.py', ['--arch', 'arm64e']),
        ('torch', 'torch/build.py', []),
        ('camera', 'camera/build.py', ['--vendor-root', cfg['camera_vendor_root']]),
        ('camera27', 'camera/build.py', ['--entry27', '--embed-entry27']),
        ('bluetool27', 'bluetooth/build_bluetool27_daemon.py', []),
        ('vendor27', 'bluetooth/build_vendor27.py', []),
        ('safariasset', 'safari/build_safari_asset.py', []),
        ('appleauth', 'apple-auth/build_staging.py', []),
    ]:
        step(unit, 'python3.13', '-I', f'plj110/{script}', '--developer-dir', cfg['developer_dir'],
             '--out', work / unit, *flags)
    tables = (HEADER.parent / 'plj110_camera_sensor_tables.inc').read_text()
    require(re.search(r'PLJ110_HHMAIN_INIT_COUNT [1-9]\d*u', tables), '主摄表为空')
    # Private generated inputs (firmware, bridges) are gitignored; a fresh
    # worktree takes them from the shared .local snapshot. Never overwrite.
    for src in sorted((ROOT / '.local/plj110/ios27/generated').glob('*.inc')):
        if src.name == 'plj110_bt_root.inc':
            continue  # BT root payload: candidate-only, never embed in ordinary boot
        if not (HEADER.parent / src.name).exists():
            (HEADER.parent / src.name).write_bytes(src.read_bytes())
    ensure_appsync()
    verify_appsync_packaged()
    step('installer-app', 'python3.13', '-I', 'plj110/build/scripts/gen-installer-app.py',
         APPSYNC / 'root/Applications/PLJ110Installer.app')
    step('rootexec', 'python3.13', '-I', 'plj110/sileo/rootexec/build.py',
         '--developer-dir', cfg['developer_dir'], '--arch', 'arm64e',
         '--out', work / 'rootexec')
    step('sileo-app', 'python3.13', '-I', 'plj110/build/scripts/gen-sileo-app.py',
         OUT / 'sileo-app-24A446-arm64e/Sileo.app', work / 'rootexec')
    mav = HEADER.parent / 'plj110_baseband_mav24.inc'
    require(mav.exists() and 'PLJ110_BBFW24_PRESENT 1' in mav.read_text(), '缺 Mav24（.local/plj110/ios27/generated）')
    name = f'{work.name}-r{revision()}'
    step('kernel', 'bash', 'plj110/build/plj110-boot.sh', work, name)
    image = OUT / f'ios27-plj110-fileset-plj110-{name}-boot-r1/boot.img'
    require(package()[1] == ident and 0 < image.stat().st_size <= LIMIT, '镜像或配对异常')
    return image


def boot(stage=False):
    _, ident = package()
    state.pop('image', None)
    save()
    if stage:
        image = overlap(compile_boot, update, ident)
    else:
        image = compile_boot(ident)
    state.update(image=str(image), built=ident, stamp=stamp(image))
    save()
    print(image, image.stat().st_size, 'B')


def stamp(path):
    st = path.stat()
    return [st.st_ino, st.st_size, st.st_mtime_ns]


import socket as _socket


def adb_reset():
    cur = int(os.environ.get('ANDROID_ADB_SERVER_PORT', '5037'))
    sp.run(['adb', 'kill-server'], stdout=sp.DEVNULL, stderr=sp.DEVNULL, timeout=10)
    sp.run(['pkill', '-x', 'adb'], stdout=sp.DEVNULL, stderr=sp.DEVNULL, timeout=5)
    time.sleep(0.3)
    # Try current port first, then enumerate free ports 5037..5099 if smartsocket EADDRINUSE
    candidates = [cur] + [p for p in range(5037, 5100) if p != cur]
    for port in candidates:
        s = _socket.socket(_socket.AF_INET, _socket.SOCK_STREAM)
        try:
            s.bind(('127.0.0.1', port))
        except OSError:
            continue
        finally:
            s.close()
        os.environ['ANDROID_ADB_SERVER_PORT'] = str(port)
        r = sp.run(['adb', 'start-server'], stdout=sp.DEVNULL, stderr=sp.DEVNULL, timeout=15)
        if r.returncode == 0:
            if port != cur:
                print(f'adb port switched {cur} -> {port}', flush=True)
            return


def rows(tool, retry_adb=True):
    try:
        lines = query(tool, 'devices').splitlines()
    except (sp.CalledProcessError, sp.TimeoutExpired):
        if tool == 'adb' and retry_adb:
            adb_reset()
            return rows(tool, retry_adb=False)
        raise
    out = [line.split() for line in lines if line.strip() and not line.startswith('List of devices attached')
           and not line.startswith('* ')]
    return out


def android():
    require(rows('adb') == [[serial, 'device']] and not rows('fastboot'), '需要唯一匹配的 Android')
    for prop, want in [('ro.product.model', 'PLJ110'), ('ro.boot.slot_suffix', '_b'), ('sys.boot_completed', '1')]:
        require(query(*adb, 'shell', 'getprop', prop) == want, prop)
    print('Android PLJ110 _b completed=1')


def verify():
    require(rows('fastboot') == [[serial, 'fastboot']] and not rows('adb'), '需要唯一匹配的 fastboot')
    for key, value in [('is-userspace', 'no'), ('current-slot', 'b'), ('product', 'k6993v1_64'),
                       ('partition-size:boot_b', '4000000')]:
        line = query(*fb, 'getvar', key).splitlines()[0]
        allowed = [key + ': ' + value]
        if key.startswith('partition'):
            allowed.append(key + ': 0x' + value)
        require(line in allowed, key)
    print('fastboot b 64 MiB verified', flush=True)


def enter():
    if not rows('fastboot'):
        if rows('adb'):
            android()
            step('sync', *adb, 'shell', 'sync')
            step('enter', *adb, 'reboot', 'bootloader')
            for _ in range(60):
                if rows('fastboot'):
                    break
                time.sleep(2)
        else:
            step('ios-fb', 'python3', '-u', 'plj110/tools/ios-reboot-bootloader-usb', '--apple-mux')
    verify()


def update():
    path, ident = package()
    android()
    state.pop('staged', None)
    save()
    step('update', 'python3', '-u', 'plj110/mailbox/update.py', path, PLJ110_SERIAL=serial)
    state['staged'] = ident
    save()
    print('mailbox committed', path.name)


def flash(path):
    verify()
    prefix = 'android-' if path == RESTORE else 'ios-'
    step(prefix + 'flash', *fb, 'flash', 'boot_b', path)
    step(prefix + 'reboot', *fb, 'reboot')


def restore():
    if rows('adb'):
        android()
        return
    require(RESTORE.is_file() and RESTORE.stat().st_size == LIMIT, 'Android 恢复镜像大小错误')
    enter()
    flash(RESTORE)
    for tick in range(120):
        time.sleep(2)
        found = rows('adb', retry_adb=(tick > 0 and tick % 10 == 0))
        if not found:
            continue
        require(len(found) == 1 and found[0][0] == serial, 'Android 目标不匹配')
        if found[0] == [serial, 'offline']:
            continue
        require(found == [[serial, 'device']], 'adb 未授权')
        if query(*adb, 'shell', 'getprop', 'sys.boot_completed') == '1':
            android()
            return
    sys.exit('STOP Android 启动超时')


def test():
    _, ident = package()
    require(state.get('image') and state.get('built') == ident == state.get('staged'),
            '需要同一版本的 boot 和 update 成功记录')
    image = Path(state['image'])
    require(image.parent.parent == OUT and image.name == 'boot.img' and stamp(image) == state['stamp'],
            '镜像已变动，请重建')
    log = ROOT / '.local/plj110/logs' / (work.name + '-usb.txt')
    log.parent.mkdir(parents=True, exist_ok=True)
    require(not log.exists(), '日志已存在')
    enter()
    print(log, flush=True)
    with (work / 'logger.log').open('xb') as err:
        logger = sp.Popen(['python3', '-u', 'plj110/tools/usb-live/usb_log.py', '--apple-mux',
                           '--quiet', '--output', log], stderr=err)
        try:
            time.sleep(5)
            require(logger.poll() is None, 'logger 启动失败')
            flash(image)
            for _ in range(int(os.environ.get('PLJ110_TEST_SECONDS', '110')) // 5):
                time.sleep(5)
                require(logger.poll() is None, 'logger 异常退出')
                if rows('fastboot'):
                    break
                if log.exists():
                    data = log.read_bytes()
                    if b'panic(cpu' in data or data.count(b'USB shim log ready') > 1:
                        break
            for attempt in range(2):
                if rows('fastboot'):
                    break
                try:
                    step(f'return-fb-{attempt + 1}', 'python3', '-u', 'plj110/tools/ios-reboot-bootloader-usb', '--apple-mux')
                except SystemExit:
                    if attempt:
                        raise
                    print('return-fb failed; resending once', flush=True)
                for _ in range(30):
                    if rows('fastboot'):
                        break
                    time.sleep(2)
            verify()
        finally:
            if logger.poll() is None:
                logger.send_signal(signal.SIGINT)
                logger.wait(timeout=10)
    require(log.exists() and log.stat().st_size, '无 USB 日志，启动状态未知')
    data = log.read_bytes()
    print(len(data), 'B', 'panic', data.count(b'panic(cpu'), 'CRASH', len(re.findall(rb'CRASH \S+\[\d+\] sig', data)))
    for marker in [b'PLJ110 UPDATE:', b'active plugin=', b'caller=SpringBoard property=MetalPluginName', b'gpu_completed=']:
        lines = [line for line in data.splitlines() if marker in line]
        if lines:
            print(lines[-1][:150].decode(errors='replace'))


def overlap(host, device, *args):
    # Keep USB commands on the main thread. The worker never publishes state.
    with ThreadPoolExecutor(max_workers=1) as pool:
        job = pool.submit(host, *args)
        device()
        return job.result()


def cycle(from_restore=False):
    if from_restore:
        overlap(mailbox, restore)
    else:
        mailbox()
    boot(stage=True)
    test()


def main():
    global state, work, serial, adb, fb, cfg
    parser = argparse.ArgumentParser(description='PLJ110 / iOS 27', formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument('action', choices=COMMANDS, help='\n'.join(f'{k:9} {v}' for k, v in COMMANDS.items()))
    if len(sys.argv) == 1:
        parser.print_help()
        return
    action = parser.parse_args().action
    os.chdir(ROOT)
    OUT.mkdir(exist_ok=True)
    lock = (OUT / 'plj110.lock').open('a')
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    state = read(STATE) if STATE.exists() else {}
    if action == 'status':
        path, ident = package()
        print(path, 'update记录', state.get('staged') == ident)
        print('boot', state.get('image') if state.get('built') == ident else '无配套构建记录')
        return
    work = OUT / (time.strftime('plj110-%Y%m%d-%H%M%S-') + secrets.token_hex(4))
    work.mkdir(mode=0o700)
    print(work, flush=True)
    cfg = read(Path('plj110/build/local.json'))
    if action in ('full', 'cycle', 'update', 'test', 'fb', 'android'):
        serial = read(Path(cfg['root_manifest']).expanduser())['device_serial']
        require(serial, '设备清单缺少序列号')
        adb = ['adb', '-s', serial]
        fb = ['fastboot', '-s', serial]
    if action in ('mailbox', 'boot', 'build', 'cycle', 'full'):
        os.environ['DEVELOPER_DIR'] = cfg['developer_dir']
        step('preflight', 'python3', '-I', 'plj110/build/prepare-local.py', '--check', '--ios27')
    actions = {'build': [mailbox, boot], 'cycle': [cycle], 'full': [lambda: cycle(True)],
               'mailbox': [mailbox], 'boot': [boot], 'update': [update],
               'test': [test], 'fb': [enter], 'android': [restore]}
    start = time.monotonic()
    for operation in actions[action]:
        operation()
    print(f"{action} ✓ {time.monotonic()-start:.1f}s")


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, sp.SubprocessError) as error:
        sys.exit('STOP ' + type(error).__name__ + ' ' + str(error).replace(globals().get('serial') or '\0', '<device>'))
