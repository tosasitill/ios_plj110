#!/usr/bin/env python3
"""Build the pinned ldid signer library for PLJ110 iOS 16 (arm64, no PAC ABI)."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parent
SOURCES = json.loads((ROOT / 'signer-sources.json').read_text())
LIBRARY = 'libunixnu-ldid.dylib'
INSTALL_NAME = '/private/var/plj110/jailbreak/20H392/lib/' + LIBRARY
EXPORT = '_unixnu_ldid_sign_bundle'
# PLJ110 uses the D22/A11 arm64 userspace, not sheng's arm64e iOS27 userspace.
# OpenSSL's darwin64-arm64 and ios64 targets add -arch arm64; this target adds
# no -arch, and the architecture comes from -target in CFLAGS.
OPENSSL_CONFIG = '''my %targets = (
    "unixnu-ios" => {
        inherit_from     => [ "ios-common" ],
        cflags           => add("-fno-common"),
        lib_cppflags     => add("-DL_ENDIAN"),
        bn_ops           => "SIXTY_FOUR_BIT_LONG RC4_CHAR",
    },
);
'''


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(*args, **kwargs):
    return subprocess.run([str(arg) for arg in args], check=True, **kwargs)


def install(library, output):
    output.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(library, output)
    output.chmod(0o755)


def build(output, host=False, target=None, install_name=None):
    # Resolve through scripts/appsync to share the cache with the assembled tree.
    cache = Path(os.environ.get('PLJ110_APPSYNC_CACHE',
                 str(ROOT.parents[2] / '.local/plj110/appsync-signer'))).resolve()
    cache.mkdir(parents=True, exist_ok=True)
    sdk_name = 'macosx' if host else 'iphoneos'
    sdk = subprocess.check_output(['xcrun', '--sdk', sdk_name, '--show-sdk-path'], text=True).strip()
    target = target or ('arm64-apple-macos12.0' if host else 'arm64-apple-ios16.0')
    install_name = install_name or INSTALL_NAME
    openssl_target = 'darwin64-arm64-cc' if host else 'unixnu-ios'
    identity = dict(sources=SOURCES, builder=sha(__file__), wrapper=sha(ROOT / 'ldid-library.cpp'), sdk=sdk,
                    target=target, install_name=install_name,
                    openssl_target=openssl_target, ldid_patch=sha(ROOT / 'ldid-adhoc.patch'),
                    compiler=subprocess.check_output(['xcrun', 'clang', '--version'], text=True))
    key = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()[:16]
    destination = cache / key
    library, report = destination / LIBRARY, destination / 'build.json'
    # Host builds also produce the plain ldid command for the test fixtures.
    tool = destination / 'ldid-tool'
    if (report.is_file() and library.is_file() and json.loads(report.read_text())['sha256'] == sha(library) and
            (not host or tool.is_file())):
        install(library, output)
        return json.loads(report.read_text())
    archives = cache / 'sources'
    archives.mkdir(exist_ok=True)

    def fetch(item):
        name, record = item
        archive = archives / (record['directory'] + '.tar.gz')
        if not archive.is_file():
            # Framework Python on macOS may not have its own CA installation.
            # Use the OS CA bundle, retaining hostname/certificate verification.
            context = ssl.create_default_context(cafile='/etc/ssl/cert.pem')
            with urllib.request.urlopen(record['url'], context=context, timeout=120) as response:
                data = response.read()
            if hashlib.sha256(data).hexdigest() != record['sha256']:
                raise ValueError('source archive digest mismatch: ' + name)
            archive.write_bytes(data)
        if sha(archive) != record['sha256']:
            raise ValueError('source archive digest mismatch: ' + name)
        return name, archive

    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        fetched = dict(pool.map(fetch, SOURCES.items()))
    destination.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='build-', dir=destination) as tmp:
        work = Path(tmp)
        sources = {}
        for name, archive in fetched.items():
            with tarfile.open(archive) as source:
                source.extractall(work, filter='data')
            sources[name] = work / SOURCES[name]['directory']
        flags = ['-target', target, '-isysroot', sdk, '-O2']
        crypto_key = hashlib.sha256(json.dumps([SOURCES['openssl'], sdk, target, openssl_target,
                                                OPENSSL_CONFIG, identity['compiler']]).encode()).hexdigest()[:16]
        crypto = cache / ('crypto-' + crypto_key)
        crypto_record = crypto / 'sha256'
        if not (crypto_record.is_file() and (crypto / 'libcrypto.a').is_file() and
                crypto_record.read_text() == sha(crypto / 'libcrypto.a')):
            build_dir = work / 'crypto'
            build_dir.mkdir()
            configure = [openssl_target]
            if not host:
                config = build_dir / 'unixnu-ios.conf'
                config.write_text(OPENSSL_CONFIG)
                configure = ['--config=' + str(config), openssl_target]
            env = dict(os.environ, CC='xcrun clang', CFLAGS=' '.join(flags),
                       AR='xcrun ar', RANLIB='xcrun ranlib')
            run('perl', sources['openssl'] / 'Configure', *configure,
                'no-shared', 'no-tests', 'no-apps', 'no-asm', 'no-module', 'no-engine',
                '--prefix=' + str(build_dir / 'install'), cwd=build_dir, env=env)
            run('make', '-j' + str(min(os.cpu_count() or 4, 8)), 'build_libs', cwd=build_dir, env=env)
            crypto.mkdir(exist_ok=True)
            shutil.copytree(sources['openssl'] / 'include', crypto / 'include', dirs_exist_ok=True)
            shutil.copytree(build_dir / 'include', crypto / 'include', dirs_exist_ok=True)
            shutil.copyfile(build_dir / 'libcrypto.a', crypto / 'libcrypto.a')
            crypto_record.write_text(sha(crypto / 'libcrypto.a'))
        plist = sources['libplist']
        config = work / 'config.h'
        config.write_text('\n'.join('#define ' + name + ' 1' for name in (
            'HAVE_STRDUP', 'HAVE_STRNDUP', 'HAVE_STRERROR', 'HAVE_GMTIME_R', 'HAVE_LOCALTIME_R',
            'HAVE_TIMEGM', 'HAVE_STRPTIME', 'HAVE_MEMMEM', 'HAVE_TM_TM_GMTOFF', 'HAVE_TM_TM_ZONE',
            '__LITTLE_ENDIAN__')) + '\n#define PACKAGE_VERSION "2.7.0"\n')
        objects = []
        for source in sorted((plist / 'src').glob('*.c')) + sorted((plist / 'libcnary').glob('*.c')):
            if source.name == 'cnary.c':  # upstream demo main(), not library code
                continue
            obj = work / (source.stem + '.o')
            run('xcrun', 'clang', *flags, '-DHAVE_CONFIG_H', '-DLIBPLIST_STATIC', '-I', work,
                '-I', plist / 'include', '-I', plist / 'src', '-I', plist / 'libcnary/include', '-c', source, '-o', obj)
            objects.append(obj)
        run('xcrun', 'ar', 'rcs', work / 'libplist.a', *objects)
        ldid = sources['ldid']
        run('patch', '-p1', '-i', ROOT / 'ldid-adhoc.patch', cwd=ldid)
        run('xcrun', 'clang++', *flags, '-std=c++11', '-fvisibility=hidden', '-DLDID_VERSION="UniXNU-af86971"',
            '-I', ldid, '-I', crypto / 'include', '-I', plist / 'include',
            '-c', ROOT / 'ldid-library.cpp', '-o', work / 'ldid-library.o')
        run('xcrun', 'clang++', *flags, '-dynamiclib', work / 'ldid-library.o', crypto / 'libcrypto.a',
            work / 'libplist.a', '-install_name', install_name, '-Wl,-exported_symbol,' + EXPORT,
            '-Wl,-dead_strip', '-o', work / LIBRARY)
        exported = subprocess.check_output(['xcrun', 'nm', '-gU', '-j', str(work / LIBRARY)], text=True).split()
        if exported != [EXPORT]:
            raise ValueError('signer library exports more than ' + EXPORT + ': ' + ' '.join(exported))
        shutil.copyfile(work / LIBRARY, library)
        library.chmod(0o755)
        if host:
            run('xcrun', 'clang++', *flags, '-std=c++11', '-DLDID_VERSION="UniXNU-af86971"',
                '-I', ldid, '-I', crypto / 'include', '-I', plist / 'include',
                '-c', ldid / 'ldid.cpp', '-o', work / 'ldid.o')
            run('xcrun', 'clang++', *flags, work / 'ldid.o', crypto / 'libcrypto.a', work / 'libplist.a',
                '-o', tool)
            tool.chmod(0o755)
        # Keep relinkable objects for the statically linked LGPL dependency.
        shutil.copyfile(work / 'libplist.a', destination / 'libplist.a')
        shutil.copyfile(work / 'ldid-library.o', destination / 'ldid-library.o')
        shutil.copyfile(crypto / 'libcrypto.a', destination / 'libcrypto.a')
        licenses = destination / 'licenses'
        licenses.mkdir(exist_ok=True)
        for name, candidates in {'ldid': ['COPYING', 'LICENSE'], 'openssl': ['LICENSE.txt'],
                                 'libplist': ['COPYING.LESSER', 'COPYING']}.items():
            for filename in candidates:
                source = sources[name] / filename
                if source.is_file():
                    shutil.copyfile(source, licenses / (name + '-' + filename))
        record = dict(identity, sha256=sha(library), library=install_name, export=EXPORT, cache=str(destination))
        if host:
            record['tool'] = str(tool)
        report.write_text(json.dumps(record, indent=2) + '\n')
    install(library, output)
    return record


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', action='store_true')
    parser.add_argument('--target', help='clang target triple (default: arm64-apple-ios16.0)')
    parser.add_argument('--install-name', help='Mach-O install_name for libunixnu-ldid.dylib')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--metadata', type=Path)
    args = parser.parse_args()
    result = build(args.output.resolve(), args.host, args.target, args.install_name)
    if args.metadata:
        with args.metadata.open('x') as stream:
            stream.write(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2))
