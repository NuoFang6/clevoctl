import csv, json, os, signal, subprocess as sp, sys, time
from pathlib import Path
from statistics import mean

root = Path(__file__).resolve().parent
bins = root.parent / 'target/fan-efficiency'
out = root / sys.argv[1]
out.mkdir()
clock = time.monotonic

def cmd(*args, data=None):
    return sp.check_output(args, input=data, text=True, timeout=5).strip()

def ctl(*args):
    return json.loads(cmd('clevoctl', *args))

def state():
    s = ctl('status', '--json')
    if not (s['battery']['ac'] and s['follow'] and s['odm_readback']=='performance' and not (s['fault'] or s['hold'] or s['fan_override'])):
        raise RuntimeError('Control state changed')
    return s

def offsets():
    d = json.loads(cmd('/usr/local/libexec/clevo-offset'))
    return d['core'], d['memory']

zero = (0,0)
guard = None
oc_only = sys.argv[1].startswith('boost')
def offset(pair):
    global guard
    if oc_only:
        if guard is None:
            guard=sp.Popen(['sudo','-n','/usr/bin/python3','-I',root/'offset_guard.py'],stdin=sp.PIPE,stdout=sp.PIPE,text=True)
        print(*pair,file=guard.stdin,flush=True)
        if guard.stdout.readline().strip()!='ok' or offsets()!=pair: raise RuntimeError('offset guard failed')
        return
    cmd('clevoctl','offset', *(['off'] if pair==zero else map(str,pair)))
    for _ in range(15):
        time.sleep(.4)
        if offsets()==pair:
            return
    raise RuntimeError(ctl('status','--json')['offset_note'])

original = ctl('config','show')
(out/'before.json').write_text(json.dumps(original,ensure_ascii=False))
if state()['offset_request'] or offsets()!=zero or original['profiles'][original['ac']]['mode']!='performance':
    sys.exit('Need stock settings')
# Add test profiles once, leaving the original binding and curves untouched.
import random
validation = sys.argv[1].startswith('check')
rng = random.Random(126504060)
steps = [(100,100),(80,80),(60,60),(40,40),(60,40),(40,60),(60,100),(100,60),(25,25)]
config = json.loads(json.dumps(original))
def name(a,b): return f'Bench-{a}-{b}'
for a,b in steps:
    key = name(a,b)
    if key in config['profiles']: raise ValueError(key)
    config['profiles'][key] = dict(mode='performance',fan='independent',cpu=[a]*9,gpu=[b]*9,coupling=[65,45],delay=0)

def apply(d): cmd('clevoctl','config','apply','-',data=json.dumps(d))
def stop(*_): raise KeyboardInterrupt
signal.signal(signal.SIGTERM,stop)
workers={}
def shutdown():
    for p in workers.values(): p.terminate()
    for p in workers.values():
        try: p.wait(2)
        except sp.TimeoutExpired: p.kill(); p.wait()
    workers.clear()

def read_rate(p):
    if p.poll() is not None: raise RuntimeError('worker failed')
    data = p.stdout.read()
    if not data: return 0
    return mean(float(row.split()[1]) for row in data.splitlines())

f=(out/'raw.csv').open('x',buffering=1)
writer=None
throttle=Path('/sys/devices/system/cpu/cpu0/thermal_throttle/package_throttle_count')
def point(load,rep,pair,oc,seconds):
    global writer
    a,b=pair
    cmd('clevoctl','profile','set',name(a,b))
    if 'gpu' in workers and offsets()!=oc: offset(oc)
    start=clock(); samples=[]
    for i in range(1,seconds+1):
        time.sleep(max(0,start+i-clock()))
        s=ctl('status','--json'); ch=s['ec']['channels']
        if not s['battery']['ac'] or s['fault'] or s['fan_override'] or s['profile']!=name(a,b) or s['odm_readback']!='performance': raise RuntimeError('Control lost')
        tc=s['cpu_c']; tg=s['ec_temp_c'][1]; sm=mem=util=0
        if 'gpu' in workers:
            tg,sm,mem,util=map(float,cmd('nvidia-smi','--query-gpu=temperature.gpu,clocks.sm,clocks.mem,utilization.gpu','--format=csv,noheader,nounits').split(','))
        row=dict(time=time.time(),load=load,rep=rep,a=a,b=b,core=oc[0],vram=oc[1],sec=i,window=int(i>seconds-15),cpu_c=tc,gpu_c=tg,sm=sm,mem=mem,util=util,throttle=int(throttle.read_text()),pl1=s['pl1_w'],ec_cpu=s['ec_temp_c'][0],ec_gpu=s['ec_temp_c'][1])
        for idx,k in enumerate(('cpu','gpu')):
            row[k]=read_rate(workers[k]) if k in workers else 0
            row[k+'_rpm']=ch[idx]['rpm']; row[k+'_pct']=ch[idx]['duty_pct_estimate']
        if writer is None:
            writer=csv.DictWriter(f,fieldnames=row);writer.writeheader()
        writer.writerow(row); samples.append(row)
        if i>=5 and min(row['cpu_rpm'],row['gpu_rpm'])<1200: raise RuntimeError('fan stalled')
        mismatch = any(abs(row[k+'_pct']-v)>2 for k,v in zip(('cpu','gpu'),pair))
        if i>seconds-15 and ((mismatch and min(pair)>=40) or any(not row[k] for k in workers)): raise RuntimeError(('invalid sample',row))
    if 'gpu' in workers and offsets()!=oc: raise RuntimeError('Offset lost')
    print(time.strftime('%T'),load,rep,pair,oc,'CPU/GPU GF/s, °C:',*[round(mean(r[k] for r in samples[-15:]),1) for k in ('cpu','gpu','cpu_c','gpu_c')],flush=True)

try:
    apply(config)
    for load in sys.argv[2:] or ['cpu','gpu','both']:
        cmd('clevoctl','profile','set',name(100,100))
        time.sleep(3)
        for k in (['cpu','gpu'] if load=='both' else [load]):
            p=sp.Popen([bins/k],stdout=sp.PIPE,bufsize=0)
            workers[k]=p; os.set_blocking(p.stdout.fileno(),False)
        point(load,0,steps[0],zero,50)
        if validation:
            point(load,5,steps[3],zero,40)
            order = [1,-1]*3
            rng.shuffle(order)
            for rep,direction in enumerate(order,6):
                for pair in [steps[3],steps[0]][::direction]:
                    point(load,rep,pair,zero,35)
            for rep in (12,13):
                point(load,rep,steps[8],zero,45)
                point(load,rep,steps[2],zero,40)
            shutdown()
            continue
        seq=steps[:4]+(steps[4:8] if load=='both' else [steps[4],steps[6]] if load=='cpu' else [steps[5],steps[7]])
        if oc_only:
            for rep in (1,2):
                for pair in (steps[:4] if rep==1 else steps[3::-1]):
                    for oc in ([zero,(200,300)] if rep==1 else [(200,300),zero]):
                        point(load,rep,pair,oc,30)
        else:
            for rep in (1,2):
                for pair in (seq if rep==1 else seq[::-1]): point(load,rep,pair,zero,40)
        if 'gpu' in workers and oc_only:
            if load=='gpu':
                grid=[(0,0),(100,200),(200,0),(0,300),(100,100),(200,200),(0,100),(100,300),(200,100),(0,200),(100,0),(200,300)]
                for rep in (3,4):
                    for oc in (grid if rep==3 else grid[::-1]): point(load,rep,steps[0],oc,20)
            offset(zero)
        shutdown()
finally:
    signal.signal(signal.SIGTERM,signal.SIG_IGN)
    shutdown(); f.close()
    try:
        if guard is not None:
            guard.stdin.close()
            if guard.wait(timeout=15): raise RuntimeError('offset cleanup failed')
    finally:
        cmd('clevoctl','profile','follow')
        if ctl('config','show')==config: apply(original)
        print('restored',ctl('config','show')==original,state()['profile'],offsets(),flush=True)
