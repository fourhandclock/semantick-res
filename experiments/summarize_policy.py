#!/usr/bin/env python3
"""Summarize Stage 2.1 shared-dependency policy traces using only stdlib."""
import argparse
import csv
import math
from collections import defaultdict
from pathlib import Path
from statistics import median

METRICS = [
    "local_read_estimate_us", "local_write_estimate_us", "storage_calibration_samples",
    "root_compute_estimate_us", "child_compute_estimate_us", "setup_us",
    "initial_reclaim_us", "initial_evictions", "allocation_churn_us",
    "lifecycle_us", "requests", "recovered_requests", "recovery_reports_us",
    "recovery_planning_us", "recovery_snapshot_us", "recovery_operation_us",
    "recovery_validation_us", "recovery_post_reclaim_us",
    "root_recompute_operation_us", "child_recompute_operation_us", "local_read_operation_us",
    "root_recompute_steps", "recompute_steps", "local_read_steps",
    "evictions_total", "dependency_evictions", "bytes_preserved", "preservation_events",
    "selection_us", "preservation_us", "preserve_open_us", "preserve_write_us",
    "preserve_close_us", "preserve_rename_us", "preserve_other_us",
    "discard_us", "bookkeeping_us", "root_dependents", "root_dependent_weight",
    "root_dependency_penalty_us", "max_transitive_dependents_seen",
    "max_dependent_weight_seen", "max_dependency_penalty_us_seen",
]


def quantile(values, p):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(p * len(ordered)) - 1)]


def write_csv(path, rows):
    if not rows:
        raise ValueError(f"No rows to write to {path}")
    with path.open("w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("raw", type=Path)
    parser.add_argument("--out", type=Path, default=Path("."))
    args = parser.parse_args()

    with args.raw.open(newline="") as handle:
        raw = list(csv.DictReader(handle))
    if not raw:
        raise ValueError("Raw CSV contains no measurements")

    grouped = defaultdict(list)
    by_trial = defaultdict(dict)
    for row in raw:
        weight = row["dependency_weight"]
        grouped[(row["policy"], weight)].append(row)
        trial_key = (weight, row["trial"], row["seed"])
        if row["policy"] in by_trial[trial_key]:
            raise ValueError("Duplicate policy/trial row")
        by_trial[trial_key][row["policy"]] = row

    summaries = []
    for (policy, weight), rows in sorted(grouped.items(), key=lambda item: (item[0][0], float(item[0][1]))):
        summary = {"policy": policy, "dependency_weight": weight, "n": len(rows)}
        for metric in METRICS:
            values = [float(row[metric]) for row in rows]
            summary[f"{metric}_median"] = median(values)
            summary[f"{metric}_p95"] = quantile(values, 0.95)
            summary[f"{metric}_p99"] = quantile(values, 0.99)
        summary["initial_root_eviction_fraction"] = sum(
            row["root_evicted_initial"] == "1" for row in rows
        ) / len(rows)
        summary["root_final_resident_fraction"] = sum(
            row["root_final_resident"] == "1" for row in rows
        ) / len(rows)
        summary["root_dependents_median"] = median(
            float(row["root_dependents"]) for row in rows
        )
        summary["root_dependency_penalty_us_median"] = median(
            float(row["root_dependency_penalty_us"]) for row in rows
        )
        summary["root_action_counts"] = ";".join(
            f"{action}:{sum(row['root_action'] == action for row in rows)}"
            for action in sorted({row["root_action"] for row in rows})
        )
        summaries.append(summary)

    paired = []
    expected = {"lru-preserve", "lru-recompute", "cost-aware", "dependency-aware"}
    for (weight, trial, seed), policies in sorted(
        by_trial.items(), key=lambda item: (float(item[0][0]), int(item[0][1]))
    ):
        if set(policies) != expected:
            raise ValueError(f"Incomplete policy comparison at weight {weight}, trial {trial}: {sorted(policies)}")
        checksums = {row["checksum"] for row in policies.values()}
        if len(checksums) != 1:
            raise ValueError(f"Byte-checksum disagreement in trial {trial}")
        item = {"dependency_weight": weight, "trial": trial, "seed": seed, "checksum_agreement": 1}
        for policy in sorted(expected):
            row = policies[policy]
            safe = policy.replace("-", "_")
            for metric in [
                "policy_order_index", "local_read_estimate_us", "local_write_estimate_us",
                "lifecycle_us", "initial_reclaim_us", "initial_evictions",
                "allocation_churn_us", "recovery_reports_us",
                "recovery_planning_us", "recovery_snapshot_us", "recovery_operation_us",
                "recovery_validation_us", "root_recompute_steps", "recompute_steps",
                "local_read_steps", "root_dependents", "root_dependent_weight",
                "root_dependency_penalty_us", "selection_us", "preservation_us",
                "preserve_open_us", "preserve_write_us", "preserve_close_us",
                "preserve_rename_us", "preserve_other_us", "discard_us",
                "bookkeeping_us", "dependency_evictions", "bytes_preserved",
                "root_final_resident",
            ]:
                item[f"{safe}_{metric}"] = row[metric]
            item[f"{safe}_root_evicted_initial"] = row["root_evicted_initial"]
            item[f"{safe}_root_action"] = row["root_action"]
        paired.append(item)

    args.out.mkdir(parents=True, exist_ok=True)
    write_csv(args.out / "summary.csv", summaries)
    write_csv(args.out / "comparison.csv", paired)
    print(f"Summarized {len(raw)} policy runs across {len(by_trial)} paired weight/trial groups")
    print(f"Wrote {args.out / 'summary.csv'} and {args.out / 'comparison.csv'}")


if __name__ == "__main__":
    main()
