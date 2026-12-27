"""Run via dbus-run-session; the copied panel can only find the fake CLI."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

ROOT = Path(__file__).resolve().parents[1]
WATCH = 'org.kde.StatusNotifierWatcher'
ITEM = 'org.kde.StatusNotifierItem'


class PlasmaOsd(dbus.service.Object):
    text = ''

    @dbus.service.method('org.kde.osdService', in_signature='ss', out_signature='')
    def showText(self, icon, text):
        self.text = str(text)


class Host(dbus.service.Object):
    sender = None

    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
    def Get(self, interface, key):
        return {'ProtocolVersion': dbus.Int32(0), 'IsStatusNotifierHostRegistered': dbus.Boolean(True)}[key]

    @dbus.service.method(WATCH, in_signature='s', out_signature='', sender_keyword='source')
    def RegisterStatusNotifierItem(self, service, source=None):
        self.sender = source if service.startswith('/') else str(service)


def until(predicate):
    context = GLib.MainContext.default()
    deadline = time.monotonic() + 4
    while time.monotonic() < deadline:
        while context.pending():
            context.iteration(False)
        if predicate():
            return
        time.sleep(.025)
    raise TimeoutError(f'not ready: {predicate}')


FAKE = '''#!/usr/bin/python3 -I
import json,sys
from pathlib import Path
base = Path(__file__).parent
args = sys.argv[1:]
with (base/'calls').open('a') as log:
    print(' '.join(args),file=log)
if args == ['config','show']:
    print((base/'config').read_text())
    sys.exit()
if args == ['profile','set','quiet']:
    sys.exit('test: unavailable')
profile = base/'selected'
if args[:2]==['profile','set']:
    profile.write_text(args[2])
if args==['profile','follow']:
    profile.write_text('performance')
print(json.dumps(dict(backend='native',model='CV15S',profile=profile.read_text(),odm_request=profile.read_text(),fan='auto',ec_temp_c=[60,48],battery={'ac':1,'start':'70','end':'80'})))
'''


def test(directory):
    DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    assert not bus.name_has_owner(WATCH), 'use dbus-run-session, not a desktop session'
    name = dbus.service.BusName(WATCH, bus, do_not_queue=True)
    host = Host(name, '/StatusNotifierWatcher')
    plasma = dbus.service.BusName('org.kde.plasmashell', bus, do_not_queue=True)
    osd = PlasmaOsd(plasma, '/org/kde/osdService')
    panel = directory / 'clevo-panel'
    shutil.copy2(ROOT / 'target/release/clevo-panel', panel)
    (directory / 'clevoctl').write_text(FAKE)
    (directory / 'clevoctl').chmod(0o755)
    (directory / 'config').write_text((ROOT / 'profiles/cv15s.json').read_text())
    (directory / 'selected').write_text('performance')
    env = dict(os.environ, HOME=str(directory), XDG_CONFIG_HOME=str(directory),
               QT_QPA_PLATFORM='offscreen', QT_QPA_PLATFORMTHEME='')
    cmd = [panel, '--tray']
    subprocess.run([panel, '--enable-login'], check=True, env=env, timeout=4)
    assert '--tray' in (directory / 'autostart/clevo-panel.desktop').read_text()
    app = subprocess.Popen(cmd, env=env)
    try:
        until(lambda: host.sender)
        menu = dbus.Interface(bus.get_object(host.sender, '/MenuBar'), 'com.canonical.dbusmenu')
        props = dbus.Interface(bus.get_object(host.sender, '/StatusNotifierItem'), 'org.freedesktop.DBus.Properties')

        def actions():
            result = {}
            def collect(node):
                ident, attrs, children = node
                if 'label' in attrs:
                    result[str(attrs['label'])] = (ident, attrs)
                for child in children:
                    collect(child)
            collect(menu.GetLayout(0, -1, ['label', 'toggle-state', 'enabled'])[1])
            return result

        def click(label):
            until(lambda: label in actions() and actions()[label][1].get('enabled', True))
            menu.Event(actions()[label][0], 'clicked', dbus.Int32(0, variant_level=1), dbus.UInt32(0))

        def checked(label):
            return actions().get(label, (None, {}))[1].get('toggle-state') == 1

        until(lambda: checked('性能'))
        subprocess.run(cmd, env=env, timeout=3, check=True)
        assert app.poll() is None
        click('娱乐')
        until(lambda: checked('娱乐'))
        until(lambda: '娱乐档' in osd.text)
        click('恢复电源联动')
        until(lambda: checked('性能'))
        click('交还固件散热')
        until(lambda: 'fan auto' in (directory / 'calls').read_text())
        click('安静')
        until(lambda: props.Get(ITEM, 'Status') == 'NeedsAttention')
        click('退出面板（后台继续运行）')
        assert app.wait(timeout=4) == 0
        print('Tray: registration, login, single instance, profile, Plasma OSD, follow, auto, failure, exit OK')
    finally:
        if app.poll() is None:
            app.terminate()
            app.wait(timeout=3)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        test(Path(tmp))
