#!/usr/bin/python3 -I
"""Build only the CV15S UPower daemon. Do not install upstream libraries or units."""
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

BASE = Path(__file__).resolve().parent
SHA256 = 'dc86cc0ce71cc76f8b9bdab1dbdab4c2d3ca467444d483f4135fe4e7ee9e7dec'


def change(file, old, new):
    path = src / 'src' / file
    text = path.read_text()
    if text.count(old) != 1:
        raise ValueError(f'Unexpected UPower source: {file}: {old}')
    path.write_text(text.replace(old, new))


archive = Path(sys.argv[1]).resolve()
out = Path(sys.argv[2]).resolve()
if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
    sys.exit('Expected Debian upower_1.91.6.orig.tar.bz2')
with tempfile.TemporaryDirectory(prefix='cv15s-build-') as work:
    root = Path(work)
    source = root / 'source'
    source.mkdir()
    build = root / 'build'
    with tarfile.open(archive) as tar:
        tar.extractall(source, filter='data')
    src, = source.iterdir()
    for header in ('cv15s-gauge.h', 'cv15s-upower.h'):
        shutil.copyfile(BASE / header, src / 'src/linux' / header)
    linux = 'linux/up-device-supply-battery.c'
    change(linux, '#include "up-device-supply.h"', '#include "up-device-supply.h"\n#include "cv15s-upower.h"')
    change(linux, 'UpBatteryValues values = { 0 };', 'UpBatteryValues values = { 0 };\n\tgboolean cv = FALSE;')
    change(linux, '/* Update the battery information (will only fire events for actual changes) */', '''cv = info.units == UP_BATTERY_UNIT_CHARGE && info.voltage_design > 0 && cv_machine (native);
        if (cv)
                info.charge.full = CV_WH / info.voltage_design;
''')
    change(linux, 'up_device_battery_report (battery, &values, reason);', '''if (cv)
                cv_report (device, &values, info.voltage_design);
        up_device_battery_report (battery, &values, reason);
        if (cv)
                g_object_set (device, "poll-timeout", values.state == UP_DEVICE_STATE_DISCHARGING ? 1 : 15, NULL);''')
    change('up-device-battery.h', 'gdouble percentage;', 'gdouble percentage;\n\tgboolean cv_reserve;\n\tgint64 cv_seconds;')
    change('up-device-battery.c', '/* Set the main properties (setting "update-time" last) */', '''if (values->cv_reserve) {
                time_to_empty = values->state == UP_DEVICE_STATE_DISCHARGING ? values->cv_seconds : 0;
                time_to_full = values->state == UP_DEVICE_STATE_CHARGING ? values->cv_seconds : 0;
        }
        /* Set the main properties (setting "update-time" last) */''')
    # On this installation Auto would call Sleep (potentially just suspend).
    # Preserve explicit administrator choices and upstream action handling.
    change('linux/up-backend.c', '/* Take action */',
           '''if (g_str_equal (action, "Auto")) {
                g_autofree char *model = NULL, *vendor = NULL;
                gboolean cv = g_file_get_contents ("/sys/class/dmi/id/product_name", &model, NULL, NULL) &&
                              g_file_get_contents ("/sys/class/dmi/id/sys_vendor", &vendor, NULL, NULL) &&
                              g_str_equal (g_strstrip (model), "CV15S") &&
                              g_str_equal (g_strstrip (vendor), "HASEE Computer");
                if (cv)
                        action = "PowerOff";
        }''')
    change('up-daemon.c', 'guint num_batteries = 0;', 'guint num_batteries = 0;\n\tgboolean cv_reserve = FALSE;')
    change('up-daemon.c', 'percentage_total += percentage;', '''percentage_total += percentage;
                if (g_object_get_data (G_OBJECT (device), "cv-gauge"))
                        cv_reserve = TRUE;''')
    change('up-daemon.c', 'if (energy_rate_total > 0) {', 'if (!cv_reserve && energy_rate_total > 0) {')
    subprocess.run(['meson', 'setup', str(build), str(src), '--prefix=/usr', '--sysconfdir=/etc',
                    '--localstatedir=/var', '--libdir=lib', '--libexecdir=lib', '--buildtype=release',
                    '-Dman=false', '-Dgtk-doc=false', '-Dintrospection=disabled', '-Dinstalled_tests=false',
                    '-Dpolkit=enabled', '-Didevice=enabled'], check=True)
    subprocess.run(['ninja', '-C', str(build), '-j4', 'src/upowerd'], check=True)
    binary = build / 'src/upowerd'
    subprocess.run(['patchelf', '--remove-rpath', binary], check=True)
    shutil.copy2(binary, out)
