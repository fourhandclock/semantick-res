#!/usr/bin/env python3
"""Run the Stage 2.1 shared-dependency lifecycle experiment."""
import argparse
import json
import platform
import subprocess
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=Path("build/reclaim_policy_bench"))
    parser.add_argument("--out", type=Path, default=Path("results/stage2.1"))
    parser.add_argument("--dependents", type=int, default=24)
    parser.add_argument("--budget-pages", type=int, default=2)
    parser.add_argument("--request-rounds", type=int, default=2)
    parser.add_argument("--warm-accesses", type=int, default=3)
    parser.add_argument("--trials", type=int, default=10)
    parser.add_argument("--seed", type=int, default=42)
    weights = parser.add_mutually_exclusive_group()
    weights.add_argument("--dependency-weight", type=float)
    weights.add_argument("--dependency-weights", type=str,
                         help="Comma-separated dependency penalty weights; all share one storage calibration")
    args = parser.parse_args()

    binary = args.binary.resolve()
    if not binary.is_file():
        raise SystemExit(f"Benchmark binary not found: {binary}")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    command = [str(binary), "--dependents", str(args.dependents),
               "--budget-pages", str(args.budget_pages),
               "--request-rounds", str(args.request_rounds),
               "--warm-accesses", str(args.warm_accesses),
               "--trials", str(args.trials), "--seed", str(args.seed)]
    if args.dependency_weights:
        command += ["--dependency-weights", args.dependency_weights]
    else:
        command += ["--dependency-weight", str(
            0.25 if args.dependency_weight is None else args.dependency_weight)]
    result = subprocess.run(command, check=True, text=True, capture_output=True)
    (out / "raw.csv").write_text(result.stdout)
    (out / "run.log").write_text(result.stderr)
    metadata = {
        "platform": platform.platform(),
        "machine": platform.machine(),
        "python": sys.version,
        "binary": str(binary),
        "arguments": vars(args) | {"binary": str(binary), "out": str(out)},
        "status": "complete",
        "scope": "runtime-owned payload budget; synthetic one-root/many-dependent trace",
        "storage_calibration": "one 11-sample local file read/write calibration shared by all policies and dependency weights in this process",
        "policy_order": "deterministically shuffled within each paired trial",
    }
    (out / "environment.json").write_text(json.dumps(metadata, indent=2) + "\n")
    subprocess.run([sys.executable, str(Path(__file__).with_name("summarize_policy.py")),
                    str(out / "raw.csv"), "--out", str(out)], check=True)
    print(f"Results: {out}")


if __name__ == "__main__":
    main()
