"""Replay monitor logs and the original learning CSVs through the actual C gauge."""
import csv
import runpy
from datetime import datetime
from pathlib import Path
from statistics import median
import subprocess
import sys


def samples(path):
    with path.open(encoding='utf-8-sig') as stream:
        for x in csv.reader(stream):
            if len(x) == 10 and x[4] == 'True':
                yield x[0], int(x[9]), int(x[2]) / 1000, int(x[6]) / 1000, -1, x[1]
            if len(x) in (13, 20) and x[4] in ('Full', 'Charging', 'Discharging', 'Not charging'):
                v = int(x[6]) / 1e6
                state = {'Full': 2, 'Discharging': -1, 'Charging': 1, 'Not charging': 0}[x[4]]
                if x[3] != ('0' if state == -1 else '1'):
                    state = 0
                yield x[0], datetime.fromisoformat(x[0]).timestamp(), v, v * abs(int(x[7])) / 1e6, state, x[5]


def replay(rows, seed=False, details=False):
    text = ''.join(f'{t} {v} {w} {d}\n' for _, t, v, w, d, _ in rows)
    out = subprocess.run([sys.argv[1]], input=text, capture_output=True, check=True, text=True, timeout=5)
    levels = [tuple(map(float, line.split())) for line in out.stdout.splitlines()]
    if seed:
        if rows[-1][4] not in (1, 2) or not any(x[4] == 2 for x in rows):
            sys.exit('Seed only from a full cycle while on AC')
        pct, energy, _ = levels[-1]
        print(round(pct * 10000), round(energy * 10000))
        sys.exit(0)
    return levels if details else [row[0] for row in levels]


def guard_trigger(rows):
    # Original captures are 5–8 s apart. Interpolate for simulation only;
    # the production guard must never bridge a missing or suspended interval.
    guard = runpy.run_path(str(Path(__file__).with_name('guard.py')))['Guard']()
    for a, b in zip(rows, rows[1:]):
        dt = int(b[1] - a[1])
        if a[4] != -1 or b[4] != -1 or not 1 <= dt <= 10:
            guard.update(None, b[1])
            continue
        for i in range(dt):
            v = a[2] + (b[2] - a[2]) * i / dt
            w = a[3] + (b[3] - a[3]) * i / dt
            if guard.update((round(v * 1e6), w), a[1] + i) == 0:
                print('guard (interpolated)', a[0], '+', i, 's', round(v, 3), 'V', round(w, 1), 'W')
                return a[1] + i
    return None


def test():
    rows = [(None, t, v, w, d, None) for t, (v, w, d) in enumerate(
        [(17.37, 0, 2), (15.1, 17, -1), (14.206, 52, -1), (14.89, 15, -1),
         (14.89, 15, -1), (14.2, 52, -1), (14, 52, -1), (14, 52, -1), (14, 52, -1), (15, 0, 0), (16, 40, 1), (16, 40, 1)])]
    p = replay(rows)
    assert p[0] == 100 and p[4] <= p[3] <= p[2] and p[7] > 5 and 2 < p[8] <= 5
    assert p[8] == p[9] == p[10] < p[11]

    def run(trace):
        return replay([(None, *sample, None) for sample in trace], details=True)

    steady = [(i, 16.3, 18, -1) for i in range(65)]
    # A short 73 W dip must not latch Critical. Sustained loss of burst
    # margin must trigger even when the live voltage appears comfortable.
    burst = run(steady + [(65, 14.16, 73, -1), (66, 16.3, 18, -1)])
    assert 20 < burst[-1][0] <= burst[-2][0]
    # 12/20 second game: the pack held 13.936 V while 77 W became 41 W.
    game = [(i, 14.157, 60, -1) for i in range(65)]
    dip = run(game + [(65, 13.936, 77.1, -1), (66, 13.936, 41.4, -1),
                      (67, 14.17, 74.5, -1), (68, 14.142, 65.9, -1)])
    assert dip[-1][0] > 15
    assert run(game + [(65, 13.8, 77, -1)])[-1][0] == 2
    for v, ceiling in [(14.58, 5), (14.48, 2)]:
        low = run(steady + [(i, v, 20, -1) for i in range(65, 68)])
        assert low[-2][0] > 5 and 2 <= low[-1][0] <= ceiling + 1e-6
        assert low[-1][2] == 0
    assert run([(i, 14.45, 20, -1) for i in range(3)])[-1][0] == 2
    plateau = steady + [(i, 14.75, 20, -1) for i in range(65, 150)]
    assert run(plateau)[-1][0] >= 6
    assert run([(i, 14.60, 20, -1) for i in range(120)])[-1][0] >= 6
    for duration in (150, 225, 300):
        ramp = run([(i, 15.38 - 0.90 * i / duration, 20, -1) for i in range(duration)])
        critical = next(i for i, row in enumerate(ramp) if row[0] < 6)
        action = next(i for i, row in enumerate(ramp) if row[0] < 3)
        assert critical < action and critical + 60 < duration and action + 20 < duration
    load = [(i, 16.0, 48, -1) for i in range(65, 90)]
    trend = run(steady + load + [(150, 16, 48, -1), (151, 16, 0, -1)])
    assert trend[29][2] == 0 < trend[89][2] < trend[64][2]
    assert trend[-2][2] == trend[-1][2] == 0
    assert trend[-2][1] == trend[89][1]
    # An invalid current must not hide an actual low-voltage sample.
    dips = run(steady + [(65, 13.41, 10, -1), (66, 13.4, float('nan'), -1), (67, 15, 20, -1)])
    assert dips[-3][0] == 1 and dips[-2][0] == dips[-1][0] == 0
    assert run([(0, 17.5, 20, 1), (15, 17.5, float('nan'), 2)])[-1][0] < 100
    charge = run([(0, 17.4, 0, 2), (1, 13.8, 40, -1)] +
                 [(i, 16.8, 45, 1) for i in range(2, 603, 15)])
    assert charge[2][0] == 2 and charge[2][2] == 0
    assert 2 < charge[3][0] < charge[-1][0] <= 99 and charge[-1][2] > 0
    assert all(a[0] <= b[0] for a, b in zip(charge[2:], charge[3:]))
    taper = run([(i * 15, 17.56, 20 - i / 4, 1) for i in range(55)])
    assert 0 < taper[-1][2] < taper[5][2] and 90 < taper[-1][0] <= 99
    # The charge anchor describes physical inventory, not usable desktop %.
    initial, physical, _ = run([(0, 16.225, 47, 1)])[0]
    assert physical == 18 and 0 < initial < physical
    # Identical V80 and Wh consumed: only the heavier load nears 14 V.
    heavy = run([(i, 14.08, 65, -1) for i in range(121)])
    light = run([(i, 14.89, 20, -1) for i in range(391)])
    assert abs(heavy[-1][1] - light[-1][1]) < 0.01
    assert 6 <= heavy[-1][0] < light[-1][0] - 3
    assert heavy[-1][2] < light[-1][2]
    # After hibernation the charge curve may start below its calibrated
    # range. A 46 W input must not lose Wh or increase constant-power ETA.
    resumed = run([(0, 14.0, 65, -1)] +
                  [(i, 15.78 + i * .0005, 46, 1) for i in range(15, 916, 15)])
    assert all(a[1] < b[1] and a[2] >= b[2] for a, b in zip(resumed[3:], resumed[4:]))
    assert resumed[-1][0] > resumed[1][0] + 8
    # Partial charging and unplugging use the same Wh window.
    partial = run([(i, 17.54, 24, 1) for i in range(0, 301, 15)] + [(301, 16.8, 20, -1)])
    assert partial[-1][0] == partial[-2][0]
    # Holding the voltage flat cannot hide the energy used on a plateau.
    flat = run([(i, 15.1, 20, -1) for i in range(0, 601, 5)])
    assert 5 < flat[0][0] - flat[-1][0] < 7
    assert max(a[0] - b[0] for a, b in zip(flat, flat[1:])) < 0.1
    assert run([(0, 17.6, 0, 2), (1, 17, 0, 0)])[-1][0] == 100


test()
for arg in sys.argv[2:]:
    if arg == '--seed':
        continue
    path = Path(arg)
    rows = list(samples(path))
    # A format upgrade can split the current full cycle across two files.
    if rows and path.name == 'samples.log' and not any(row[4] == 2 for row in rows):
        previous = path.with_name(path.name + '.1')
        if previous.is_file():
            prior = list(samples(previous))
            last_full = next((i for i in reversed(range(len(prior))) if prior[i][4] == 2), None)
            if last_full is not None:
                rows = prior[last_full:] + rows
    results = replay(rows, '--seed' in sys.argv, details=True)
    levels = [row[0] for row in results]
    print(Path(arg).name, len(rows))
    seen = set()
    for (time, t, v, w, state, pct), level in zip(rows, levels, strict=True):
        if state != -1:
            seen.clear()
            continue
        for key, hit in [('25%', level < 26), ('20%', level < 21), ('5%', level < 6),
                         ('2%', level < 3), ('0%', level < 1), ('14 V', v <= 14), ('13.4 V', v <= 13.4)]:
            if hit and key not in seen:
                seen.add(key)
                print(key, time, v, round(w, 1), 'raw', pct, 'model', level)
    trigger = guard_trigger(rows)
    # Only compare a continuous discharge with a known endpoint. Exclude
    # estimates after KDE would already have started critical handling.
    if rows and all(row[4] == -1 for row in rows) and all(
            0 < b[1] - a[1] <= 35 for a, b in zip(rows, rows[1:])):
        stop = next((row[1] for row in rows if row[2] <= 13.4), None)
        if stop is not None and trigger is not None:
            print('guard lead vs 13.4 V (s)', stop - trigger)
        # Counterfactual deadlines, not three successive actions. PowerDevil
        # can be cancelled or absent; UPower may then handle the same run.
        deadlines = []
        for name, threshold, delay in [('KDE', 5, 60), ('UPower', 2, 20)]:
            hit = next((row for row, pct in zip(rows, levels) if pct < threshold + 1), None)
            if hit:
                deadline = hit[1] + delay
                deadlines.append(deadline)
                print(name, 'request', hit[0], '+', delay, 's',
                      'lead vs fallback (s)', trigger - deadline if trigger else 'n/a')
        if trigger is not None:
            deadlines.append(trigger)
        if deadlines:
            first = min(deadlines)
            errors = [(row[1] + eta - first) / 60 for row, (pct, _, eta) in zip(rows, results)
                      if pct >= 6 and eta > 0 and row[1] < first]
            if errors:
                print('ETA vs first request (min): median', round(median(errors), 1),
                      'median absolute', round(median(map(abs, errors)), 1))
    if rows:
        print('last', rows[-1][0], levels[-1])
