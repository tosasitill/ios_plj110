#!/usr/bin/env python3
"""Stage pure-arm64 unixnu-corefp-helper + user-provided Android Apple Music
FairPlay ELF libraries into plj110/out/corefp-root for mailbox packaging.

Proprietary .so libraries are read strictly from gitignored .local/plj110/corefp/
and written strictly into gitignored plj110/out/corefp-root/. Never commit them.
"""
from __future__ import annotations

import argparse
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HELPER_BUILD = ROOT / 'plj110/apple-auth/corefp-helper/build.py'
HELPER_OUT = ROOT / 'plj110/out/corefp-helper-ios27'
HELPER_BIN = HELPER_OUT / 'bin/unixnu-corefp-helper'
SO_SRC = ROOT / '.local/plj110/corefp'
DEFAULT_OUT = ROOT / 'plj110/out/corefp-root'

COREFP_LIBS = (
    'libCoreFP.so',
    'libCoreADI.so',
    'libFPDIFor3P.so',
    'libCoreLSKD.so',
    'libstoreapi.so',
    'libc++_shared.so',
)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=Path, default=DEFAULT_OUT)
    ap.add_argument('--so-dir', type=Path, default=SO_SRC)
    args = ap.parse_args()

    out = args.out.resolve()
    so_dir = args.so_dir.resolve()
    if not (so_dir / 'libCoreFP.so').is_file():
        sys.exit(f'missing {so_dir / "libCoreFP.so"} (extract from your own Apple Music APK first)')

    if not HELPER_BIN.is_file():
        subprocess.run(
            [sys.executable, '-I', str(HELPER_BUILD), str(HELPER_OUT), 'ios27', '--pagesize', '16384'],
            check=True,
        )

    if out.exists():
        shutil.rmtree(out)

    bin_dest = out / 'private/var/plj110/corefp/bin/unixnu-corefp-helper'
    bin_dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(HELPER_BIN, bin_dest)
    bin_dest.chmod(0o755)

    lib_dest = out / 'private/var/db/unixnu-corefp/lib'
    lib_dest.mkdir(parents=True, exist_ok=True)
    copied = []
    for name in COREFP_LIBS:
        src = so_dir / name
        if src.is_file():
            dst = lib_dest / name
            shutil.copy2(src, dst)
            dst.chmod(0o644)
            copied.append((name, dst.stat().st_size))

    plist_dest = out / 'Library/LaunchDaemons/org.unixnu.corefp-helper.plist'
    plist_dest.parent.mkdir(parents=True, exist_ok=True)
    plist_data = {
        'Label': 'org.unixnu.corefp-helper',
        'ProgramArguments': [
            '/private/var/plj110/corefp/bin/unixnu-corefp-helper',
            '--socket',
            '/private/var/run/unixnu-corefp-helper.sock',
            '--adi-root',
            '/private/var/db/unixnu-corefp',
            '--lib',
            '/private/var/db/unixnu-corefp/lib/libCoreFP.so',
        ],
        'RunAtLoad': True,
        'KeepAlive': {'SuccessfulExit': False},
        'StandardErrorPath': '/private/var/log/unixnu-corefp-helper.log',
    }
    plist_dest.write_bytes(plistlib.dumps(plist_data, fmt=plistlib.FMT_XML))

    total = bin_dest.stat().st_size + plist_dest.stat().st_size + sum(sz for _, sz in copied)
    print(f'staged corefp-root: {out} ({len(copied)} libs, {total} B total)')


if __name__ == '__main__':
    main()
