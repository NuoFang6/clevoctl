"""CV15S 电池监控；只读硬件，不参与 PowerDevil 策略切换。"""
from bisect import bisect_right
from collections import deque
from datetime import datetime
import json
import math
from pathlib import Path
from statistics import linear_regression, median
import os
import signal
import time

POWER = Path('/sys/class/power_supply')
SETUP = Path('/sys/firmware/efi/efivars/Setup-ec87d643-eba4-4bb5-a1e5-3f3e36b20da9')
STATE = Path.home() / '.local/state/cv15s-battery'
LEGACY_HEADER = 'time,boot,uptime_s,AC,status,percent,uV,uA,uAh,full_uAh,mode,start,stop\n'
HEADER = (LEGACY_HEADER.rstrip() + ',system_pct,eta_s,warning,updated_s,cpu_max_pct,gt_max_mhz,guard_s\n')
FIELDS = ('STATUS', 'CAPACITY', 'VOLTAGE_NOW', 'CURRENT_NOW', 'CHARGE_NOW', 'CHARGE_FULL')


def read(path):
    try:
        return path.read_text().strip()
    except OSError:
        return '?'


def policy():
    try:
        data = SETUP.read_bytes()[4:]
    except OSError:
        data = b''
    saved = tuple(data[0xbbc:0xbbf]) if len(data) in (0x20ae, 0x20b2) else ('?',) * 3
    return saved + tuple(read(POWER / 'BAT0' / key) for key in (
        'charge_type', 'charge_control_start_threshold', 'charge_control_end_threshold'))


def sample():
    data = dict(line.partition('=')[::2] for line in read(POWER / 'BAT0/uevent').splitlines())
    return (read(POWER / 'AC/online'), *(data.get('POWER_SUPPLY_' + k, '?') for k in FIELDS))


def schedule(ac, status, uv):
    # 采样间隔、批量写入间隔、告警级别。电压阈值仅用于本机四串电池。
    if ac == '0' or status == 'Discharging':
        if 0 < uv <= 13_600_000:
            return 1, 2, 2
        if 0 < uv <= 14_000_000:
            return 1, 5, 1
        return 5, 60 if uv > 15_000_000 else 15, 0
    if ac == '1' and status == 'Full':
        return 60, 300, 0
    if ac == '1' and status in ('Charging', 'Not charging'):
        return 15, 120, 0
    return 5, 15, 0


# Median pack voltages at 30 W, in 5-point steps. See docs/battery-investigation.md.
CURVE = (12.968, 13.705, 14.118, 14.257, 14.388, 14.484, 14.601, 14.655,
         14.715, 14.818, 14.916, 15.026, 15.268, 15.414, 15.599, 15.761,
         15.949, 16.147, 16.352, 16.525, 16.733)


def estimate(volts, watts):
    if not (12 <= volts <= 17.7 and 14 <= watts <= 82):
        return None
    return interpolate(CURVE, volts + 0.015 * (watts - 30))


def interpolate(curve, v):
    i = min(len(curve) - 2, max(0, bisect_right(curve, v) - 1))
    fraction = (v - curve[i]) / (curve[i + 1] - curve[i])
    return max(0, min(100, (i + fraction) * 5))


class VoltageTrend:
    def __init__(self):
        self.points = deque(maxlen=20)
        self.minimum = None
        self.until = 0

    def update(self, result, now, volts):
        if not 12 <= volts <= 17.7:
            self.points.clear()
            self.minimum = None
            return
        self.points.append((now, volts))
        while now - self.points[0][0] > 16:
            self.points.popleft()
        if self.minimum is not None and (now >= self.until or volts >= self.minimum + 0.15):
            self.minimum = None
        if volts <= 14 or volts >= 14.8:
            self.minimum = None
            return
        # Allow for timer jitter, but never extrapolate a single load step.
        short = max(v for t, v in self.points if now - t <= 5.5) - volts
        start, first = self.points[0]
        drop = first - volts
        falling = len(self.points) >= 4 and volts < self.points[-2][1] <= self.points[-3][1]
        eta = None
        if falling and now - start >= 10 and volts < 14.6:
            times, values = zip(*self.points)
            slope = linear_regression(times, values).slope
            if slope <= -0.005 and (volts - 14) / -slope <= 30:
                eta = math.ceil((volts - 14) / -slope)
                result['fall_mv_s'] = round(-slope * 1000)
        if eta is not None or short >= 0.5 or (falling and now - start >= 14 and drop >= 0.25):
            self.minimum = volts
            self.until = now + 10
        if self.minimum is None:
            return
        self.minimum = min(self.minimum, volts)
        result['trend'] = 'near' if eta is not None else 'drop'
        if eta is not None:
            text = f"电压下降约 {result['fall_mv_s']} mV/s，若持续约 {eta} 秒将到 14 V"
        else:
            text = f'近期电压急降，距 14 V 仅 {volts - 14:.2f} V'
        result.update(load_warning=True, event=text + '，请降低负载或接电')


class LoadMargin:
    """Estimate loaded pack voltage for advice only, never for the shutdown guard."""
    def __init__(self):
        self.previous = None
        self.steps = deque(maxlen=9)
        self.window = deque(maxlen=3)

    def update(self, result, now, volts, watts):
        if not (12 <= volts <= 17.7 and 5 <= watts <= 120):
            self.previous = None
            self.window.clear()
            self.steps.clear()
            return
        amps = watts / volts
        if self.previous:
            old_v, old_a = self.previous
            delta = amps - old_a
            if abs(delta) >= 1.2:
                resistance = (old_v - volts) / delta
                # Reject inverted and extreme steps: EC current and voltage can lag one another.
                if 0.06 <= resistance <= 0.4:
                    self.steps.append((now, resistance))
        self.previous = volts, amps
        while self.steps and now - self.steps[0][0] > 600:
            self.steps.popleft()
        slope = 0.015
        if len(self.steps) >= 3:
            resistance = median(r for _, r in self.steps)
            result['r_mohm'] = round(resistance * 1000)
            slope = resistance / volts
        self.window.append((volts, watts))
        if len(self.window) < 3:
            return
        for target in (60, 90):
            result[f'v{target}'] = round(median(v + slope * (w - target) for v, w in self.window), 3)
        if volts <= 14 or result['event']:
            return
        if all(w >= 40 and v <= 14.2 for v, w in self.window):
            text = '持续重载，电压接近低压线，请降低负载或接电'
        elif result['v60'] <= 14 or result['v90'] <= 13.6:
            target = 60 if result['v60'] <= 14 else 90
            text = f'负载达到 {target} W 时电压可能偏低，请避免重载或接电'
        else:
            return
        result.update(load_warning=True, event=text)


class Reference:
    def __init__(self):
        self.load = LoadMargin()
        self.trend = VoltageTrend()
        self.window = deque(maxlen=5)
        self.last = None
        self.held = 0
        self.divergence = 0

    def update(self, values, now, old_pct, jump):
        ac, status, raw, voltage, current, *_ = values
        volts = int(voltage) / 1e6 if voltage.isdigit() else 0
        watts = volts * abs(int(current)) / 1e6 if current.removeprefix('-').isdigit() else 0
        pct = int(raw) if raw.isdigit() else None
        if self.last is not None and now - self.last > 35:
            self.held = 0
        discharge = ac == '0' and status == 'Discharging'
        if not discharge or (self.last is not None and not 0 < now - self.last <= 12):
            self.load = LoadMargin()
            self.trend = VoltageTrend()
            self.window.clear()
            self.divergence = 0
        self.last = now
        value = estimate(volts, watts) if discharge else None
        result = {'ac': ac, 'status': status, 'pct': pct, 'volts': volts, 'event': ''}
        if value is None:
            self.window.clear()
            self.divergence = 0
        else:
            self.window.append(value)
            if len(self.window) >= 3:
                mid = median(self.window)
                margin = 15 if max(self.window) - min(self.window) >= 12 else 10
                low = max(0, 5 * math.floor((mid - margin) / 5))
                high = min(100, 5 * math.ceil((mid + margin) / 5))
                result.update(low=low, high=high)
                self.divergence = self.divergence + 1 if pct is not None and pct - high >= 10 else 0
                if self.divergence >= 3:
                    result['event'] = '固件电量可能偏高，请提前接电'
        if jump:
            result['event'] = f'电量跳变 {old_pct}% → {pct}%'
        if ac == '1' and pct == 0 and status in ('Not charging', 'Full'):
            result['event'] = '接电后仍为 0% 且未充电，请检查指示灯和充电模式'
        self.held = self.held + 1 if ac == '1' and status == 'Charging' and pct == 100 else 0
        if self.held >= 5:
            result['event'] = '显示 100% 仍在充电，请结合电流判断'
        if discharge:
            self.load.update(result, now, volts, watts)
            if not jump:
                self.trend.update(result, now, volts)
            if watts >= 40 or 'trend' in result:
                result['fast'] = True
        return result


class Notifications:
    """One replaceable desktop notification; never create or activate a window."""
    def __init__(self):
        self.proxy = None
        self.id = 0

    def closed(self, proxy, sender, signal, params):
        if signal == 'NotificationClosed' and params.unpack()[0] == self.id:
            self.id = 0

    def reset(self, *_):
        self.id = 0

    def send(self, title, body, critical=False):
        from gi.repository import Gio, GLib
        try:
            if self.proxy is None:
                name = 'org.freedesktop.Notifications'
                self.proxy = Gio.DBusProxy.new_for_bus_sync(
                    Gio.BusType.SESSION, Gio.DBusProxyFlags.DO_NOT_LOAD_PROPERTIES, None,
                    name, '/org/freedesktop/Notifications', name, None)
                self.proxy.connect('g-signal', self.closed)
                self.proxy.connect('notify::g-name-owner', self.reset)
            hints = {'urgency': GLib.Variant('y', 2 if critical else 1),
                     'transient': GLib.Variant('b', True),
                     'suppress-sound': GLib.Variant('b', not critical)}
            args = GLib.Variant('(susssasa{sv}i)', (
                'Clevo 控制中心', self.id, 'battery-caution' if critical else 'battery',
                title, GLib.markup_escape_text(body), [], hints, 0 if critical else 5000))
            reply = self.proxy.call_sync('Notify', args, Gio.DBusCallFlags.NONE, 500, None)
            self.id, = reply.unpack()
            return True
        except GLib.Error as error:
            print(f'电池通知失败：{error}', flush=True)
            return False

    def close(self):
        if not self.id:
            return
        from gi.repository import Gio, GLib
        try:
            self.proxy.call_sync('CloseNotification', GLib.Variant('(u)', (self.id,)),
                                 Gio.DBusCallFlags.NO_AUTO_START, 500, None)
        except GLib.Error as error:
            print(f'撤回电池通知失败：{error}', flush=True)
        self.reset()


def system_fields(data, status, now):
    # Reject stale snapshots and the old direction during plug transitions.
    state = {'Charging': 1, 'Discharging': 2, 'Full': 4, 'Not charging': 5}.get(status)
    updated = data.get('UpdateTime', 0)
    pct = data.get('Percentage', -1)
    if (not state or data.get('State') != state or not 0 <= pct <= 100
            or not 0 <= now - updated <= (5 if state == 2 else 35)):
        return ('',) * 4
    eta = data.get({1: 'TimeToFull', 2: 'TimeToEmpty'}.get(state), 0)
    return str(int(pct)), str(eta) if eta > 0 else '', str(data.get('WarningLevel', '')), str(updated)


class Telemetry:
    def __init__(self):
        self.bus = None
        self.gt = None

    def snapshot(self, status):
        from gi.repository import Gio, GLib
        try:
            if self.bus is None or self.bus.is_closed():
                self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM)
            reply = self.bus.call_sync(
                'org.freedesktop.UPower', '/org/freedesktop/UPower/devices/battery_BAT0',
                'org.freedesktop.DBus.Properties', 'GetAll',
                GLib.Variant('(s)', ('org.freedesktop.UPower.Device',)), None,
                Gio.DBusCallFlags.NO_AUTO_START, 120, None)
            return system_fields(reply.unpack()[0], status, int(time.time()))
        except GLib.Error:
            return ('',) * 4

    def sample(self, status):
        fields = self.snapshot(status)
        cpu = gt = ''
        if status == 'Discharging' and fields[0] and int(fields[0]) <= 26:
            cpu = read(Path('/sys/devices/system/cpu/intel_pstate/max_perf_pct'))
            if self.gt is None:
                drm = Path('/sys/bus/pci/devices/0000:00:02.0/drm')
                self.gt = next(drm.glob('card*/gt/gt0/rps_max_freq_mhz'), None)
            if self.gt:
                gt = read(self.gt)
        return (*fields, cpu, gt)


def native_critical():
    # Query only on entering the warning band, not on every sample.
    from gi.repository import Gio, GLib
    try:
        session = Gio.bus_get_sync(Gio.BusType.SESSION)
        owner = session.call_sync('org.freedesktop.DBus', '/org/freedesktop/DBus',
                                  'org.freedesktop.DBus', 'NameHasOwner',
                                  GLib.Variant('(s)', ('org.kde.Solid.PowerManagement',)),
                                  None, Gio.DBusCallFlags.NONE, 500, None)
        if not owner.unpack()[0]:
            return False
        system = Gio.bus_get_sync(Gio.BusType.SYSTEM)
        warning = system.call_sync('org.freedesktop.UPower', '/org/freedesktop/UPower/devices/DisplayDevice',
                                   'org.freedesktop.DBus.Properties', 'Get',
                                   GLib.Variant('(ss)', ('org.freedesktop.UPower.Device', 'WarningLevel')),
                                   None, Gio.DBusCallFlags.NO_AUTO_START, 500, None)
        return warning.unpack()[0] in (4, 5)
    except GLib.Error:
        return False


def countdown():
    try:
        status = json.loads(Path('/run/clevo-battery/status.json').read_text())
        left = status['remaining']
        age = time.clock_gettime(time.CLOCK_BOOTTIME) - (status['until'] - 12)
        if isinstance(left, int) and 0 <= age < 2.5:
            return max(0, left - int(age))
    except (OSError, KeyError, TypeError, ValueError):
        pass
    return None


def publish(path, result, interval):
    # User runtime directory is tmpfs. Never block critical alerts on a panel update.
    tmp = path.with_suffix('.tmp')
    try:
        result['until'] = time.clock_gettime(time.CLOCK_BOOTTIME) + interval * 2 + 3
        tmp.write_text(json.dumps(result, ensure_ascii=False))
        tmp.replace(path)
    except OSError:
        pass


def append(path, text, sync=False, limit=8 * 1024 * 1024):
    if path.exists() and path.stat().st_size >= limit:
        path.replace(path.with_suffix('.log.1'))
    with path.open('a') as out:
        if not out.tell() and path.name == 'samples.log':
            out.write(HEADER)
        out.write(text)
        if sync:
            out.flush()
            os.fdatasync(out.fileno())


class Recorder:
    def __init__(self, directory, runtime=None, telemetry=None):
        self.check_header = True
        self.telemetry = telemetry
        self.last_system = None
        self.last_guard = None
        self.fast_until = 0
        self.runtime = runtime
        self.reference = Reference()
        self.last_notice = {}
        self.directory = directory
        self.boot = read(Path('/proc/sys/kernel/random/boot_id'))[:8]
        self.pending = []
        self.previous = self.last_policy = self.last_pct = None
        self.next_policy = self.last_write = self.level = 0
        self.failed_logs = set()
        self.notices = Notifications()
        self.active = 0
        self.native_warning = False
        self.native_check = None

    def alert(self, result, now, level, left, system, warning):
        ac = result['ac'] == '1' and result['status'] != 'Discharging'
        trend = result.get('trend')
        event = result['event']
        switched = self.previous is not None and self.previous[0] != result['ac']
        if switched and event.startswith('电量跳变'):
            event = ''
        if ac and switched:
            self.notices.close()
            self.active = 0
            self.last_notice.clear()
        if left is not None:
            rank, title = 6, '即将保护关机，请立即接电'
            body = '接电可取消尚未提交的关机请求。' if left else '已请求关机，请立即接电。'
        elif level == 2:
            rank, title, body = 5, '电池电压危急', '可能突然断电，请立即接电。'
        elif level == 1:
            rank, title, body = 4, '电池电压偏低', '请保存工作并接电。'
        elif trend:
            rank = 3 if trend == 'near' else 2
            title = '电压正接近 14 V' if rank == 3 else '电池电压快速下降'
            body = event
        elif event:
            rank = 1
            title = '重载压降风险' if result.get('load_warning') else '电池读数需要核对'
            body = event
        else:
            rank = 0

        # Let PowerDevil own its critical countdown. Measured emergencies
        # and the independent shutdown guard still outrank desktop policy.
        check = (rank, warning) if 0 < rank <= 4 and not ac and (rank == 4 or warning in ('4', '5')) else None
        if self.native_check != check:
            self.native_check = check
            self.native_warning = check is not None and native_critical()
            if self.native_warning:
                self.notices.close()
        if self.active == 6 and rank != 6:
            self.last_notice.pop(6, None)
        if rank < self.active and not self.native_warning:
            self.notices.close()
        self.active = rank
        if not rank or self.native_warning or now < self.last_notice.get(rank, 0):
            return
        source = f'系统余量 {system}%' if system is not None else f"固件 {result['pct']}%"
        body += f"\n{result['volts']:.3f} V · {source}"
        ok = self.notices.send(title, body, critical=rank >= 3)
        # A weaker event must not immediately follow an escalation. Dismissal
        # silences this episode, not a later emergency or a new countdown.
        cooldown = 1800 if rank == 1 else 120 if rank <= 3 else math.inf
        self.last_notice[rank] = now + (cooldown if ok else 1 if rank == 6 else 30)
        if ok:
            for lower in range(1, min(rank, 5)):
                self.last_notice[lower] = max(now + 120, self.last_notice.get(lower, 0))

    def write(self, name, text, sync=False):
        # 磁盘写满时仍需报警；不无限积压样本或刷 journal。
        try:
            path = self.directory / name
            if name == 'samples.log' and self.check_header:
                if path.exists():
                    with path.open('rb') as stream:
                        legacy = stream.readline(256) == LEGACY_HEADER.encode()
                    if legacy:
                        rotated = self.directory / 'samples.log.1'
                        if rotated.exists():
                            rotated.rename(self.directory / f'samples.legacy-{time.time_ns()}.log')
                        path.rename(rotated)
                self.check_header = False
            append(path, text, sync)
            self.failed_logs.discard(name)
        except OSError as error:
            if name not in self.failed_logs:
                print(f'{name} 写入失败: {error}', flush=True)
            self.failed_logs.add(name)

    def flush(self, sync=False):
        if self.pending:
            self.write('samples.log', ''.join(self.pending), sync)
            self.pending.clear()

    def record(self, values, now):
        ac, status, pct, voltage, *_ = values
        uv = int(voltage) if voltage.isdigit() else 0
        interval, batch, level = schedule(ac, status, uv)
        changed = self.previous != (ac, status)
        percent = int(pct) if pct.isdigit() else None
        jump = percent is not None and self.last_pct is not None and abs(percent - self.last_pct) >= 5
        left = countdown() if self.runtime and ac == '0' and status == 'Discharging' and 0 < uv <= 14_940_000 else None
        old_pct = self.last_pct
        self.last_pct = percent
        result = self.reference.update(values, time.clock_gettime(time.CLOCK_BOOTTIME), old_pct, jump)
        # Keep the unloading transient in the log, including both 10 s
        # windows used for voltage confirmation. No extra disk sync on recovery.
        if result.get('fast'):
            self.fast_until = now + 20
            interval, batch = 1, min(batch, 5)
        elif ac == '0' and status == 'Discharging' and now < self.fast_until:
            interval = 1
        else:
            self.fast_until = 0
        if self.runtime:
            publish(self.runtime, result, interval)
        prefix = f'{datetime.now().astimezone().isoformat(timespec="seconds")},{self.boot},{int(now)},'
        if changed or jump or now >= self.next_policy:
            current = policy()
            if current != self.last_policy or 'policy.log' in self.failed_logs:
                self.write('policy.log', prefix + ','.join(map(str, current)) + '\n')
                self.last_policy = current
            self.next_policy = now + (300 if status == 'Full' else 60)

        extra = self.telemetry.sample(status) if self.telemetry else ('',) * 6
        system = int(extra[0]) if extra[0] else None
        critical = left is not None and self.last_guard is None
        if system is not None:
            if status == 'Discharging':
                if system <= 5:
                    interval, batch = 1, min(batch, 5)
                elif system <= 25:
                    batch = min(batch, 15)
                if self.last_system is not None:
                    critical |= any(system <= t < self.last_system for t in (25, 20, 5, 2))
                    critical |= self.last_system - system >= 5
            self.last_system = system
        self.last_guard = left
        if left is not None:
            interval, batch = 1, min(batch, 2)
        row = (*values, *self.last_policy[3:], *extra, '' if left is None else str(left))
        self.pending.append(prefix + ','.join(row) + '\n')
        if changed or jump or critical or level > self.level or now - self.last_write >= batch:
            # Stable high-voltage logs can use normal writeback. Keep the
            # existing evidence cadence for low voltage, load and transitions.
            self.flush(sync=changed or jump or critical or ((ac != '1' or status == 'Discharging') and batch <= 15))
            self.last_write = now
        self.alert(result, now, level, left, system, extra[2])
        self.previous = ac, status
        self.level = level
        return interval


def main():
    import gi
    gi.require_version('GUdev', '1.0')
    gi.require_version('GLibUnix', '2.0')
    from gi.repository import GLib, GLibUnix, GUdev

    STATE.mkdir(mode=0o700, parents=True, exist_ok=True)
    runtime = os.environ.get('XDG_RUNTIME_DIR')
    recorder = Recorder(STATE, Path(runtime) / 'clevoctl-battery.json' if runtime else None, Telemetry())
    loop = GLib.MainLoop()
    stopping = False

    def stop():
        nonlocal stopping
        stopping = True
        loop.quit()
        return GLib.SOURCE_REMOVE

    def wake(client, action, device):
        # 忽略 BAT0 周期性容量事件，防止高频唤醒触发重复采样。
        if device.get_name() == 'AC' and device.get_property('POWER_SUPPLY_ONLINE') != recorder.previous[0]:
            loop.quit()

    client = GUdev.Client.new(['power_supply'])
    client.connect('uevent', wake)
    for sig in (signal.SIGTERM, signal.SIGINT):
        GLibUnix.signal_add(GLib.PRIORITY_HIGH, sig, stop)
    while not stopping:
        interval = recorder.record(sample(), time.monotonic())
        timer = GLib.timeout_source_new(interval * 1000)
        timer.set_callback(loop.quit)
        timer.attach(None)
        loop.run()
        timer.destroy()
    recorder.notices.close()
    recorder.flush()


if __name__ == '__main__':
    main()
