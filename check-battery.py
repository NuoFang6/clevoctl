#!/usr/bin/python3 -I
"""Read the live battery and the last batch from the Clevo recorder, without waking the GPU."""
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import time

POWER = Path('/sys/class/power_supply')
LOG = Path.home() / '.local/state/cv15s-battery/samples.log'
UNIT = 'cv15s-battery.service'


def latest(path):
    with path.open('rb') as stream:
        header = stream.readline().decode().strip().split(',')
        start = stream.tell()
        stream.seek(max(start, stream.seek(0, 2) - 4096))
        lines = stream.read().decode().splitlines()
    if not lines:
        raise ValueError('没有电池样本')
    return dict(zip(header, next(csv.reader([lines[-1]])), strict=True))


def check_sample(row, boot, now):
    if row['boot'] != boot:
        raise ValueError('最近样本不属于本次启动')
    age = int(now) - int(row['uptime_s'])
    # Allow one extra sampling interval beyond the normal batch write.
    if row['AC'] == '0' or row['status'] == 'Discharging':
        limit = 75 if int(row['uV']) > 15_000_000 else 25
    elif row['AC'] == '1' and row['status'] == 'Full':
        limit = 370
    else:
        limit = 150
    if not 0 <= age <= limit:
        raise ValueError(f'最近样本距今 {age} 秒，预期 0–{limit} 秒')
    if (row['AC'] not in ('0', '1') or not 0 <= int(row['percent']) <= 100
            or int(row['uV']) <= 0 or int(row['full_uAh']) <= 0):
        raise ValueError('记录器供电、电量、电压或满充容量无效')
    return age


def main():
    bat = POWER / 'BAT0'
    data = dict(line.split('=', 1) for line in (bat / 'uevent').read_text().splitlines())
    ac = (POWER / 'AC/online').read_text().strip()
    mode = (bat / 'charge_type').read_text().strip()
    start, end = [(bat / f'charge_control_{key}_threshold').read_text().strip()
                  for key in ('start', 'end')]
    print(f"AC={ac}  {data['POWER_SUPPLY_STATUS']} 固件 {data['POWER_SUPPLY_CAPACITY']}%  "
          f"{int(data['POWER_SUPPLY_VOLTAGE_NOW']) / 1e6:.3f} V  "
          f"{int(data['POWER_SUPPLY_CURRENT_NOW']) / 1000:g} mA")
    print(f"当前 / 满充 / 设计：{int(data['POWER_SUPPLY_CHARGE_NOW']) / 1000:g} / "
          f"{int(data['POWER_SUPPLY_CHARGE_FULL']) / 1000:g} / "
          f"{int(data['POWER_SUPPLY_CHARGE_FULL_DESIGN']) / 1000:g} mAh")
    print(f'{mode}  已存阈值 {start}–{end}%', '（未启用）' if mode == 'Standard' else '')
    if (ac == '0' or data['POWER_SUPPLY_STATUS'] == 'Discharging') and 0 < int(data['POWER_SUPPLY_VOLTAGE_NOW']) <= 14_000_000:
        print('低压警告：立即保存并接电，不要等待电量归零。')
    try:
        value = subprocess.check_output(['busctl', '--system', 'get-property', 'org.freedesktop.UPower',
            '/org/freedesktop/UPower/devices/battery_BAT0', 'org.freedesktop.UPower.Device',
            'Percentage', 'TimeToEmpty', 'TimeToFull'], timeout=2, text=True)
        pct, empty, full = (float(line.split()[1]) for line in value.splitlines())
        print(f'系统电量（UPower）：{pct:g}%')
        for label, seconds in [('剩余', empty), ('充满', full)]:
            if seconds > 0:
                duration = '不足 1' if seconds < 60 else f'约 {int(seconds // 60)}'
                print(f'近期趋势：{label}{duration} 分钟（非保护倒计时）')
    except (OSError, subprocess.SubprocessError, ValueError, IndexError):
        print('系统电量不可用，以上为固件原始读数')
    for cmd in ('is-enabled', 'is-active'):
        subprocess.run(['systemctl', '--user', cmd, '--quiet', UNIT], check=True, timeout=5)
    guard = Path('/run/clevo-battery/status.json')
    if guard.is_file():
        state = json.loads(guard.read_text())
        if state['until'] <= time.clock_gettime(time.CLOCK_BOOTTIME):
            print('注意：低压关机保护心跳已过期')
        elif state['remaining'] is None:
            print('低压关机保护：运行中，未倒计时')
        else:
            print(f"持续低压：关机倒计时约 {state['remaining']} 秒，立即接电！")
    else:
        print('注意：未检测到系统级低压关机保护')
    runtime = os.environ.get('XDG_RUNTIME_DIR')
    if runtime:
        snapshot = Path(runtime) / 'clevoctl-battery.json'
        if snapshot.is_file():
            info = json.loads(snapshot.read_text())
            if (info['ac'] == ac and info['status'] == data['POWER_SUPPLY_STATUS']
                    and info['until'] > time.clock_gettime(time.CLOCK_BOOTTIME)):
                if 'v60' in info and 'v90' in info:
                    source = f"近期等效内阻约 {info['r_mohm']} mΩ" if 'r_mohm' in info else '历史系数'
                    print(f"重载电压估算：60 W {info['v60']:.2f} V / 90 W {info['v90']:.2f} V（{source}）")
                if info['event']:
                    print('注意：', info['event'])
    row = latest(LOG)
    boot = Path('/proc/sys/kernel/random/boot_id').read_text()[:8]
    age = check_sample(row, boot, time.monotonic())
    print(f"OK {UNIT} 已启用并运行，最近落盘样本 {age} 秒前："
          f"{row['status']} 固件 {row['percent']}%  {int(row['uV']) / 1e6:.3f} V")
    if row.get('system_pct'):
        print(f"落盘系统余量 {row['system_pct']}%  WarningLevel={row['warning']}")


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, csv.Error, subprocess.SubprocessError) as error:
        sys.exit(f'FAIL 电池检查：{error}')
