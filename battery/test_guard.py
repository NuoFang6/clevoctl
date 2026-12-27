"""Low voltage simulations never invoke the real poweroff operation."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location('guard', Path(__file__).with_name('guard.py'))
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)


class GuardTests(unittest.TestCase):
    def setUp(self):
        self.transitioning = self.enterContext(patch.object(guard, 'transitioning', return_value=False))

    def test_elapsed_tiers(self):
        for uv, seconds in guard.STAGES:
            g = guard.Guard()
            request = Mock()
            for t in range(seconds):
                self.assertEqual(guard.step(g, (uv, 0), t, lambda: (uv, 0), request), seconds - t)
                request.assert_not_called()
            with patch('builtins.print'):
                self.assertEqual(guard.step(g, (uv, 0), seconds, lambda: (uv, 0), request), 0)
            request.assert_called_once_with()

    def test_single_dip_recovery_and_suspend(self):
        g = guard.Guard()
        self.assertEqual(g.update((13_300_000, 0), 0), 1)
        self.assertEqual(g.update((14_000_000, 0), 1), 69)
        self.assertEqual(g.update((13_500_000, 0), 2), 2)
        self.assertEqual(g.update((13_500_000, 0), 300), 2)
        self.assertIsNone(g.update(None, 301))
        self.assertIsNone(g.update((0, 0), 302))
        self.assertEqual(g.update((13_800_000, 0), 303), guard.FALLBACK)
        self.assertEqual(g.update((13_600_000, 0), 304), 2)
        self.assertEqual(g.update((13_700_000, 0), 305), guard.FALLBACK - 2)

    def test_recheck_cancels_when_plugged_or_voltage_recovers(self):
        low = (13_300_000, 0)
        for confirm in (None, (0, 0), (13_500_000, 0), (15_000_000, 0)):
            g = guard.Guard()
            request = Mock()
            g.update(low, 0)
            self.assertIsNone(guard.step(g, low, 1, lambda: confirm, request))
            request.assert_not_called()

    def test_burst_margin_and_boot(self):
        for boot, uv, seconds in [(True, 14_680_000, 3), (False, 14_480_000, guard.FALLBACK)]:
            low = (uv, 20)
            g = guard.Guard(boot)
            for w in (30, 80):
                self.assertIsNone(g.update((uv, w), -4 + w / 100))
            request = Mock()
            for t in range(seconds):
                self.assertEqual(guard.step(g, low, t, lambda: low, request), seconds - t)
            request.assert_not_called()
            with patch('builtins.print'):
                self.assertEqual(guard.step(g, low, seconds, lambda: low, request), 0)
            request.assert_called_once_with()
        self.assertEqual(guard.Guard().update((14_580_000, 20), 0), 70)
        self.assertEqual(guard.Guard(True).update((14_900_000, 0), 0), 3)
        self.assertIsNone(guard.Guard(True).update((15_100_000, 0), 0))
        self.assertIsNone(guard.step(g, low, seconds + 1, lambda: (uv, 30), request))
        request.assert_called_once_with()

    def test_native_action_first(self):
        low = (13_800_000, 60)
        g = guard.Guard()
        request = Mock()
        self.transitioning.return_value = True
        for t in range(guard.FALLBACK):
            self.assertGreater(guard.step(g, low, t, lambda: low, request), 0)
        self.transitioning.assert_not_called()
        self.assertGreater(guard.FALLBACK, 3 + 20)
        self.assertIsNone(guard.step(g, low, guard.FALLBACK, lambda: low, request))
        request.assert_not_called()
        self.assertEqual(g.update(low, guard.FALLBACK + 1), guard.FALLBACK)
        self.assertEqual(guard.Guard(boot=True).update((14_000_000, 0), 0), 3)

    def test_login_waits_for_telemetry_and_never_releases_during_shutdown(self):
        with patch.object(guard, 'on_ac', return_value=False):
            self.assertFalse(guard.ready(None, None, 2))
            self.assertFalse(guard.ready((14_500_000, 0), None, 2))
            self.assertTrue(guard.ready((15_000_000, 20), None, 1))
            self.assertTrue(guard.ready(None, None, 5))
            for left in (3, 0):
                self.assertFalse(guard.ready((14_500_000, 20), left, 10))
        with patch.object(guard, 'on_ac', return_value=True):
            self.assertTrue(guard.ready(None, None, 0))

    def test_kernel_sources_only(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(guard, 'POWER', Path(directory)):
            ac = guard.POWER / 'AC/online'
            bat = guard.POWER / 'BAT0/uevent'
            ac.parent.mkdir()
            bat.parent.mkdir()
            for online, status, present, uv, expected in [
                ('1', 'Discharging', 1, 12000000, None), ('0', 'Charging', 1, 12000000, None),
                ('0', 'Discharging', 0, 12000000, None), ('?', 'Discharging', 1, 12000000, None),
                ('0', 'Discharging', 1, 'bad', None), ('0', 'Discharging', 1, 0, None),
                ('0', 'Discharging', 1, 13088000, (13088000, 0))]:
                ac.write_text(online)
                bat.write_text(f'POWER_SUPPLY_PRESENT={present}\nPOWER_SUPPLY_STATUS={status}\n'
                               f'POWER_SUPPLY_VOLTAGE_NOW={uv}\nPOWER_SUPPLY_CAPACITY=100\n')
                self.assertEqual(guard.sample(), expected)
            with bat.open('a') as stream:
                stream.write('POWER_SUPPLY_CURRENT_NOW=2000000\n')
            self.assertEqual(guard.sample(), (13088000, 26.176))
