"""Use test_system_decode.py's 1080p patterns. No device or network access."""
import argparse
from pathlib import Path
import re
from statistics import median
import subprocess


def run(client, mode, path, rebuild=False):
    option = '--metal-rebuild' if rebuild else '--metal'
    output = subprocess.check_output([client, mode, path, option], text=True, timeout=90)
    values = dict(re.findall(r'([a-zA-Z0-9_]+)=([^\s]+)', output))
    lo, hi = map(int, values['green'].split('..'))
    count = 1 if mode == 'heif' else 60
    if (values['target'] != '1920x1080' or hi-lo < 64 or values['scope'] != 'app' or
            values['backend'] != 'CI+Metal' or int(values['completed']) != count or
            int(values['reuse']) == int(rebuild) or int(values['withdrawals']) != (count if rebuild else 1)):
        raise ValueError(output)
    if count == 60:
        expected = 'x420' if '10le' in path.name else '420v'
        if values['render_input'] != expected or int(values['frames']) != count:
            raise ValueError(output)
    return values


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('client', type=Path)
    parser.add_argument('patterns', type=Path)
    parser.add_argument('--compare', action='store_true', help='3 paired runs, alternating order')
    args = parser.parse_args()
    run(args.client, 'heif', args.patterns/'pattern.heic')
    for name in ('yuv420p.mp4','yuv420p10le.mp4'):
        video = args.patterns/name
        run(args.client, 'hevc-software', video)
        cases = {False: [], True: []}
        for i in range(3 if args.compare else 1):
            for rebuild in ((True,False) if i % 2 else (False,True)):
                if rebuild and not args.compare:
                    continue
                cases[rebuild].append(run(args.client, 'hevc', video, rebuild))
        for rebuild, rows in cases.items():
            if not rows:
                continue
            keys = ['warm_render_ms', 'through_eof_ms', 'cpu_ms', 'peak_rss_MiB']
            if all(row.get('timed') == '59' for row in rows):
                keys.append('ci_kernel_ms')
            values = {key: median(float(row[key]) for row in rows) for key in keys}
            print(name, 'rebuild' if rebuild else 'reuse', 'runs', len(rows), values)
    print('Mac Metal: HEIC primary, Main/Main10 (default and hardware disabled) OK')


if __name__ == '__main__':
    main()
