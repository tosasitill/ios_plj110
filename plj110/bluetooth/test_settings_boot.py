#!/usr/bin/env python3
"""Verify derived diagnostic boot options without building or touching devices."""
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import settings_boot as settings


class BootSettings(unittest.TestCase):
    def setUp(self):
        self.base = json.loads((settings.ROOT / 'plj110/build/boot-device.json').read_text())

    def test_modes_preserve_unrelated_options(self):
        configs = settings.derive(self.base)
        for mode, root, diag, audio in (('verify', 0, 1, 1), ('install', 1, 1, 1),
                                        ('rollback', 2, 0, 0)):
            opts = configs[mode]
            self.assertEqual(opts['options'], self.base['options'])
            args = opts['boot_args']
            self.assertEqual(args[-3:], [f'plj110_bt_root={root}', f'plj110_bt_settings_diag={diag}',
                                         f'plj110_bt_audio_diag={audio}'])
            self.assertLess(len(' '.join(args).encode()), settings.payload.BOOT_LINE_LENGTH)
            if mode == 'rollback':
                self.assertIn('plj110_bt_init=0', args)
                self.assertIn('plj110_bt_fc=0', args)
            else:
                self.assertIn('plj110_bt_init=1', args)
                self.assertIn('plj110_bt_fc=1', args)
            changed = {'plj110pl', 'plj110sl', 'plj110_wifi_power', 'plj110_wifi_real', 'plj110_dual_sim',
                       'plj110_modem', 'plj110_torch', 'plj110_als', 'plj110_prox', 'plj110_bb',
                       'plj110_bt_init', 'plj110_bt_fc'}
            self.assertEqual([t for t in args[:-3] if t.partition('=')[0] not in changed],
                             [t for t in self.base['boot_args'] if t.partition('=')[0] not in changed])
        self.assertIn('plj110pl=1', self.base['boot_args'])

    def test_fails_closed_if_cannot_fit_or_mode_is_preconfigured(self):
        with patch.object(settings, 'board_defaults', return_value={'plj110pl': 0, 'plj110sl': 0}):
            with self.assertRaisesRegex(ValueError, 'exceeds'):
                settings.derive(self.base)
        for value in ('plj110_bt_root=1', 'plj110_bt_settings_diag=0', 'plj110_bt_audio_diag=1', 'plj110_bt_init=0'):
            with self.assertRaisesRegex(ValueError, 'preconfigured selector'):
                settings.derive(dict(self.base, boot_args=[*self.base['boot_args'], value]))


if __name__ == '__main__':
    unittest.main()
