"""Compare the actual C gauges on monitor logs, learning runs and synthetic loads."""
import argparse
import csv
from datetime import datetime
from pathlib import Path
import subprocess

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import numpy as np


def replay(exe, data):
    text = ''.join(f'{t} {v} {w} {int(d)}\n' for t, v, w, d in data[:, :4])
    result = subprocess.run([exe], input=text, text=True, capture_output=True, timeout=10)
    if result.returncode:
        raise RuntimeError(result.stderr)
    return np.fromstring(result.stdout, sep=' ').reshape(len(data), 3)


def monitor(path):
    states = {'Full': 2, 'Charging': 1, 'Discharging': -1, 'Not charging': 0}
    for file in (path.with_suffix('.log.1'), path):
        if not file.exists():
            continue
        with file.open() as stream:
            for x in csv.reader(stream):
                if len(x) not in (13, 20) or x[4] not in states:
                    continue
                v = int(x[6]) / 1e6
                yield (datetime.fromisoformat(x[0]).timestamp(), v, v * abs(int(x[7])) / 1e6,
                       states[x[4]], float(x[13]) if len(x) == 20 and x[13] else np.nan, float(x[5]))


def learning(path):
    with path.open(encoding='utf-8-sig') as stream:
        return np.array([(int(x[9]), int(x[2]) / 1000, int(x[6]) / 1000, -1)
                         for x in csv.reader(stream) if len(x) == 10 and x[4] == 'True'])


def energy(data):
    power = data[:, 2]
    return np.r_[0, np.cumsum(np.diff(data[:, 0]) * (power[1:] + power[:-1]) / 7200)]


def episodes(rows):
    mask = rows[:, 3] == -1
    cuts = np.flatnonzero((np.diff(rows[:, 0]) > 125) | (mask[1:] != mask[:-1])) + 1
    return [s for s in np.split(np.arange(len(rows)), cuts) if mask[s[0]] and len(s) > 30]


def phase_test(data, exe):
    # Counterfactual resampling, never used for the displayed real trace.
    t = data[:, 0]
    grid = np.arange(t[0], t[-1] + 1)
    hold = data[np.searchsorted(t, grid, side='right') - 1].copy()
    hold[:, 0] = grid
    linear = hold.copy()
    for i in (1, 2):
        linear[:, i] = np.interp(grid, t, data[:, i])
    return [sum(bool(np.min(replay(exe, z[start:])[:, 0]) < 6) for start in range(20))
            for z in (data, hold, linear)]


def graph(args):
    plt.rcParams.update({'font.family': 'Noto Sans CJK SC', 'axes.spines.top': False,
                         'axes.spines.right': False, 'axes.unicode_minus': False, 'font.size': 10})
    rows = np.array(list(monitor(args.log)))
    full = np.flatnonzero(rows[:, 3] == 2)
    if len(full):
        rows = rows[full[-1]:]
    runs = episodes(rows)
    if not runs:
        raise ValueError('No discharge episode in monitor log')
    idx = runs[-1]
    data = rows[idx]
    new = replay(args.gauge, rows)[idx]
    t = (data[:, 0] - data[0, 0]) / 60
    old = data[:, 4]
    wh = energy(data)

    def stamp(sec):
        return datetime.fromtimestamp(sec).strftime('%H:%M:%S')
    print('Last discharge', stamp(data[0, 0]), stamp(data[-1, 0]), 'Wh', round(wh[-1], 2))
    for i in range(0, len(data), max(1, len(data) // 8)):
        print(stamp(data[i, 0]), 'observed/new', old[i], round(new[i, 0], 1))
    print('Max sample drop (pt)', -np.nanmin(np.diff(old)), round(-np.min(np.diff(new[:, 0])), 2))
    print('Minimum new', round(new[:, 0].min(), 2))
    for i in np.flatnonzero(np.diff(old) <= -5):
        for j in (i, i + 1):
            print(stamp(data[j, 0]), 'transition', old[j], round(new[j, 0], 2))
    # Compare the same logged interval for both gauges, including unknown tail seconds.
    if args.baseline:
        for exe in (args.baseline, args.gauge):
            print(exe, 'critical / 20 offsets: raw, hold, linear', phase_test(data[t >= t[-1] - 6], exe))
    fig, axes = plt.subplots(3, 1, figsize=(12, 8), layout='constrained', height_ratios=[1.4, 1, 1])
    a, b, c = axes
    fig.suptitle('最近一次离电  ·  实测与因果回放', fontsize=16, weight='bold')
    a.plot(t, data[:, 5], color='#9a7854', ls='--', label='固件实录')
    a.step(t, old, where='post', color='#b74337', label='系统实录')
    a.plot(t, new[:, 0], color='#006a80', lw=2.3, label='新模型回放')
    if args.baseline:
        baseline = replay(args.baseline, rows)[idx, 0]
        a.plot(t, baseline, color='#686091', ls=':', label='旧模型回放')
    else:
        a.plot(t, new[0, 0] - 100 * wh / 56, color='#686091', ls=':', label='仅积分参考（56 Wh）')
    a.set(ylabel='余量（%）', ylim=(0, 103))
    a.legend(ncol=4, loc='lower left', frameon=False)
    b.plot(t, data[:, 1], color='#008273', label='端电压实测')
    b.plot(t, data[:, 1] - .018 * np.maximum(0, 80 - data[:, 2]), lw=.85, alpha=.8,
           color='#655495', label='瞬时 80 W 折算（不是实测）')
    b.axhline(13.5, color='#b74337', ls='--', label='13.5 V 预测危急线')
    b.axhline(14, color='#a47528', ls=':', label='14 V 实测危急线')
    b.set(ylabel='电压（V）')
    b.legend(ncol=2, frameon=False, loc='upper right')
    c.fill_between(t, data[:, 2], color='#6484a4', alpha=.7)
    c.set(ylabel='实测功率（W）', xlabel='本地时间  ·  记录结束后没有放电真值，曲线不外推')
    ticks = np.linspace(t[0], t[-1], 7)
    for ax in axes:
        ax.set_xticks(ticks, [stamp(data[0, 0] + x * 60) for x in ticks])
        ax.set_xlim(t[0], t[-1])
        ax.grid(alpha=.18)
    fig.savefig(args.out / 'latest.png', dpi=145)
    plt.close(fig)

    fig, axes = plt.subplots(3, 2, figsize=(12, 10), layout='constrained')
    fig.suptitle('能量域验证  ·  历史与合成工况', fontsize=16, weight='bold')
    for ax, name in zip(axes[0], ('1battery_learn.csv', 'battery_learn.csv')):
        trace = learning(args.history / name)
        x = energy(trace)
        # Independent of the estimator: first 60 s trailing median below the burst line.
        burst = trace[:, 1] - .018 * np.maximum(0, 80 - trace[:, 2])
        stop = next(i for i, s in enumerate(trace[:, 0]) if s - trace[0, 0] >= 60 and
                    np.median(burst[np.searchsorted(trace[:, 0], s - 60):i + 1]) <= 13.5)
        ref = 5 + 95 * (1 - x / x[stop])
        ax.plot(x[:stop + 1], ref[:stop + 1], color='#777', ls=':', label='事后能量参考')
        for exe, label, color in [(args.baseline, '旧版', '#b74337'), (args.gauge, '新版', '#006a80')]:
            if not exe:
                continue
            p = replay(exe, trace)[:, 0]
            hit = np.flatnonzero(p < 6)[0]
            print(name, label, 'reference Wh', round(x[stop], 2), 'critical Wh', round(x[hit], 2),
                  'MAE (pt)', round(np.mean(np.abs(np.interp(np.linspace(0, x[stop], 501), x, p) - np.linspace(100, 5, 501))), 2),
                  'critical lead vs measured 13.4 V (s)', trace[np.flatnonzero(trace[:, 1] <= 13.4)[0], 0] - trace[hit, 0])
            ax.plot(x[:hit + 1], p[:hit + 1], label=label, color=color)
        ax.set(title=name + '  ·  参与标定，非盲测', xlabel='累计放出（Wh）', ylabel='余量（%）')
        ax.legend(frameon=False)
    ax, bx = axes[1]
    for watts, label, color in [(20, '恒定 20 W', '#006a80'), (60, '恒定 60 W', '#b74337'),
                                (0, '20 / 60 W 交替', '#655495')]:
        seconds = np.arange(1801.)
        w = np.full_like(seconds, watts) if watts else np.where(seconds % 120 < 60, 20., 60.)
        x = np.r_[0, np.cumsum((w[1:] + w[:-1]) / 7200)]
        # Same synthetic cell, independently specified slope and a reproducible ripple.
        v = 14.26 - .03 * x + .018 * (80 - w) + .015 * np.sin(seconds / 4)
        trace = np.column_stack((seconds, v, w, -np.ones_like(w)))
        p = replay(args.gauge, trace)[:, 0]
        ax.plot(x, p, color=color, label=label)
        print(label, 'at 10 Wh', round(np.interp(10, x, p), 2))
    ax.set(title='相同电芯模型，三种负载', xlabel='累计放出（Wh）', ylabel='余量（%）', xlim=(0, 10))
    ax.legend(frameon=False)
    for duration, color in [(150, '#006a80'), (225, '#b74337'), (300, '#655495')]:
        sec = np.arange(duration + 1.)
        trace = np.column_stack((sec, 15.38 - .9 * sec / duration, 20 + sec * 0, -np.ones_like(sec)))
        p = replay(args.gauge, trace)[:, 0]
        leads = [int(duration - np.flatnonzero(p < threshold)[0]) for threshold in (6, 3)]
        print('Ramp', duration, 'critical/action leads', leads)
        bx.plot(sec - duration, p, color=color, label=f'{duration} 秒下降')
    bx.set(title='持续恶化：保护必须越过平滑直接生效', xlabel='距模拟 80 W 下 13.4 V（秒）', ylabel='余量（%）')
    bx.legend(frameon=False)
    ax, bx = axes[2]
    # Independent synthetic curve: do not reuse the forward lookup table.
    for capacity, color in [(53, '#006a80'), (48, '#b74337'), (43, '#655495')]:
        sec = np.arange(0, capacity * 120 + 1, 2)
        fraction = sec / (capacity * 120)
        v = np.interp(fraction, [0, .3, .5, .65, .8, 1], [15.85, 14.92, 14.37, 14, 13.78, 13.5]) + .9
        trace = np.vstack(([0, 17.5, 0, 2], np.column_stack((sec + 1, v, sec * 0 + 30, -np.ones_like(sec)))))
        p = replay(args.gauge, trace)[1:, 0]
        error = p - (100 - 95 * fraction)
        print('Simulated', capacity, 'Wh: MAE, peak optimism', round(np.mean(abs(error)), 2), round(max(error), 2))
        ax.plot(100 * fraction, error, color=color, label=f'{capacity} Wh')
    ax.axhline(0, ls=':', color='#777')
    ax.set(title='容量衰减模拟  ·  正值表示高估', xlabel='到模拟危急线的放电进度（%）', ylabel='误差（百分点）')
    ax.legend(ncol=3, frameon=False)
    cut = t >= t[-1] - 6
    bx.step(t[cut], old[cut], where='post', color='#b74337', label='实录')
    bx.plot(t[cut], new[cut, 0], color='#006a80', label='新模型回放')
    bx.set(title='本轮末段放大  ·  含采样空档', xlabel='本地时间', ylabel='余量（%）')
    ticks = np.linspace(t[cut][0], t[-1], 5)
    bx.set_xticks(ticks, [stamp(data[0, 0] + x * 60) for x in ticks])
    bx.legend(frameon=False)
    for a in axes.flat:
        a.grid(alpha=.18)
    fig.savefig(args.out / 'validation.png', dpi=145)
    plt.close(fig)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('gauge', type=Path)
    parser.add_argument('history', type=Path)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--log', type=Path, default=Path.home() / '.local/state/cv15s-battery/samples.log')
    parser.add_argument('--out', type=Path, default=Path('target/battery-plots'))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    graph(args)
