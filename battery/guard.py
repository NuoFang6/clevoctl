"""CV15S low-voltage guard. Only kernel power_supply readings can trigger poweroff."""
from pathlib import Path
import json
import math
import os
import socket
import subprocess
import time

POWER = Path('/sys/class/power_supply')
STATE = Path('/run/clevo-battery/status.json')
# UPower needs three confirming samples plus its 20 s action delay. Only
# measured emergency levels may preempt that window on a running system.
STAGES = ((13_600_000, 2), (13_400_000, 1))
FALLBACK = 35


def limits(reading, boot):
    if reading is None:
        return
    uv, watts = reading
    if not 9_000_000 <= uv <= 18_000_000:
        return
    for limit, delay in STAGES:
        if uv <= limit:
            yield limit, delay
    # Match the gauge's Action envelope; this timer is not a second policy
    # on the displayed percentage. At boot no desktop can handle Critical.
    burst = uv - 18_000 * (80 - watts) if 0 < watts < 80 else uv
    if boot:
        # Do not launch the desktop inside the emergency band. With no
        # current yet, require room for the full step from idle.
        if uv <= 14_000_000 or burst <= 13_600_000 or (watts == 0 and uv <= 15_040_000):
            yield 'boot', 3
    else:
        if uv <= 13_800_000 or burst <= 13_400_000:
            yield 'fallback', FALLBACK
        if uv <= 14_000_000 or burst <= 13_500_000:
            yield 'critical', 70


def clock():
    return time.clock_gettime(time.CLOCK_BOOTTIME)


def on_ac():
    try:
        return (POWER / 'AC/online').read_text().strip() == '1'
    except OSError:
        return False


def sample():
    try:
        ac = POWER / 'AC/online'
        if ac.read_text().strip() != '0':
            return None
        data = dict(line.split('=', 1) for line in (POWER / 'BAT0/uevent').read_text().splitlines())
        if (data.get('POWER_SUPPLY_PRESENT') != '1'
                or data.get('POWER_SUPPLY_STATUS') != 'Discharging'
                or ac.read_text().strip() != '0'):
            return None
        uv = int(data['POWER_SUPPLY_VOLTAGE_NOW'])
        if not 9_000_000 <= uv <= 18_000_000:
            return None
        try:
            watts = uv * abs(int(data['POWER_SUPPLY_CURRENT_NOW'])) / 1e12
        except (KeyError, ValueError, OverflowError):
            watts = 0
        return uv, watts
    except (KeyError, OSError, ValueError):
        return None


class Guard:
    def __init__(self, boot=False):
        self.boot = boot
        self.since = {}
        self.previous = None

    def update(self, reading, now):
        # A suspend, scheduling stall or invalid reading must not count as sustained low voltage.
        if self.previous is not None and not 0 < now - self.previous <= 2.5:
            self.since.clear()
        self.previous = now
        active = dict(limits(reading, self.boot))
        self.since = {key: self.since.get(key, now) for key in active}
        return min((max(0, math.ceil(self.since[key] + delay - now))
                    for key, delay in active.items()), default=None)


def publish(now, remaining):
    tmp = STATE.with_suffix('.new')
    try:
        tmp.write_text(json.dumps({'until': now + 12, 'remaining': remaining}))
        tmp.replace(STATE)
    except OSError as error:
        print(f'无法发布保护状态：{error}', flush=True)


def poweroff():
    # A normal systemd shutdown transaction, not --force: stop services and unmount disks.
    subprocess.run(['/usr/bin/systemctl', '--no-block', '--check-inhibitors=no', 'poweroff'],
                   timeout=4, check=True)


def transitioning():
    # Only consult logind at the point of intervention, never on normal polls.
    try:
        result = subprocess.run(['/usr/bin/busctl', '--timeout=500ms', 'get-property',
                                 'org.freedesktop.login1', '/org/freedesktop/login1',
                                 'org.freedesktop.login1.Manager', 'PreparingForSleep', 'PreparingForShutdown'],
                                capture_output=True, text=True, timeout=1)
        return 'b true' in result.stdout.splitlines()
    except (OSError, subprocess.SubprocessError):
        return False


def step(guard, reading, now, confirm, shutdown):
    remaining = guard.update(reading, now)
    if remaining != 0:
        return remaining
    if transitioning():
        guard.since.clear()
        return None
    # Independently re-check AC, battery presence, status and the specific elapsed tier.
    fresh = confirm()
    for key, delay in limits(fresh, guard.boot):
        if key in guard.since and now - guard.since[key] >= delay:
            reason = {'boot': '开机余量不足', 'fallback': '系统保护未完成', 'critical': '持续危急余量'}.get(key, '持续低压')
            print(f'{reason} {fresh[0] / 1e6:.3f} V，提交保护关机', flush=True)
            shutdown()
            return 0
    guard.since.clear()
    return None


def ready(reading, remaining, elapsed):
    if remaining is not None:
        return False
    # BAT0 can appear after the service starts. Do not treat missing telemetry
    # as a charged pack, or block login indefinitely on a broken sensor.
    if elapsed >= 5 or on_ac():
        return True
    return reading is not None and reading[1] > 0 and elapsed >= 1


def main():
    if (Path('/sys/class/dmi/id/product_name').read_text().strip() != 'CV15S'
            or Path('/sys/class/dmi/id/sys_vendor').read_text().strip() != 'HASEE Computer'):
        raise SystemExit('仅允许在 HASEE CV15S 上运行')
    notify = os.environ.get('NOTIFY_SOCKET')
    guard = Guard(boot=bool(notify) and Path('/run/nologin').exists())
    started = clock()
    previous = None
    while True:
        reading = sample()
        now = clock()
        try:
            remaining = step(guard, reading, now, sample, poweroff)
        except (OSError, subprocess.SubprocessError) as error:
            print(f'关机请求失败，将重新核对：{error}', flush=True)
            time.sleep(1)
            continue
        # Hold the login jobs only while a low-reserve reading needs confirmation.
        if notify and ready(reading, remaining, now - started):
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
                sock.sendto(b'READY=1', '\0' + notify[1:] if notify.startswith('@') else notify)
            notify = None
            guard.boot = False
        # Leave the normal notification and countdown to PowerDevil/UPower.
        if remaining is not None and remaining > 8:
            remaining = None
        publish(now, remaining)
        if previous is None and remaining is not None:
            print(f'进入供电保护：{reading[0] / 1e6:.3f} V', flush=True)
        elif previous is not None and remaining is None:
            print('已取消低压保护倒计时', flush=True)
        previous = remaining
        if remaining == 0:
            time.sleep(30)
        else:
            time.sleep(1 if notify or (reading and reading[0] <= 15_040_000) else 3)


if __name__ == '__main__':
    main()
