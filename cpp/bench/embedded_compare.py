"""Alternate the previous and current embedded host using identical package fixtures."""
import json
import sys
import tempfile
from pathlib import Path
from statistics import median
from embedded import project, run

def compare(before, after, packages, output):
    sys.path.insert(0, str(packages / 'tools'))
    import psutil
    results = {'before': [], 'after': []}
    for i in range(5):
        configs = [('before', before), ('after', after)]
        for name, exe in configs[::(-1 if i%2 else 1)]:
            with tempfile.TemporaryDirectory(prefix='rutis compare ') as folder:
                path = Path(folder)
                project(path, packages)
                print(name, i, flush=True)
                results[name].append(run(exe, path, True, 500, 5, psutil))
                output.write_text(json.dumps(results, indent=2), encoding='utf8')
    for name, runs in results.items():
        print(name, 'startup', median(r['start_ms'] for r in runs),
              'CPU', median(r['py_cpu_ms']+r['js_cpu_ms'] for r in runs))
        for key in ['py_batch_ms','js_batch_ms','py_reload_ms','js_reload_ms']:
            print(key,median(v for r in runs for v in r[key]))

if __name__ == '__main__':
    compare(*(Path(arg).resolve() for arg in sys.argv[1:]))
