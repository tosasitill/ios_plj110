#!/usr/bin/env python3
"""Host test for the software decoder engines (vt_soft_engine).

Generates Douyin-shaped samples (720x1280 and 1080x1920, 30fps, B-frames)
with ffmpeg when available, compiles test_soft_engine.cc + vt_soft_engine.cc
against the pinned engine sources in .local/plj110/softdec (fetch them first
via build.py), and asserts every access unit returns exactly one picture
with its token. Prints decode fps for performance tracking; host fps is an
upper bound, not a device claim.

Usage: python3 -I plj110/hevc/test_soft_decoder.py [workdir]
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
CACHE = Path(os.environ.get(
    'PLJ110_SOFTDEC_DIR',
    HERE.parent.parent / '.local' / 'plj110' / 'softdec'))


def run(cmd):
    print('+', ' '.join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def main():
    work = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE.parent / 'out' / 'softdec-test'
    work.mkdir(parents=True, exist_ok=True)
    ffmpeg = shutil.which('ffmpeg') or '/opt/homebrew/bin/ffmpeg'
    if not Path(ffmpeg).exists():
        print('SKIP: ffmpeg not found; cannot generate samples')
        return 0
    de265 = CACHE / 'libde265-1.0.15'
    oh = CACHE / 'openh264-2.6.0'
    if not de265.is_dir() or not oh.is_dir():
        print(f'SKIP: engine sources missing under {CACHE}; run build.py first')
        return 0
    samples = [
        ('hevc', '720x1280', 'libx265', '28', 'hevc_mp4toannexb', 'h265', 4),
        ('hevc', '1080x1920', 'libx265', '28', 'hevc_mp4toannexb', 'h265', 4),
        ('h264', '720x1280', 'libx264', '23', 'h264_mp4toannexb', 'h264', 1),
    ]
    for codec, size, encoder, crf, bsf, ext, threads in samples:
        mp4 = work / f'{codec}-{size}.mp4'
        raw = work / f'{codec}-{size}.{ext}'
        if not raw.exists():
            run([ffmpeg, '-v', 'error', '-f', 'lavfi', '-i',
                 f'testsrc2=size={size}:rate=30:duration=10',
                 '-c:v', encoder, '-preset', 'medium', '-crf', crf,
                 '-pix_fmt', 'yuv420p', '-movflags', '+faststart', mp4, '-y'])
            run([ffmpeg, '-v', 'error', '-i', mp4, '-c', 'copy',
                 '-bsf:v', bsf, raw, '-y'])
    # Build engine objects for macOS arm64 (host only).
    sdk = '/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk'
    cxx = '/opt/homebrew/opt/llvm/bin/clang++'
    if not Path(cxx).exists():
        cxx = shutil.which('clang++')
    common = [cxx, '-O3', '-isysroot', sdk, '-arch', 'arm64', '-std=c++14',
              '-Wno-unused-parameter', '-Wno-deprecated-declarations']
    obj_dir = work / 'obj'
    obj_dir.mkdir(exist_ok=True)
    (obj_dir / 'config.h').write_text(
        '#define HAVE_ARM 1\n#define HAVE_POSIX_MEMALIGN 1\n')
    objects = []
    de265_sources = """alloc_pool bitstream cabac configparam contextmodel
    de265 deblock decctx dpb fallback-dct fallback-motion fallback image-io
    image intrapred md5 motion nal-parser nal pps quality refpic sao scan
    sei slice sps threads transform util visualize vps vui""".split()
    flags = common + [f'-I{obj_dir}', f'-I{de265}', f'-I{de265}/libde265',
                      '-DLIBDE265_EXPORTS', '-DHAVE_POSIX_MEMALIGN=1',
                      '-DHAVE_ARM=1']
    for name in de265_sources:
        obj = obj_dir / f'de265-{name}.o'
        if not obj.exists():
            run(flags + ['-c', de265 / 'libde265' / f'{name}.cc', '-o', obj])
        objects.append(obj)
    obj = obj_dir / 'de265-arm.o'
    if not obj.exists():
        run(flags + ['-c', de265 / 'libde265/arm/arm.cc', '-o', obj])
    objects.append(obj)
    inc = [f'-I{oh}/codec/api/wels', f'-I{oh}/codec/common/inc',
           f'-I{oh}/codec/decoder/core/inc', f'-I{oh}/codec/decoder/plus/inc']
    for pattern in ('codec/common/src/*.cpp', 'codec/decoder/core/src/*.cpp',
                    'codec/decoder/plus/src/*.cpp'):
        for src in sorted(oh.glob(pattern)):
            obj = obj_dir / ('oh-' + str(src.relative_to(oh)).replace('/', '_') + '.o')
            if not obj.exists():
                run(common + inc + ['-c', src, '-o', obj])
            objects.append(obj)
    for pattern in ('codec/common/arm64/*.S', 'codec/decoder/core/arm64/*.S'):
        for src in sorted(oh.glob(pattern)):
            obj = obj_dir / ('oh-' + str(src.relative_to(oh)).replace('/', '_') + '.o')
            if not obj.exists():
                run(common + inc + ['-c', src, '-o', obj])
            objects.append(obj)
    binary = work / 'test_soft_engine'
    run(common + [f'-I{HERE}', f'-I{de265}', f'-I{oh}',
                  HERE / 'test_soft_engine.cc', HERE / 'vt_soft_engine.cc',
                  *objects, '-o', binary])
    for codec, size, encoder, crf, bsf, ext, threads in samples:
        run([binary, codec, work / f'{codec}-{size}.{ext}', threads])
    print('SOFTDEC HOST TEST PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
