"""Exercise application lifetime and handoff without touching hardware."""
import importlib.machinery
import importlib.util
from pathlib import Path
import unittest
from unittest.mock import patch

loader = importlib.machinery.SourceFileLoader('launcher', str(Path(__file__).with_name('clevo-run')))
launcher = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
loader.exec_module(launcher)


class Handoff(unittest.TestCase):
    def simulate(self, overrides, failure=False):
        before = dict(backend='native', profile='静音', follow=True, battery={'ac': 1}, fan='cross')
        active = dict(before, profile='performance', follow=False, fan='auto')
        with (patch.object(launcher, 'request', side_effect=[before, active, dict(active, **overrides), before]) as call,
              patch.object(launcher.signal, 'signal')):
            if failure:
                with self.assertRaises(FileNotFoundError):
                    launcher.run('performance', ['/nonexistent/clevo-test'])
            else:
                self.assertEqual(launcher.run('performance', ['/usr/bin/true']), 0)
        return call.call_args.args

    def test_return_to_automatic(self):
        self.assertEqual(self.simulate({}), ('profile', 'follow'))

    def test_missing_binary(self):
        self.assertEqual(self.simulate({}, failure=True), ('profile', 'follow'))

    def test_release_even_when_profile_already_uses_auto(self):
        before = dict(backend='native', profile='quiet', hold=True, fan='auto')
        with patch.object(launcher, 'request', return_value=before) as call:
            with self.assertRaisesRegex(RuntimeError, '已手动交还'):
                launcher.run('performance', ['/usr/bin/true'])
            call.assert_called_once_with('status', '--json')
        self.assertEqual(self.simulate({'hold': True}), ('status', '--json'))

    def test_respect_user_and_power_source(self):
        for changes in [{'fan': 'independent'}, {'profile': 'quiet'}, {'battery': {'ac': 0}}, {'fault': 'sensor'}, {'follow': True}]:
            self.assertEqual(self.simulate(changes), ('status', '--json'))


if __name__ == '__main__':
    unittest.main()
