import csv, json, math, statistics as st
from collections import defaultdict
from pathlib import Path
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parent
plt.rcParams['font.sans-serif'] = ['Noto Sans CJK SC', 'DejaVu Sans']
plt.rcParams['axes.unicode_minus'] = False
SETS = {'CPU单载':'cv15s', 'GPU单载':'graphics', 'CPU+GPU同时':'combined'}


def rows(path):
    with path.open(newline='') as f:
        return list(csv.DictReader(f))


def runs():
    result = {}
    for label, name in SETS.items():
        data = rows(ROOT/name/'raw.csv')
        groups = defaultdict(list)
        for r in data:
            if r['window'] == '1' and int(r['rep']) > 0:
                groups[(int(r['rep']), int(r['a']), int(r['b']))].append(r)
        result[label] = []
        for (rep, a, b), block in groups.items():
            if not block: continue
            row = {'rep':rep, 'a':a, 'b':b, 'duty':st.mean(float(x['cpu_pct'])+float(x['gpu_pct']) for x in block)}
            for key in ('cpu','gpu','cpu_c','gpu_c','sm','util'):
                row[key] = st.mean(float(x[key]) for x in block)
            row['throttle_delta'] = max(0, int(block[-1]['throttle'])-int(block[0]['throttle']))
            result[label].append(row)
    return result


def aggregate(data, label, key):
    out=defaultdict(list)
    for r in data[label]: out[(r['a'],r['b'])].append(r[key])
    return {k:{'mean':st.mean(v),'sd':st.stdev(v) if len(v)>1 else 0,'n':len(v),'runs':v} for k,v in out.items()}


def pearson(x,y):
    if len(x)<2: return None
    mx,my=st.mean(x),st.mean(y)
    den=math.sqrt(sum((a-mx)**2 for a in x)*sum((b-my)**2 for b in y))
    return sum((a-mx)*(b-my) for a,b in zip(x,y))/den if den else None

D=runs()
summary={}
for label in SETS:
    summary[label]={}
    for metric in ('cpu','gpu','cpu_c','gpu_c','sm','util','throttle_delta'):
        summary[label][metric]={f'{a}/{b}':v for (a,b),v in aggregate(D,label,metric).items()}
    focus='cpu' if label=='CPU单载' else 'gpu'
    x=[r['duty'] for r in D[label]]; y=[r[focus] for r in D[label]]
    summary[label]['pearson_duty_score']={'r':pearson(x,y),'settings':len(D[label])}

# True paired fan interventions: hold one fan duty fixed and increase only the other.
def paired(label, low, high, metric):
    by={(r['rep'],r['a'],r['b']):r[metric] for r in D[label]}
    vals=[]
    for rep in sorted({r['rep'] for r in D[label]}):
        l=by.get((rep,*low)); h=by.get((rep,*high))
        if l is not None and h is not None: vals.append((h/l-1)*100)
    return {'n_pairs':len(vals),'run_pct':vals,'mean_pct':st.mean(vals) if vals else None,'sd_pct':st.stdev(vals) if len(vals)>1 else None}
summary['paired_interventions']={
 'CPU_only_GPUfan_40_to_100_at_CPU60':paired('CPU单载',(60,40),(60,100),'cpu'),
 'GPU_only_CPUfan_40_to_100_at_GPU60':paired('GPU单载',(40,60),(100,60),'gpu'),
 'mixed_GPUfan_40_to_60_at_CPU40_CPU':paired('CPU+GPU同时',(40,40),(40,60),'cpu'),
 'mixed_GPUfan_40_to_60_at_CPU40_GPU':paired('CPU+GPU同时',(40,40),(40,60),'gpu'),
 'mixed_CPUfan_40_to_60_at_GPU40_CPU':paired('CPU+GPU同时',(40,40),(60,40),'cpu'),
 'mixed_CPUfan_40_to_60_at_GPU40_GPU':paired('CPU+GPU同时',(40,40),(60,40),'gpu'),
}

# Read the driver event samples collected during the GPU+CPU sweep.
event_path=ROOT/'events.csv'
events=rows(event_path) if event_path.exists() else []
event_summary={}
for profile in sorted({r['profile'] for r in events}):
    block=[r for r in events if r['profile']==profile]
    event_summary[profile]={'n':len(block),'gpu_temp_c':st.mean(float(r['temp']) for r in block),
        'gpu_sm_mhz':st.mean(float(r['sm']) for r in block),
        'gpu_util_pct':st.mean(float(r['util']) for r in block),
        'sw_thermal_fraction':st.mean(int(r['thermal']) for r in block),
        'hw_thermal_fraction':st.mean(int(r['hwthermal']) for r in block),
        'sw_power_cap_fraction':st.mean(int(r['cap']) for r in block),
        'hw_power_brake_fraction':st.mean(int(r['brake']) for r in block)}
summary['nvidia_driver_events_by_fan_profile']=event_summary
(ROOT/'summary.json').write_text(json.dumps(summary,indent=2,ensure_ascii=False))

# Performance response: every point is the mean of two independent 40 s runs;
# only the final 15 s of each run contributes to the score.
fig,axes=plt.subplots(1,3,figsize=(16,5.4),constrained_layout=True)
for ax,label,metric,title in zip(axes,SETS,('cpu','gpu','gpu'),SETS):
    agg=aggregate(D,label,metric)
    if label!='CPU+GPU同时':
        pts=sorted((a+b,v['mean'],v['sd'],a,b) for (a,b),v in agg.items())
        x=[p[0] for p in pts];y=[p[1] for p in pts];err=[p[2] for p in pts]
        ax.errorbar(x,y,yerr=err,marker='o',capsize=3,linewidth=1.7,label='主负载吞吐量')
        for xx,yy,_,a,b in pts:
            dy=8 if (a,b)==(80,80) else -10 if (a,b)==(100,60) else 4
            ax.annotate(f'{a}/{b}',(xx,yy),xytext=(4,dy),textcoords='offset points',fontsize=8)
        ax.set_ylabel(('CPU' if metric=='cpu' else 'GPU')+' FP32 GFLOP/s')
    else:
        for metric2,lab in [('cpu','CPU'),('gpu','GPU')]:
            ag=aggregate(D,label,metric2)
            base=ag[(40,40)]['mean']
            pts=sorted((a+b,v['mean']/base*100,v['sd']/base*100,a,b) for (a,b),v in ag.items())
            ax.errorbar([p[0] for p in pts],[p[1] for p in pts],yerr=[p[2] for p in pts],marker='o',capsize=3,label=f'{lab} · 相对40/40')
        ax.set_ylabel('持续吞吐指数（40%/40% = 100）')
    ax.set_title(title)
    ax.set_xlabel('两路实际目标占空比之和（百分点）')
    ax.grid(alpha=.25);ax.legend()
fig.suptitle('CV15S · 连续负载末15秒均值；误差线为两次运行的SD')
fig.savefig(ROOT/'performance.png',dpi=180)

# Performance per summed duty is the requested fan-duty “bang for buck”; it is
# not watts, acoustics, or airflow efficiency.
fig,axes=plt.subplots(1,3,figsize=(16,5.4),constrained_layout=True)
for ax,label,metric,title in zip(axes,SETS,('cpu','gpu','gpu'),SETS):
    ag=aggregate(D,label,metric)
    if label!='CPU+GPU同时':
        pts=sorted((a+b,v['mean']/(a+b),v['sd']/(a+b),a,b) for (a,b),v in ag.items())
        ax.errorbar([p[0] for p in pts],[p[1] for p in pts],yerr=[p[2] for p in pts],marker='o',capsize=3)
        for x,y,_,a,b in pts:
            dy=8 if (a,b)==(80,80) else -10 if (a,b)==(100,60) else 4
            ax.annotate(f'{a}/{b}',(x,y),xytext=(4,dy),textcoords='offset points',fontsize=8)
        ax.set_ylabel(('CPU' if metric=='cpu' else 'GPU')+' GFLOP/s per summed fan-duty point')
    else:
        for metric2,lab in [('cpu','CPU'),('gpu','GPU')]:
            pts=[]
            for (a,b),v in aggregate(D,label,metric2).items(): pts.append((a+b,v['mean']/(a+b),v['sd']/(a+b)))
            pts.sort();ax.errorbar([p[0] for p in pts],[p[1] for p in pts],yerr=[p[2] for p in pts],marker='o',capsize=3,label=lab)
        ax.set_ylabel('GFLOP/s per summed fan-duty point')
    ax.set_title(title+'：性能 / 两扇占空比总和');ax.set_xlabel('两路实际目标占空比之和（百分点）');ax.grid(alpha=.25)
    if label=='CPU+GPU同时':ax.legend()
fig.suptitle('风扇占空比性价比（非功耗、非噪声效率）')
fig.savefig(ROOT/'duty-value.png',dpi=180)

# Isolate assistance by holding one fan fixed and changing only the other.
keys=list(summary['paired_interventions']);vals=[summary['paired_interventions'][k]['mean_pct'] for k in keys]
labels=['CPU单载：固定CPU60，GPU40→100','GPU单载：固定GPU60，CPU40→100',
        '双载：固定CPU40，GPU40→60（CPU）','双载：固定CPU40，GPU40→60（GPU）',
        '双载：固定GPU40，CPU40→60（CPU）','双载：固定GPU40，CPU40→60（GPU）']
fig,ax=plt.subplots(figsize=(10,5.5),constrained_layout=True)
ax.barh(range(len(keys)),vals,color=['#4c78a8','#f58518','#54a24b','#54a24b','#e45756','#e45756'])
ax.axvline(0,color='black',lw=.8);ax.set_yticks(range(len(keys)),labels,fontsize=9)
for y,v in enumerate(vals): ax.text(v+.06,y,f'{v:+.1f}%',va='center',fontsize=9)
ax.set_xlabel('只增加另一只风扇目标后的吞吐变化（%，每档两次）');ax.set_title('双风扇非对称配对干预（Independent 模式；正反扫描）');ax.grid(axis='x',alpha=.25)
fig.savefig(ROOT/'paired-assistance.png',dpi=180)

# Driver evidence: thermal slowdown and power-cap reasons are independent flags.
if event_summary:
    profiles=sorted(event_summary)
    fig,ax=plt.subplots(figsize=(10,5),constrained_layout=True)
    xx=range(len(profiles));ax.bar([i-.18 for i in xx],[event_summary[p]['gpu_sm_mhz'] for p in profiles],.36,label='GPU core MHz')
    ax2=ax.twinx();ax2.bar([i+.18 for i in xx],[100*event_summary[p]['sw_thermal_fraction'] for p in profiles],.36,color='#e45756',label='软件热降频样本%')
    ax.set_xticks(list(xx),profiles,rotation=25,ha='right');ax.set_ylabel('GPU SM 时钟 MHz');ax2.set_ylabel('热降频标志（%采样）');ax.set_title('NVIDIA 驱动限制原因：温度限制与功耗限制分开核对');ax.grid(axis='y',alpha=.2)
    fig.savefig(ROOT/'thermal-evidence.png',dpi=180)

print(json.dumps(summary['paired_interventions'],ensure_ascii=False,indent=2))
print(json.dumps({k:summary[k]['pearson_duty_score'] for k in SETS},ensure_ascii=False,indent=2))
print(ROOT/'performance.png',ROOT/'duty-value.png',ROOT/'paired-assistance.png')
