#!/usr/bin/env python3
"""Run local recovery experiments; stdlib only. No sudo or global cache changes."""
import argparse
import csv
import itertools
import hashlib
import json
from pathlib import Path
import platform
import subprocess
import sys
import tempfile


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', default='build/reclaim_bench')
    p.add_argument('--out', default='results/stage1.2')
    p.add_argument('--backing-dir', default=tempfile.gettempdir())
    p.add_argument('--suite', choices=['quick', 'full'], default='quick')
    p.add_argument('--cold', action='store_true', help='also request per-file cache eviction (advisory)')
    p.add_argument('--planner', choices=['baseline','optimized','compare'], default='compare')
    p.add_argument('--validation', choices=['strict','trusted-recipe','both'], default='strict')
    p.add_argument('--warmup', type=int, default=3)
    p.add_argument('--train', type=int, default=10)
    p.add_argument('--trials', type=int, default=30)
    p.add_argument('--seed', type=int, default=42)
    p.add_argument('--timeout', type=float, default=180, help='per-case timeout in seconds')
    a = p.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=False)  # don't overwrite prior experiments
    root = Path(a.backing_dir).resolve(strict=True)
    binary = str(Path(a.binary).resolve(strict=True))
    sizes = [4096, 65536, 1048576] if a.suite == 'quick' else [4096, 16384, 65536, 262144, 1048576, 4194304, 16777216]
    depths = [1, 4, 16] if a.suite == 'quick' else [1, 4, 16, 32, 64]
    cases = [(s, r, 0, 'chain', 'resident') for s,r in itertools.product(sizes, [0, 4, 32])]
    cases += [(4096, 4, d, shape, state) for d,shape,state in itertools.product(depths, ['chain','diamond'], ['resident','half','absent'])]
    modes = ['warm','cold-advised'] if a.cold else ['warm']
    validations = ['strict','trusted-recipe'] if a.validation=='both' else [a.validation]
    def cmd_output(args):
        try: return subprocess.check_output(args, text=True, stderr=subprocess.STDOUT, timeout=5).strip()
        except (OSError, subprocess.SubprocessError): return 'unavailable'
    cpu = Path('/proc/cpuinfo').read_text().splitlines() if Path('/proc/cpuinfo').exists() else []
    cache = Path(binary).parent / 'CMakeCache.txt'
    build = [line for line in cache.read_text().splitlines() if line.startswith(('CMAKE_BUILD_TYPE:', 'CMAKE_CXX_COMPILER:', 'CMAKE_CXX_FLAGS_RELEASE:'))] if cache.exists() else []
    metadata = dict(platform=platform.platform(), machine=platform.machine(), cpu=next((l.split(':',1)[1].strip() for l in cpu if l.startswith('model name')), 'unknown'), build=build, backing_dir=str(root), filesystem=cmd_output(['stat','-f','-c','%T',str(root)]), arguments=vars(a), cases=len(cases)*len(modes)*len(validations), status='running')
    compiler = next((line.split('=',1)[1] for line in build if line.startswith('CMAKE_CXX_COMPILER:')), 'c++')
    metadata['compiler_version'] = cmd_output([compiler,'--version'])
    metadata['binary_sha256'] = hashlib.sha256(Path(binary).read_bytes()).hexdigest()
    manifest = out/'environment.json'
    manifest.write_text(json.dumps(metadata,indent=2)+'\n')
    try:
        with (out/'raw.csv').open('w',newline='') as f, (out/'run.log').open('w') as log:
            writer = None
            for i,(s,r,d,shape,state,mode,validation) in enumerate((*case,mode,validation) for case in cases for mode in modes for validation in validations):
                cmd = [binary,'--size',str(s),'--rounds',str(r),'--depth',str(d),'--shape',shape,'--residency',state,'--cache',mode,'--backing-dir',str(root),'--warmup',str(a.warmup),'--train',str(a.train),'--trials',str(a.trials),'--seed',str(a.seed),'--planner',a.planner,'--validation',validation]
                print(f'{i+1}/{metadata["cases"]}: {s} bytes, rounds={r}, depth={d}, {shape}, {state}, {mode}, {validation}',file=sys.stderr)
                log.write(json.dumps(cmd)+'\n'); log.flush()
                result = subprocess.run(cmd, capture_output=True,text=True,timeout=a.timeout)
                log.write(result.stderr); log.flush()
                if result.returncode: raise RuntimeError(f'Case {i+1} failed: {result.stderr}')
                rows = csv.DictReader(result.stdout.splitlines())
                if writer is None:
                    writer = csv.DictWriter(f,fieldnames=rows.fieldnames); writer.writeheader()
                writer.writerows(rows); f.flush()
        subprocess.run([sys.executable,str(Path(__file__).with_name('summarize.py')),str(out/'raw.csv'),'--out',str(out)],check=True)
        metadata['status']='complete'
    except BaseException:
        metadata['status']='incomplete'
        raise
    finally:
        manifest.write_text(json.dumps(metadata,indent=2)+'\n')
    print(f'Results: {out}')

if __name__=='__main__': main()
