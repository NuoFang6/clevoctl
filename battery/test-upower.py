#!/usr/bin/python3 -I
"""Run under dbus-run-session. Overlay only a private mount namespace, never real BAT0."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import threading
import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

bus = dbus.SessionBus()
def bus_id(connection):
    return connection.call_blocking('org.freedesktop.DBus', '/org/freedesktop/DBus',
                                    'org.freedesktop.DBus', 'GetId', '', ())


if bus_id(bus) == bus_id(dbus.SystemBus()) or bus.name_has_owner('org.freedesktop.login1'):
    raise SystemExit('Need a private dbus-run-session without logind')
name = 'org.freedesktop.UPower'
iface = name + '.Device'


# Never forward requests to the host. Keep servicing the fake login manager
# while the main thread waits for UPower's synchronous D-Bus replies.
login_iface = 'org.freedesktop.login1.Manager'
shutdowns = []


class Login(dbus.service.Object):
    @dbus.service.method(login_iface, in_signature='', out_signature='s')
    def CanPowerOff(self):
        return 'yes'

    @dbus.service.method(login_iface, in_signature='t', out_signature='')
    def PowerOffWithFlags(self, flags):
        shutdowns.append(time.monotonic())

    @dbus.service.method(login_iface, in_signature='ssss', out_signature='h')
    def Inhibit(self, what, who, why, mode):
        with open(os.devnull, 'rb') as file:
            return dbus.types.UnixFd(file.fileno())


private = dbus.SessionBus(private=True, mainloop=DBusGMainLoop())
login_name = dbus.service.BusName('org.freedesktop.login1', bus=private, do_not_queue=True)
login = Login(login_name, '/org/freedesktop/login1')
loop = GLib.MainLoop()
threading.Thread(target=loop.run, daemon=True).start()


def read(dev):
    obj = bus.get_object(name, '/org/freedesktop/UPower/devices/' + dev, introspect=False)
    return dbus.Interface(obj, 'org.freedesktop.DBus.Properties').GetAll(iface, timeout=2)


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    args = ['bwrap', '--die-with-parent', '--ro-bind', '/', '/', '--dev', '/dev', '--proc', '/proc',
            '--bind', work, work, '--setenv', 'DBUS_SYSTEM_BUS_ADDRESS', os.environ['DBUS_SESSION_BUS_ADDRESS'],
            '--setenv', 'UPOWER_STATE_DIR', work, '--setenv', 'UPOWER_HISTORY_DIR', work]
    for f, value in {'online': 0, 'status': 'Discharging', 'voltage_now': 14397000,
                     'current_now': 3700000, 'capacity': 67}.items():
        file = root / f
        file.write_text(f'{value}\n')
        dev = 'AC' if f == 'online' else 'BAT0'
        args += ['--ro-bind', str(file), str((Path('/sys/class/power_supply') / dev / f).resolve())]
    args += ['--', str(Path(sys.argv[1]).resolve())]
    # Verify the real action timer across a restart at the Action level.
    phases = [
        [(16500000, 100, 1)],
        [(14220000, 20, 3), (14000000, 5, 4), (13800000, 2, 5), (15200000, 2, 5)],
        [(15200000, 2, 5), (13400000, 0, 5), (14800000, 0, 5)],
    ]
    for run, tests in enumerate(phases):
        if run == 1:
            # A separate low-pack cold start, not a fictitious 80% depletion
            # between two adjacent polls. Run 2 must retain the action latch.
            state = root / 'cv15s-reserve-v1'
            assert int(state.read_text().split()[0]) >= 990000
            state.unlink()
        (root / 'voltage_now').write_text(f'{tests[0][0]}\n')
        started = time.monotonic()
        proc = subprocess.Popen(args)
        try:
            for uv, pct, warning in tests:
                # 14 V at 4 A leaves V80 above 13.5 V: isolate the measured tier.
                (root / 'current_now').write_text('4000000\n' if uv == 14000000 else '3700000\n')
                (root / 'voltage_now').write_text(f'{uv}\n')
                for attempt in range(60):
                    time.sleep(0.1)
                    if proc.poll() is not None:
                        sys.exit('Test daemon exited')
                    if not bus.name_has_owner(name):
                        continue
                    try:
                        bat, display = read('battery_BAT0'), read('DisplayDevice')
                    except dbus.DBusException:
                        continue
                    if abs(bat['Voltage'] - uv / 1e6) < 0.0001 and display['Percentage'] == pct:
                        break
                else:
                    raise RuntimeError(f'no expected state at {uv}: {display["Percentage"]}%')
                for device in (bat, display):
                    print(run, uv, int(device['Percentage']), int(device['WarningLevel']), flush=True)
                    assert device['Percentage'] == pct and device['WarningLevel'] == warning
                    assert abs(device['Energy'] / device['EnergyFull'] * 100 - pct) < 0.001
                    assert device['TimeToEmpty'] == 0
            if not run:
                print('Checking live trend on isolated bus…', flush=True)
                for attempt in range(36):
                    time.sleep(1)
                    bat, display = read('battery_BAT0'), read('DisplayDevice')
                    if bat['TimeToEmpty'] > 0 and bat['TimeToEmpty'] == display['TimeToEmpty']:
                        break
                else:
                    raise RuntimeError('Missing or inconsistent trend time')
                assert bat['TimeToFull'] == display['TimeToFull'] == 0
                print('TimeToEmpty', int(bat['TimeToEmpty']), flush=True)
            if run == 2:
                # A latched percentage must not age out of eco.rs while
                # BAT0 is still delivering power. Age only the private file.
                stale = int(time.time()) - 301
                os.utime(state, (stale, stale))
                for attempt in range(40):
                    time.sleep(0.1)
                    if state.stat().st_mtime > stale:
                        break
                assert state.stat().st_mtime > stale and int(state.read_text().split()[0]) == 0
                print('Low-pack snapshot renewed', flush=True)
                print('Waiting for native PowerOff on private bus…', flush=True)
                while time.monotonic() - started < 25 and not shutdowns:
                    time.sleep(0.1)
                assert len(shutdowns) == 1 and 18 < shutdowns[0] - started < 25, shutdowns
                print('Native PowerOff after', round(shutdowns[0] - started, 1), 's', flush=True)
        finally:
            proc.terminate()
            proc.wait(timeout=3)

loop.quit()
