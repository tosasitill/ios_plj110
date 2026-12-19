#!/usr/bin/env python3
"""Derive offline boot configurations for the one-file Bluetooth diagnostic."""
import argparse
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'plj110/tools'))
from shared import payload
from plj110_boot_defaults import board_defaults  # PLJ110-RENAME: module rename is B10 (boot defaults)

BT_STOCK = {'plj110_bt': '1', 'plj110_bt_init': '1', 'plj110_bt_fc': '1'}
SCOPED_KEYS = {'plj110_bt_root', 'plj110_bt_settings_diag', 'plj110_bt_audio_diag'}
# Each key below is consumed solely through plj110_arg() and the token's
# explicit value equals its pe_serial.c board default, so dropping the token
# changes nothing: plj110pl/plj110sl by the render engine, plj110_wifi_power by the Wi-Fi
# bring-up stage reader (PLJ110WifiNet.inc). Do not drop other defaults: some are
# read directly from the raw boot command line.
# plj110_bt* names are 4 bytes longer than plj110_bt* each; the derived line
# needs the extra default-equal drops below (all plj110_arg-only readers,
# verified 2026-12-19) to stay under BOOT_LINE_LENGTH.
COMPACT = ('plj110pl', 'plj110sl', 'plj110_wifi_power', 'plj110_wifi_real', 'plj110_dual_sim',
           'plj110_modem', 'plj110_torch', 'plj110_als', 'plj110_prox', 'plj110_bb')


def derive(base):
    tokens = base['boot_args']
    options = base['options']
    if (not isinstance(tokens, list) or not isinstance(options, list)
            or not all(isinstance(x, str) and x and not any(c.isspace() or c == '\0' for c in x)
                       for x in tokens)):
        raise ValueError('invalid boot argument list')
    keyed = {}
    for token in tokens:
        key, sep, val = token.partition('=')
        if key in keyed or key in SCOPED_KEYS:
            raise ValueError(f'duplicate or preconfigured selector: {key}')
        keyed[key] = val if sep else None
    if any(keyed.get(key) != value for key, value in BT_STOCK.items()):
        raise ValueError('use the full PLJ110 boot-device config with explicit board BT selectors')

    def fit(args):
        return len(' '.join(args).encode('utf-8')) < payload.BOOT_LINE_LENGTH

    defaults = board_defaults()
    results = {}
    for mode, selector, diag, audio in (('verify', '0', '1', '1'),
                                        ('install', '1', '1', '1'),
                                        ('rollback', '2', '0', '0')):
        args = list(tokens)
        if mode == 'rollback':
            args = [{'plj110_bt_init=1': 'plj110_bt_init=0', 'plj110_bt_fc=1': 'plj110_bt_fc=0'}.get(t, t)
                    for t in args]
        tail = [f'plj110_bt_root={selector}', f'plj110_bt_settings_diag={diag}',
                f'plj110_bt_audio_diag={audio}']
        for key in COMPACT:
            if fit(args + tail):
                break
            token = f'{key}={defaults.get(key)}'
            if defaults.get(key) is not None and token in args:
                args.remove(token)
        if not fit(args + tail):
            raise ValueError(f'{mode} boot line exceeds {payload.BOOT_LINE_LENGTH - 1} bytes')
        results[mode] = dict(base, boot_args=args + tail)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--boot-config', type=Path, default=ROOT / 'plj110/build/boot-device.json')
    parser.add_argument('--out', type=Path, required=True)
    a = parser.parse_args()
    try:
        configs = derive(json.loads(a.boot_config.read_text()))
        a.out.mkdir(parents=True, exist_ok=False)
        for mode, config in configs.items():
            file = a.out / f'boot-{mode}.json'
            with file.open('x') as out:
                json.dump(config, out, indent=2)
                out.write('\n')
            print(f'{mode}: {len(" ".join(config["boot_args"]).encode())} bytes, {file}')
    except (OSError, ValueError, KeyError) as e:
        sys.exit(f'settings_boot failed: {e}')


if __name__ == '__main__':
    main()
