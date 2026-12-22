# SPDX-License-Identifier: BSD-2-Clause-Patent
from pathlib import Path
import runpy
import unittest

collection = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/build-support/collection.py'))


class TrackpadBinding(unittest.TestCase):
    def setUp(self):
        self.stock = {
            'CFBundleIdentifier': collection['MT_DRIVER'],
            'IOClass': 'AppleMultitouchTrackpadHIDEventDriver',
            'IOProviderClass': 'IOHIDInterface', 'VendorID': 1452, 'ProductIDArray': [613],
            'DeviceUsagePairs': [{'DeviceUsage': 2, 'DeviceUsagePage': 1}],
            'DefaultMultitouchProperties': {'ForceSupported': True, 'ActuationSupported': True},
        }
        self.rules = {collection['MT_RULE']: self.stock}
        self.bundles = [{'CFBundleIdentifier': collection['TOPCASE'], 'IOKitPersonalities': self.rules}]
        collection['cover_personality'](self.bundles)

    def check(self):
        collection['check_trackpad'](self.bundles, {collection['MT_DRIVER']})

    def test_donor_without_transport(self):
        self.check()

    def test_stock_parent(self):
        self.stock['IOParentMatch'] = {'IOProviderClass': 'BaldurCoverHID'}
        with self.assertRaises(ValueError):
            self.check()

    def test_stock_capabilities(self):
        for key in ('ForceSupported', 'ActuationSupported'):
            with self.subTest(key=key):
                self.stock['DefaultMultitouchProperties'][key] = False
                with self.assertRaises(ValueError):
                    self.check()
                self.stock['DefaultMultitouchProperties'][key] = True

    def test_transport(self):
        for name, rule in self.rules.items():
            with self.subTest(rule=name):
                rule['Transport'] = 'USB'
                self.check()
                rule['Transport'] = 'Bluetooth'
                with self.assertRaises(ValueError):
                    self.check()
                del rule['Transport']
