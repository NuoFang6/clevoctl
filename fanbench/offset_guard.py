# Run only as a child of measure.py. No persistent change to service privileges.
import json, subprocess, sys

helper='/usr/local/libexec/clevo-offset'
owned=[0,0]

def read():
    d=json.loads(subprocess.check_output([helper],timeout=4))
    return [d['core'],d['memory']]

def set_pair(target):
    for i,key in enumerate(('core','memory')):
        if owned[i]!=target[i]:
            subprocess.run([helper,key,str(owned[i]),str(target[i])],stdout=subprocess.DEVNULL,check=True,timeout=5)
            owned[i]=target[i]
    if read()!=target: raise ValueError('offset readback mismatch')

if read()!=owned: sys.exit('External offsets active')
try:
    for line in sys.stdin:
        a,b=map(int,line.split())
        if a not in (0,100,200) or b not in (0,100,200,300): raise ValueError('invalid step')
        set_pair([a,b])
        print('ok',flush=True)
finally:
    set_pair([0,0])
