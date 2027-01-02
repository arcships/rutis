"""Rotate previous copy, previous live proxy and automatic calls on identical data."""
import argparse
from pathlib import Path
from statistics import median
import math
import sys
from embedded_graphs_bench import measure,cfg

def summarize(data):
    for case in dict.fromkeys((r['lang'],r['mode'],r['n']) for r in data):
        print(*case,end=' ')
        for path in ['original','copy','view','previous','auto']:
            rows=[r for r in data if (r['lang'],r['mode'],r['n'])==case and r['policy']==path]
            if not rows:continue
            s=sorted(t/1000 for r in rows for t in r['samples_ns'])
            print(path,round(median(s),2),round(s[math.ceil(len(s)*.95)-1],2),
                  round(median(r['metrics'][-1]['peak_mib'] for r in rows),2),end=' ')
        print(flush=True)

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('output',type=Path)
    parser.add_argument('--before',type=Path)
    parser.add_argument('--original',type=Path,help='earlier adaptive host for three-way comparison')
    parser.add_argument('--long-dense',action='store_true')
    parser.add_argument('--focus',action='store_true',help='small records and dense arrays only')
    parser.add_argument('--cpus',nargs='+',type=int,help='use the same CPU set for every launch')
    parser.add_argument('--launches',type=int,default=3)
    parser.add_argument('--scale',type=int,default=1,help='repeat more calls per group for CPU sampling')
    parser.add_argument('--quick',action='store_true')
    parser.add_argument('--only-auto',action='store_true')
    parser.add_argument('--compare-auto',action='store_true',help='compare both automatic policies')
    a=parser.parse_args()
    if a.scale<1: parser.error('--scale must be positive')
    if a.compare_auto and (not a.before or a.only_auto):
        parser.error('--compare-auto needs --before and both hosts')
    packages=a.packages.resolve()
    sys.path[:0]=[str(packages/'tools'),str(packages/'a')]
    import psutil
    if a.cpus: psutil.Process().cpu_affinity(a.cpus)
    data=[]
    cases=[('small',1,200,5),('dense',256,8,5),('sparse',4096,5,5),
           ('one',1024,60,5),('dense',1024,3,5),('string',1048576,20,5)]
    policies=[('copy',False),('view',True),('auto',None)]
    if a.compare_auto: policies=[('previous',None),('auto',None)]
    if a.original:
        if not a.compare_auto: parser.error('--original needs --compare-auto')
        policies.insert(0,('original',None))
    if a.long_dense:
        cases=[(m,n,(80 if n==256 else 40) if m=='dense' else s,g) for m,n,s,g in cases]
    if a.focus: cases=[row for row in cases if row[0] in ('small','dense')]
    for launch in range(a.launches):
        first=launch%len(policies)
        for lang in ('py','js'):
            for mode,n,steps,groups in cases:
                for name,view in policies[first:]+policies[:first]:
                    if a.only_auto and name!='auto':continue
                    host=a.host if name=='auto' or not a.before else a.before
                    if name=='original': host=a.original
                    r=measure(host.resolve(),packages,psutil,lang,view,mode,n,
                              steps*a.scale,1 if a.quick else groups,launch)
                    r['policy']=name
                    r['cpus']=a.cpus
                    data.append(r)
                    print(launch,lang,mode,n,name,round(median(r['samples_ns'])/1000,2),flush=True)
                    cfg(a.output,data)
    print('P50/P95 us and peak working set MiB')
    summarize(data)
