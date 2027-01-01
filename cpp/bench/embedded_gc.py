"""Time idle bridge work and local GC events during real embedded workloads."""
import argparse
import csv
from math import ceil
import os
from pathlib import Path
from statistics import median
import subprocess
import sys

def summary(path):
    samples={}
    with path.open(newline='',encoding='ascii') as src:
        for phase,nanos,_ in csv.reader(src):
            if phase.startswith('@'): continue
            if phase=='lost':
                raise RuntimeError(f'incomplete GC trace in {path}')
            samples.setdefault(phase,[]).append(int(nanos)/1e6)
    if not samples: raise RuntimeError(f'empty GC trace in {path}')
    for phase,values in sorted(samples.items()):
        values.sort()
        pct=lambda n:values[ceil(n*len(values)/100)-1]
        print(path.stem,phase,len(values),*(f'{x:.3f}' for x in
              (median(values),pct(95),pct(99),values[-1])),flush=True)

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('host',type=Path)
    parser.add_argument('packages',type=Path)
    parser.add_argument('output',type=Path,help='new directory for JSON and per-event CSV files')
    parser.add_argument('--timed-before',type=Path,help='previous host built with the same timing probes')
    a=parser.parse_args()
    a.output.mkdir(parents=True,exist_ok=False)
    scripts=Path(__file__).resolve().parents[1]/'tests'
    def run(name,suite,*args):
        trace=(a.output/(name+'-gc.csv')).resolve()
        host=a.timed_before if name=='old' else a.host
        subprocess.run([sys.executable,'-B',scripts/('embedded_'+suite+'.py'),host,
                        a.packages,*args,'--output',a.output/(name+'.json')],
                       env=dict(os.environ,RUTIS_GC_LOG=str(trace)),check=True)
        summary(trace)
    print('workload phase count p50_ms p95_ms p99_ms max_ms',flush=True)
    if a.timed_before: run('old','multi','--count','96')
    run('new','multi','--count','96')
    run('multi','multi','--count','256')
    run('writers','writers','--count','10000','--rounds','5')
    run('reload','graphs','--rounds','50')
    run('cycles','cycles','--count','10000')
    run('repeat','multi','--count','64','--shapes','jjj','pjpj','jpj','jjj','pjpj','jjj','jpj','pjpj','jjj')

if __name__=='__main__':
    main()
