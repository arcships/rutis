"""Exercise each ordered SDK pair against the shared event spec and a second host."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
from itertools import product
import json
from pathlib import Path
import subprocess
import sys

from event_matrix import CASES, SPEC, applicable

LANGUAGES = ("python","node","node-leaf","bun","go","swift","kotlin")


def exercise(pair, host, peer, out):
    x,y = pair
    key = x+"-"+y
    log = out/(key+".log")
    data = out/(key+".json")
    data.unlink(missing_ok=True)
    with log.open("wb") as stream:
        p = subprocess.run([sys.executable,"-B",Path(__file__).with_name("event_matrix.py"),host,x,y,
                            "--peer",peer,"--evidence",data],stdout=stream,stderr=subprocess.STDOUT)
    expected = [item["case"] for item in CASES if applicable(item,x,y,True)]
    if not p.returncode and data.is_file():
        proof = json.loads(data.read_bytes())
        if (proof["passed"] == expected and proof["peer"] and (proof["x"],proof["y"]) == pair
                and proof["sha256"] == hashlib.sha256(SPEC.read_bytes()).hexdigest()):
            print("PASS",key,len(expected),flush=True)
            return pair, expected
    print("FAIL",key,"see",log,flush=True)
    return pair, []


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host",type=Path,help="rutis-event-world executable")
    parser.add_argument("peer",type=Path,help="rutis-host executable")
    parser.add_argument("out",type=Path)
    parser.add_argument("--languages",choices=LANGUAGES,nargs="+",default=LANGUAGES)
    parser.add_argument("--jobs",type=int,default=1)
    args = parser.parse_args()
    if not __debug__ or args.jobs < 1 or len(args.languages) != len(set(args.languages)):
        parser.error("enable assertions, select each language once and use at least one worker")
    args.host = args.host.resolve(strict=True)
    args.peer = args.peer.resolve(strict=True)
    def images():
        return {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in (args.host, args.peer)}

    args.out.mkdir(parents=True,exist_ok=True)
    summary = args.out/"summary.json"
    summary.write_text('{"state":"incomplete"}\n',encoding="utf8")
    binaries = images()
    pairs = list(product(args.languages, repeat=2))
    def run(pair):
        return exercise(pair,args.host,args.peer,args.out)
    with ThreadPoolExecutor(args.jobs) as pool:
        results = dict(pool.map(run, pairs))
    names = {name for cases in results.values() for name in cases}
    failed = ["-".join(pair) for pair, cases in results.items() if not cases]
    missing = [case["case"] for case in CASES if case["case"] not in names]
    total = sum(map(len,results.values()))
    full = set(args.languages) == set(LANGUAGES)
    success = not failed and (not full or not missing) and binaries == images()
    summary.write_text(json.dumps(dict(state="passed" if success else "failed",full_grid=full,failed=failed,
                       binaries=binaries,
                       uncovered=missing,executions=total,counts={"-".join(k):len(v) for k,v in results.items()}),
                       indent=2)+"\n",encoding="utf8")
    print(len(pairs)-len(failed),"/",len(pairs),"pairs,",total,"asserted cases,",len(names),"distinct events")
    return int(not success)


if __name__ == "__main__":
    raise SystemExit(main())
