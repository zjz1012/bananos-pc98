"""Regression tests for the PC-98 shelf entry, using only temporary files."""
from pathlib import Path
import runpy
import tempfile
import unittest
from contextlib import redirect_stdout
from io import StringIO

module = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'app/merge-systems.py'))
launcher = '/data/store/apps/bananos-pc98/launch.sh'


class Shelf(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / 'systems.conf'

    def change(self, mode):
        with redirect_stdout(StringIO()):
            self.assertEqual(module['main'](['merge', str(self.path), mode, '--run', launcher]), 0)
        return self.path.read_bytes()

    def test_round_trip(self):
        for old in (b'', b'[gba]\nname = GBA', b'[gba]\r\nname = GBA\r\n\r\n'):
            self.path.write_bytes(old)
            first = self.change('--install')
            self.assertEqual(first.count(b'[pc98]'), 1)
            self.assertEqual(self.change('--install'), first)
            self.assertEqual(self.change('--remove'), old)
            self.assertEqual(self.change('--remove'), old)

    def test_custom(self):
        for header in (b'[pc98]', b'[ PC98 ]', b'\xef\xbb\xbf[pc98]', b'[pc98]\n[pc98]'):
            original = header + b'\r\nrun = custom %ROM%\r\n[gb]\r\n'
            self.path.write_bytes(original)
            for action in ('--install', '--install', '--remove'):
                self.assertEqual(self.change(action), original)

    def test_edited(self):
        original = self.change('--install').replace(b'performance', b'steady')
        self.path.write_bytes(original)
        self.assertEqual(self.change('--install'), original)
        self.assertEqual(self.change('--remove'), original)

    def test_new_neighbor(self):
        neighbor = b'\n[nes]\nname = NES\n'
        self.path.write_bytes(self.change('--install') + neighbor)
        self.assertEqual(self.change('--remove'), neighbor)

    def test_legacy(self):
        old = ''.join(module['pc98_block'](launcher)).encode()
        self.path.write_bytes(old)
        self.assertEqual(self.change('--install').count(b'[pc98]'), 1)
        self.assertEqual(self.change('--remove'), b'')


if __name__ == '__main__':
    unittest.main()
