"""Mac-only, optional integration check on locally generated, unprotected test patterns.

Only this fixture producer needs ffmpeg with libx265 and sips, not the iOS build.
The output directory must be new. Never reads a device or the user's media.
"""
import argparse
from pathlib import Path
import re
import subprocess


def run(*args, expected=0):
    p = subprocess.run(args, text=True, stdout=subprocess.PIPE, timeout=90)
    if p.returncode != expected:
        raise RuntimeError(f'{args[0]} returned {p.returncode}, expected {expected}')
    print(p.stdout, end='')
    return p.stdout


def check_pixels(output, expected):
    levels = re.search(r'(?:grey|y8)=(\d+)\.\.(\d+)', output)
    if expected not in output or not levels or int(levels[2]) - int(levels[1]) < 64:
        raise ValueError(f'wrong dimensions, storage or luma for testsrc2: {output}')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('client', type=Path)
    ap.add_argument('out', type=Path)
    args = ap.parse_args()
    args.out.mkdir()
    make = ['ffmpeg', '-nostdin', '-v', 'error', '-n', '-f', 'lavfi', '-i',
            'testsrc2=size=1920x1080:rate=30']
    for fmt, storage in [('yuv420p', '420v'), ('yuv420p10le', 'x420')]:
        movie = args.out / (fmt + '.mp4')
        run(*make, '-frames:v', '60', '-pix_fmt', fmt, '-c:v', 'libx265', '-preset', 'ultrafast',
            '-x265-params', 'pools=2:frame-threads=1:bframes=3:log-level=error', '-tag:v', 'hvc1', movie)
        for mode in ('hevc', 'hevc-software'):
            print(fmt, mode)
            output = run(args.client, mode, movie)
            check_pixels(output, 'first=1920x1080 format=' + storage)
            if 'frames=60 ' not in output or (mode == 'hevc-software' and 'hardware=yes' in output):
                raise ValueError('missed output or unexpected hardware selection')
    png, heic = args.out / 'pattern.png', args.out / 'pattern.heic'
    run(*make, '-frames:v', '1', png)
    run('sips', '-s', 'format', 'heic', png, '--out', heic)
    check_pixels(run(args.client, 'heif', heic), 'primary=1920x1080')
    run(args.client, 'heif', png, expected=1)
    print('Mac only: 4 x 60 frames, HEIC primary and PNG rejection OK')


if __name__ == '__main__':
    main()
