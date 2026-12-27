import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location('battery', Path(__file__).with_name('monitor.py'))
battery = importlib.util.module_from_spec(spec)
spec.loader.exec_module(battery)
FULL = ('1', 'Full', '100', '17391000', '0', '4892000', '4892000')


def discharge(uv, current=2000000):
    return ('0', 'Discharging', '53', str(uv), str(current), '2592000', '4892000')


class BatteryTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name)
        self.log = self.path / 'samples.log'
        self.rec = battery.Recorder(self.path)
        self.policy = self.enterContext(patch.object(battery, 'policy', return_value=(0, 70, 80, 'Standard', '70', '80')))
        self.notice = self.enterContext(patch.object(self.rec.notices, 'send', return_value=True))
        self.close = self.enterContext(patch.object(self.rec.notices, 'close'))
        self.native = self.enterContext(patch.object(battery, 'native_critical', return_value=False))
        self.sync = self.enterContext(patch.object(battery.os, 'fdatasync'))

    def test_full_day(self):
        with patch.object(battery, 'append') as write:
            for now in range(0, 86400, 60):
                self.assertEqual(self.rec.record(FULL, now), 60)
            self.assertEqual(write.call_count, 288 + 1)  # 另有启动策略快照
            self.assertEqual(self.policy.call_count, 288)
            self.sync.assert_not_called()  # append 已替换；检查传入的同步请求
            self.assertEqual(sum(call.args[2] for call in write.call_args_list), 1)

    def test_unplug_and_alarm(self):
        self.rec.record(FULL, 0)
        self.rec.record(FULL, 60)
        self.assertEqual(self.rec.record(discharge(14500000), 62), 5)
        self.assertEqual(len(self.log.read_text().splitlines()), 4)
        self.assertEqual(self.sync.call_count, 2)
        for now, uv in enumerate((14000000, 13900000, 13600000, 13300000), 67):
            self.assertEqual(self.rec.record(discharge(uv), now), 1)
        self.assertEqual(self.notice.call_count, 2)
        self.assertEqual(self.sync.call_count, 4)
        self.rec.record(FULL, 71)
        self.rec.record(discharge(13600000), 72)
        self.assertEqual(self.notice.call_count, 3)
        self.assertEqual(len((self.path / 'policy.log').read_text().splitlines()), 1)

    def test_capture_load_release_without_continuous_fast_polling(self):
        self.assertEqual(self.rec.record(discharge(15100000, 4000000), 0), 1)
        self.assertEqual(self.rec.record(discharge(15400000, 1200000), 1), 1)
        self.assertEqual(self.rec.record(discharge(15400000, 1200000), 20), 5)
        self.rec.record(discharge(15100000, 4000000), 21)
        self.assertEqual(self.rec.record(FULL, 22), 60)

    def test_discharge_batch_and_stop(self):
        for now in range(0, 21, 5):
            self.rec.record(discharge(14500000), now)
        self.assertEqual(self.sync.call_count, 2)
        self.rec.flush()
        self.assertEqual(len(self.log.read_text().splitlines()), 6)
        self.assertEqual(self.sync.call_count, 2)

    def test_light_load_batches_without_forced_sync(self):
        for now in range(0, 65, 5):
            self.assertEqual(self.rec.record(discharge(16300000, 1000000), now), 5)
        self.assertEqual(self.sync.call_count, 1)
        self.assertEqual(len(self.log.read_text().splitlines()), 14)
        self.rec.record(discharge(13900000), 65)
        self.assertEqual(self.sync.call_count, 2)

    def test_disk_error_does_not_disable_alerts(self):
        with patch.object(battery, 'append', side_effect=OSError('full')), patch('builtins.print') as report:
            self.rec.record(discharge(13600000), 0)
            self.notice.assert_called_once()
            self.assertEqual(report.call_count, 2)  # 两种日志各报告一次
            self.assertFalse(self.rec.pending)
        self.rec.record(discharge(13600000), 60)
        self.assertTrue((self.path / 'policy.log').exists())
        self.assertFalse(self.rec.failed_logs)

    def test_notification_failure_is_rate_limited_even_when_voltage_fluctuates(self):
        self.notice.return_value = False
        for t, uv in enumerate((14000000, 14100000, 13900000, 13600000, 13800000, 13600000)):
            self.rec.record(discharge(uv), t)
        self.assertEqual(self.notice.call_count, 2)
        self.rec.record(discharge(13600000), 34)
        self.assertEqual(self.notice.call_count, 3)

    def test_jump_preserves_batch_even_without_status_change(self):
        for t, pct in [(0, '90'), (15, '91'), (30, '100')]:
            self.rec.record(('1', 'Charging', pct, *FULL[3:]), t)
        self.assertEqual(self.sync.call_count, 2)
        self.assertEqual(self.policy.call_count, 2)
        self.assertEqual(len(self.log.read_text().splitlines()), 4)
        self.assertFalse(self.rec.pending)

    def test_reference_uses_voltage_not_reported_capacity(self):
        ref = battery.Reference()
        row = ('0', 'Discharging', '53', '13088000', '4240000', '2592000', '4892000')
        for t in range(5):
            result = ref.update(row, t, 53, False)
        self.assertLessEqual(result['high'], 20)
        self.assertIn('偏高', result['event'])
        self.assertNotIn('low', ref.update(row, 120, 53, False))
        self.assertNotIn('low', ref.update(FULL, 121, 53, True))
        self.assertIsNone(battery.estimate(16, 0))
        self.assertIsNone(battery.estimate(15, 120))
        self.assertIsNone(battery.estimate(0, 40))
        self.assertGreater(battery.estimate(15, 60), battery.estimate(15, 20))

    def test_entertainment_drop_and_escalation(self):
        samples = (15297, 14667, 14760, 14746, 14653, 14551, 14397, 14607)
        with patch.object(battery.time, 'clock_gettime', side_effect=range(0, 40, 5)), patch('builtins.print'):
            for i, mv in enumerate(samples):
                self.assertEqual(self.rec.record(discharge(mv * 1000, 3500000), i * 5), 1)
                self.assertEqual(self.notice.call_count, 0 if i == 0 else 1 if i < 6 else 2)
        self.assertTrue(self.notice.call_args.kwargs['critical'])
        self.assertIn('18 秒', self.notice.call_args.args[1])
        self.assertIsNone(self.rec.reference.trend.minimum)
        self.rec.record(discharge(13900000), 40)
        self.assertEqual(self.notice.call_count, 3)

    def test_fast_sampling_and_trend_reset(self):
        ref = battery.Reference()
        for t in range(16):
            result = ref.update(discharge(14750000 - t * 23000), t, 53, False)
        self.assertEqual(result['trend'], 'near')
        self.assertTrue(result['fast'])
        for t, row in [(16, discharge(14600000)), (17, FULL), (18, discharge(14100000)),
                       (19, discharge(16000000)), (40, discharge(14200000))]:
            self.assertNotIn('trend', ref.update(row, t, 53, False))
        self.assertEqual(self.rec.record(discharge(15200000, 3000000), 0), 1)
        self.assertEqual(self.rec.record(discharge(15200000), 1), 1)

    def test_load_steps_recovery_and_reset(self):
        ref = battery.Reference()
        light = ('0', 'Discharging', '75', '15800000', '1000000')
        heavy = ('0', 'Discharging', '75', '14800000', '6000000')
        for t, row in enumerate((light, heavy, light, heavy, light, light, light)):
            result = ref.update(row, t * 5, 75, False)
            self.assertFalse(result['event'])
        self.assertEqual(result['r_mohm'], 200)
        self.assertGreater(result['v60'], result['v90'])
        self.assertNotIn('v60', ref.update(light, 50, 75, False))
        self.assertNotIn('r_mohm', ref.update(heavy, 55, 75, False))
        self.assertNotIn('v60', ref.update(FULL, 60, 75, False))
        self.assertNotIn('v60', ref.update(light, 65, 75, False))

    def test_load_advice_does_not_replace_jump_or_low_voltage(self):
        ref = battery.Reference()
        row = ('0', 'Discharging', '30', '14500000', '1000000')
        for t in range(3):
            result = ref.update(row, t, 30, False)
        self.assertTrue(result['load_warning'])
        self.assertLess(result['v60'], 14)
        self.assertIn('跳变', ref.update(row, 3, 40, True)['event'])
        self.assertNotIn('load_warning', ref.update(discharge(13900000), 4, 30, False))
        heavy = ('0', 'Discharging', '25', '14150000', '3000000', '1223000', '4892000')
        for t in range(5):
            self.rec.record(heavy, t)
        self.notice.assert_called_once()
        self.assertEqual(self.notice.call_args.args[0], '重载压降风险')
        self.rec.record(discharge(13500000), 5)
        self.assertEqual(self.notice.call_count, 2)

    def test_unplug_alert_takes_priority_over_jump(self):
        self.rec.record(FULL, 0)
        self.rec.record(discharge(13088000), 10)
        self.notice.assert_called_once()
        self.assertIn('危急', self.notice.call_args.args[0])

    def test_charging_anomaly_is_debounced(self):
        row = ('1', 'Charging', *FULL[2:])
        for t in range(4):
            self.rec.record(row, t * 15)
        self.notice.assert_not_called()
        for t in range(4, 12):
            self.rec.record(row, t * 15)
        self.notice.assert_called_once()

    def test_native_critical_owns_ordinary_warning(self):
        self.native.return_value = True
        for t in range(3):
            self.rec.record(discharge(13900000), t)
        self.native.assert_called_once()
        self.notice.assert_not_called()
        self.rec.record(discharge(13500000), 4)
        self.notice.assert_called_once()
        self.assertIn('危急', self.notice.call_args.args[0])

    def test_desktop_notification_replaces_and_closes(self):
        from gi.repository import GLib
        notices = battery.Notifications()
        proxy = notices.proxy = Mock()
        proxy.call_sync.return_value = GLib.Variant('(u)', (42,))
        notices.send('普通', '风险')
        notices.send('紧急', '接电', True)
        first, second = [call.args[1].unpack() for call in proxy.call_sync.call_args_list]
        self.assertEqual((first[1], second[1]), (0, 42))
        self.assertEqual((first[-1], second[-1]), (5000, 0))
        self.assertTrue(first[6]['suppress-sound'])
        self.assertEqual(second[6]['urgency'], 2)
        notices.close()
        self.assertEqual(proxy.call_sync.call_args.args[0], 'CloseNotification')
        self.assertEqual(proxy.call_sync.call_args.args[1].unpack(), (42,))
        self.assertEqual(notices.id, 0)
        notices.send('普通', '风险')
        notices.closed(proxy, None, 'NotificationClosed', GLib.Variant('(uu)', (42, 2)))
        self.assertEqual(notices.id, 0)

    def test_shutdown_notice_and_cancel(self):
        self.rec.runtime = self.path / 'runtime.json'
        with patch.object(battery, 'countdown', side_effect=[8, 7, None, 8]):
            for t in range(2):
                self.rec.record(discharge(13300000), t)
            self.notice.assert_called_once()
            self.assertIn('保护关机', self.notice.call_args.args[0])
            self.rec.record(discharge(14500000), 2)
            self.close.assert_called_once()
            self.rec.record(discharge(13300000), 3)
            self.assertEqual(self.notice.call_count, 2)
            self.rec.record(FULL, 4)
            self.assertEqual(self.notice.call_count, 2)
            self.assertEqual(self.rec.active, 0)

    def test_downgrade_does_not_immediately_renotify(self):
        for t, v in enumerate((13500000, 13900000, 14500000, 13900000, 13500000)):
            self.rec.record(discharge(v), t)
        self.notice.assert_called_once()
        self.close.assert_called()

    def test_system_snapshot(self):
        data = dict(UpdateTime=100, State=2, Percentage=0., WarningLevel=5, TimeToEmpty=0)
        fields = battery.system_fields
        self.assertEqual(fields(data, 'Discharging', 101), ('0', '', '5', '100'))
        for now in (99, 106):
            self.assertEqual(fields(data, 'Discharging', now), ('',) * 4)
        self.assertEqual(fields(data, 'Charging', 100), ('',) * 4)
        data.update(State=1, Percentage=30., TimeToFull=900)
        self.assertEqual(fields(data, 'Charging', 120)[:2], ('30', '900'))

    def test_system_threshold_and_legacy_rotation(self):
        old = battery.LEGACY_HEADER + 'old\n'
        self.log.write_text(old)
        previous = self.path / 'samples.log.1'
        previous.write_text('older')
        self.rec.telemetry = battery.Telemetry()
        with patch.object(self.rec.telemetry, 'sample', side_effect=[
                ('6', '90', '3', '100', '100', '1400'), ('5', '', '4', '105', '100', '1400')]):
            self.rec.record(discharge(14600000), 0)
            self.assertEqual(self.rec.record(discharge(14600000), 5), 1)
        self.assertEqual(previous.read_text(), old)
        self.assertEqual(next(self.path.glob('samples.legacy-*')).read_text(), 'older')
        header, _, row = self.log.read_text().splitlines()
        fields = dict(zip(header.split(','), row.split(','), strict=True))
        self.assertEqual((fields['percent'], fields['system_pct'], fields['warning']), ('53', '5', '4'))
        self.assertEqual(self.sync.call_count, 2)

    def test_rotation(self):
        battery.append(self.log, 'old\n')
        battery.append(self.log, 'new\n', limit=1)
        self.assertEqual(self.log.read_text(), battery.HEADER + 'new\n')
        self.assertEqual((self.path / 'samples.log.1').read_text(), battery.HEADER + 'old\n')
