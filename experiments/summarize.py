#!/usr/bin/env python3
"""Summarize held-out measurements only; nearest-rank tails, paired comparisons."""
import argparse
import csv
import math
from collections import defaultdict
from pathlib import Path
from statistics import median

KEYS = ['size_bytes','rounds','depth','shape','residency','cache','seed']
METRICS = ['estimated_work_us','operation_us','validation_us','planning_us','total_us','discard_us','cache_prep_us']

def quantile(xs,p):
    return sorted(xs)[max(0,math.ceil(p*len(xs))-1)]

def work(row): return float(row['operation_us'])+float(row['validation_us'])

def write(path, rows):
    if not rows: raise ValueError('No complete test rows')
    with path.open('w',newline='') as f:
        w=csv.DictWriter(f,fieldnames=list(rows[0])); w.writeheader(); w.writerows(rows)

def main():
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('csv',type=Path); p.add_argument('--out',type=Path,default=Path('.')); a=p.parse_args()
    groups=defaultdict(list); pairs=defaultdict(dict)
    with a.csv.open(newline='') as f:
        reader=csv.DictReader(f)
        if 'validation' in reader.fieldnames: KEYS.append('validation')
        METRICS.extend(m for m in ['snapshot_us','registry_validation_us','search_us','visited','alternatives','pruned','state_copies','rolled_back_steps'] if m in reader.fieldnames)
        for row in reader:
            if row['phase']!='test': continue
            key=tuple(row[k] for k in KEYS)
            groups[key+(row['mode'],)].append(row)
            pair=pairs[key+(row['trial'],)]
            if row['mode'] in pair: raise ValueError('Duplicate case/trial/mode')
            pair[row['mode']]=row
    summaries=[]
    for key, rows in sorted(groups.items()):
        d=dict(zip(KEYS+['mode'],key)); d['n']=len(rows)
        for m in METRICS:
            xs=[float(r[m]) for r in rows]
            for label,val in [('median',median(xs)),('p95',quantile(xs,.95)),('p99',quantile(xs,.99))]: d[f'{m}_{label}']=val
        d['median_abs_work_prediction_error_us']=median(abs(float(r['estimated_work_us'])-work(r)) for r in rows)
        d['median_abs_work_prediction_error_pct']=median(100*abs(float(r['estimated_work_us'])-work(r))/max(work(r),1e-9) for r in rows)
        d['median_validation_fraction']=median(float(r['validation_us'])/max(float(r['total_us']),1e-9) for r in rows)
        summaries.append(d)
    cases=defaultdict(list)
    for key,pair in pairs.items():
        if set(pair) not in ({'recompute','local_read','auto'}, {'recompute','local_read','auto','auto_baseline'}): raise ValueError('Incomplete paired trial')
        cases[key[:-1]].append(pair)
    comparisons=[]; planner_comparisons=[]
    for key,ps in sorted(cases.items()):
        d=dict(zip(KEYS,key)); d['n']=len(ps)
        for m in ['recompute','local_read','auto']:
            d[m+'_median_total_us']=median(float(p[m]['total_us']) for p in ps)
            d[m+'_median_work_us']=median(work(p[m]) for p in ps)
        d['faster_fixed_by_median_total']=min(['recompute','local_read'],key=lambda m:d[m+'_median_total_us'])
        d['auto_recompute_fraction']=sum(p['auto']['chosen']=='recompute' for p in ps)/len(ps)
        # Independent forced runs: noisy counterfactual proxy, not a true oracle.
        d['auto_matches_faster_forced_work_fraction']=sum(work(p[p['auto']['chosen']])<=min(work(p['recompute']),work(p['local_read'])) for p in ps)/len(ps)
        d['median_paired_work_choice_penalty_us']=median(work(p[p['auto']['chosen']])-min(work(p['recompute']),work(p['local_read'])) for p in ps)
        comparisons.append(d)
        if all('auto_baseline' in p for p in ps):
            q=dict(zip(KEYS,key)); q['n']=len(ps)
            for m in ['planning_us','search_us','snapshot_us','registry_validation_us','total_us','visited','alternatives','pruned','state_copies','rolled_back_steps']:
                for label,mode in [('baseline','auto_baseline'),('optimized','auto')]:
                    q[f'{label}_{m}_median']=median(float(p[mode][m]) for p in ps)
            q['planning_speedup']=q['baseline_planning_us_median']/max(q['optimized_planning_us_median'],1e-9)
            q['search_speedup']=q['baseline_search_us_median']/max(q['optimized_search_us_median'],1e-9)
            q['total_speedup']=q['baseline_total_us_median']/max(q['optimized_total_us_median'],1e-9)
            q['choice_agreement']=sum(p['auto']['chosen']==p['auto_baseline']['chosen'] for p in ps)/len(ps)
            q['estimated_cost_agreement']=sum(math.isclose(float(p['auto']['estimated_work_us']),float(p['auto_baseline']['estimated_work_us']),rel_tol=1e-12) for p in ps)/len(ps)
            planner_comparisons.append(q)
    a.out.mkdir(parents=True,exist_ok=True)
    write(a.out/'summary.csv',summaries); write(a.out/'comparison.csv',comparisons)
    if planner_comparisons: write(a.out/'planner_comparison.csv',planner_comparisons)
    print(f'{len(comparisons)} held-out cases; wrote summary.csv and comparison.csv')

if __name__=='__main__': main()
