#!/usr/bin/python3 -I
"""Read-only deployment checks for the installed CV15S instance."""
import json
import os
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parent
cli = Path.home() / '.local/bin/clevoctl'
errors = []


def check(condition, label):
    print('OK' if condition else 'FAIL', label)
    if not condition:
        errors.append(label)


def query(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=6).stdout.strip()


def read(*args):
    return json.loads(subprocess.check_output([cli, *args], timeout=5))


for name, state in [('clevoctl', 'enabled'), ('clevoctl-sleep', 'enabled'),
                    ('tccd', 'masked'), ('tccd-sleep', 'masked')]:
    check(query('systemctl', 'is-enabled', name) == state, f'{name}: {state}')
for name, state in [('clevoctl', 'active'), ('tccd', 'inactive'), ('plasma-powerdevil', 'active')]:
    flags = ['--user'] if name.startswith('plasma') else []
    check(query('systemctl', *flags, 'is-active', name) == state, f'{name}: {state}')
for unit in ('clevoctl.service', 'clevoctl-sleep.service'):
    check((Path('/etc/systemd/system') / unit).read_bytes() == (root / 'systemd' / unit).read_bytes(), unit)
for binary in (cli, Path('/usr/local/libexec/clevo-offset'), Path('/usr/local/libexec/clevoctl'), cli.with_name('clevo-panel')):
    check(binary.read_bytes() == (root / 'target/release' / binary.name).read_bytes(), str(binary))
check(cli.with_name('clevo-run').read_bytes() == (root / 'desktop/clevo-run').read_bytes(), 'application wrapper')
icon = Path.home()/'.local/share/icons/hicolor/scalable/apps/clevo-panel.svg'
check(icon.read_bytes() == (root/'desktop/clevo-panel.svg').read_bytes(), 'application icon')
if '--tray' in sys.argv:
    import dbus
    bus = dbus.SessionBus()
    pid_of = dbus.Interface(bus.get_object('org.freedesktop.DBus', '/org/freedesktop/DBus'), 'org.freedesktop.DBus').GetConnectionUnixProcessID
    app_pid = pid_of('clevoctl.local.clevo-panel')
    check(Path(f'/proc/{app_pid}/exe').samefile(cli.with_name('clevo-panel')), 'live panel binary')
    watcher = bus.get_object('org.kde.StatusNotifierWatcher', '/StatusNotifierWatcher')
    items = dbus.Interface(watcher, 'org.freedesktop.DBus.Properties').Get('org.kde.StatusNotifierWatcher', 'RegisteredStatusNotifierItems')
    services = [str(item).split('/')[0] for item in items]
    hosts = [svc for svc in services if pid_of(svc) == app_pid]
    check(len(hosts)==1, 'one registered tray item')
    if hosts:
        menu = dbus.Interface(bus.get_object(hosts[0], '/MenuBar'), 'com.canonical.dbusmenu')
        entries = menu.GetLayout(0, -1, ['label', 'toggle-state'])[1][2]
        labels = [str(e[1].get('label', '')) for e in entries]
        check({'恢复电源联动', '交还固件散热', '临时切换方案'}.issubset(labels), 'tray hardware controls')
        schemes = next((e[2] for e in entries if e[1].get('label')=='临时切换方案'), [])
        check(len(schemes)==len(read('config','show')['profiles']), 'tray profile count')
        check(sum(e[1].get('toggle-state',0) for e in schemes)==1, 'tray active profile checked')
    auto = Path(os.environ.get('XDG_CONFIG_HOME', Path.home()/'.config'))/'autostart/clevo-panel.desktop'
    check(auto.is_file() and f'Exec="{cli.with_name("clevo-panel")}" --tray' in auto.read_text(), 'tray login enabled')
socket = Path('/run/clevoctl/control').stat()
check(socket.st_uid == os.getuid() and socket.st_mode & 0o777 == 0o600, 'owner-only IPC')
v = read('status', '--json')
if Path('/sys/kernel/cv15s_ec/rpm').exists():
    check(all(isinstance(x.get('rpm'), int) and 0 <= x['rpm'] <= 15000 for x in v['ec']['channels'][:2]), 'EC tachometers')
    check('full' in v['ec']['capabilities']['fan'] and 'table' in v['ec']['capabilities']['fan'] and 'silent' not in v['ec']['capabilities']['fan'], 'EC native modes')
    check(v.get('ec_mode_matches') is not False, 'EC request/readback')
config = read('config', 'show')
check(not any('offsets' in p or 'watts' in p for p in config['profiles'].values()), 'profiles exclude offsets and CPU caps')
check(v['battery']['ac'] in (0, 1), 'known power source')
check(v.get('backend') == 'native' and v.get('model') == 'CV15S', 'native backend on CV15S')
check(v['fault'] is None, f"thermal fault: {v['fault']}")
if v['follow']:
    check(v['profile'] == config['ac' if v['battery']['ac'] else 'battery'], 'power binding')
check(v['odm_request'] == config['profiles'][v['profile']]['mode'], 'mode request')
if v['fan_target'] is not None:
    actual = [x['duty_pct_estimate'] for x in v['ec']['channels'][:2]]
    check(all(x is not None and abs(x-y) <= 2 for x, y in zip(actual, v['fan_target'], strict=True)),
          f"command/readback: {v['fan_target']} / {actual}")
check(v.get('offset_request') is None or (v['odm_request'] == v.get('odm_readback') == 'performance'
                                          and v['battery']['ac'] == 1), 'device offset eligibility')
print('Active:', v['profile'], v['fan'], 'AC:', v['battery']['ac'], 'RAPL:', v['pl1_w'], v['pl2_w'])
sys.exit(bool(errors))
