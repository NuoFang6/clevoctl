import csv, json, subprocess as sp, sys, time
from pathlib import Path
from statistics import mean

fields='temperature.gpu,clocks.sm,utilization.gpu,clocks_event_reasons.sw_thermal_slowdown,clocks_event_reasons.hw_thermal_slowdown,clocks_event_reasons.sw_power_cap,clocks_event_reasons.hw_power_brake_slowdown'
file=Path(__file__).parent/'events.csv'
with file.open('a',buffering=1) as f:
    w=csv.writer(f)
    if not f.tell(): w.writerow(['time','profile','core','temp','sm','util','thermal','hwthermal','cap','brake'])
    for j in range(int(sys.argv[1])):
        samples=[]
        for i in range(10):
            s=json.loads(sp.check_output(['clevoctl','status','--json'],timeout=4))
            if not s['profile'].startswith('Bench-') or s['gpu_runtime']!='active': sys.exit()
            vals=sp.check_output(['nvidia-smi','--query-gpu='+fields,'--format=csv,noheader,nounits'],timeout=4,text=True).strip().split(', ')
            row=list(map(float,vals[:3]))+[int(x=='Active') for x in vals[3:]]
            w.writerow([time.time(),s['profile'],(s['offset_request'] or {}).get('core',0),*row]); samples.append(row)
            time.sleep(4)
        print(time.strftime('%T'),s['profile'],'°C/MHz/util/thermal/hwthermal/cap/brake',*[round(mean(col),2) for col in zip(*samples)],flush=True)
